/*
 * web_api.c
 *
 * JSON HTTP API over esp_http_server. See web_api.h for the endpoint list.
 *
 * Fixed-size responses are built into s_resp with json_min.c and sent in one
 * shot. The three whose size grows with the data - /api/status, /api/results
 * and /api/catalog - use the same buffer but flush it between array elements
 * (see chunk_begin/chunk_flush/chunk_end), so none of them is bounded by
 * RESP_BUF.
 */

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "esp_log.h"
#include "esp_http_server.h"
#include "esp_timer.h"

#include "web_api.h"
#include "wifi_mgr.h"
#include "json_min.h"
#include "test_engine.h"
#include "result_store.h"
#include "cell_profiles.h"
#include "bts_link.h"
#include "ota.h"
#include "led_strip.h"

static const char *TAG = "web_api";

#define RESP_BUF        6144
#define REQ_BUF         1024
#define RESULTS_PAGE    10

/*
 * Firmware upload chunk.
 *
 * 4 kB rather than something larger: it is a flash sector, so each write
 * lands on a sector boundary, and the buffer is static because 4 kB off an
 * 8 kB handler stack would not fit. Only one upload can be in flight
 * (ota_begin() enforces it), so one buffer is enough.
 */
#define OTA_CHUNK       4096

/*
 * Consecutive receive timeouts tolerated mid-upload. Each is the server's
 * recv_wait_timeout (5 s), so this is 30 s of silence. A slow client
 * survives it; a half-open socket from a client that went away does not get
 * to hold the single HTTP task, and the OTA slot, forever.
 */
#define OTA_MAX_STALLS  6

/* The setup page, linked in by EMBED_TXTFILES - see this component's
 * CMakeLists.txt. The symbol name is the file name with the dot replaced. */
extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[]   asm("_binary_index_html_end");

static httpd_handle_t s_server;
static char           s_resp[RESP_BUF];

/* ------------------------------------------------------------------ */
/* Helpers                                                            */
/* ------------------------------------------------------------------ */

static esp_err_t send_json(httpd_req_t *req, const json_out_t *j)
{
    if (!json_ok(j)) {
        ESP_LOGE(TAG, "response truncated for %s", req->uri);
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"error\":\"response too large\"}");
    }
    httpd_resp_set_type(req, "application/json");
    /*
     * The tester is a LAN appliance and the web UI is served from elsewhere
     * (a file, or a dev server), so a browser reaching it cross-origin is
     * the normal case rather than the exception.
     */
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    return httpd_resp_send(req, j->buf, j->len);
}

/*
 * Chunked sending, for the responses whose size grows with the data.
 *
 * /api/status at eight configured slots, and /api/results at a full page,
 * both exceed RESP_BUF. Rather than size a static buffer for the worst case
 * on a device with one heap, these emit into the same buffer and flush it
 * whenever it fills. json_drain() keeps the separator state, so the
 * document continues across a flush.
 *
 * Call chunk_begin() before emitting, chunk_flush() at safe points (between
 * array elements), and chunk_end() to finish the response.
 */
static void chunk_begin(httpd_req_t *req, json_out_t *j)
{
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    json_init(j, s_resp, sizeof(s_resp));
}

static esp_err_t chunk_flush(httpd_req_t *req, json_out_t *j)
{
    if (j->overflow) {
        /*
         * A single element was larger than the whole buffer. Nothing useful
         * can be sent, and the chunked response is already committed, so
         * close it out and let the client see a short read.
         */
        ESP_LOGE(TAG, "element exceeds the response buffer for %s", req->uri);
        return ESP_FAIL;
    }
    if (j->len == 0) {
        return ESP_OK;
    }
    const esp_err_t err = httpd_resp_send_chunk(req, j->buf, j->len);
    json_drain(j);
    return err;
}

static esp_err_t chunk_end(httpd_req_t *req, json_out_t *j)
{
    esp_err_t err = chunk_flush(req, j);
    if (err != ESP_OK) {
        /* Terminating chunk regardless, so the connection is not left open. */
        httpd_resp_send_chunk(req, NULL, 0);
        return err;
    }
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t send_error(httpd_req_t *req, const char *status, const char *msg)
{
    char body[160];
    json_out_t j;
    json_init(&j, body, sizeof(body));
    json_obj_open(&j, NULL);
    json_kv_bool(&j, "ok", false);
    json_kv_str(&j, "error", msg);
    json_obj_close(&j);

    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    return httpd_resp_send(req, j.buf, j.len);
}

static esp_err_t send_ok(httpd_req_t *req)
{
    char body[32];
    json_out_t j;
    json_init(&j, body, sizeof(body));
    json_obj_open(&j, NULL);
    json_kv_bool(&j, "ok", true);
    json_obj_close(&j);
    return send_json(req, &j);
}

/*
 * Copies a NUL-terminated string into a fixed field, refusing rather than
 * truncating. Returns false when it does not fit.
 */
static bool copy_field(char *dst, size_t dst_len, const char *src)
{
    const size_t n = strlen(src);
    if (n >= dst_len) {
        return false;
    }
    memcpy(dst, src, n + 1);
    return true;
}

/* Reads the request body into buf. Returns the length, or -1. */
static int read_body(httpd_req_t *req, char *buf, size_t cap)
{
    if (req->content_len == 0) {
        buf[0] = '\0';
        return 0;
    }
    if (req->content_len >= cap) {
        return -1;
    }

    size_t got = 0;
    while (got < req->content_len) {
        const int n = httpd_req_recv(req, buf + got, req->content_len - got);
        if (n <= 0) {
            return -1;
        }
        got += (size_t)n;
    }
    buf[got] = '\0';
    return (int)got;
}

/*
 * Extracts the slot number from a URI of the form /api/slot/<n>/... .
 *
 * Returns -1 when the segment is missing or out of range, so every handler
 * has one check rather than trusting a wildcard match.
 */
static int slot_from_uri(const char *uri)
{
    const char *p = strstr(uri, "/slot/");
    if (p == NULL) {
        return -1;
    }
    p += 6;
    if (*p < '0' || *p > '9') {
        return -1;
    }
    const int slot = atoi(p);
    return (slot >= 0 && slot < SLOT_COUNT) ? slot : -1;
}

/* Query parameter as an unsigned, or `fallback`. */
static uint32_t query_u32(httpd_req_t *req, const char *key, uint32_t fallback)
{
    char query[96];
    char value[16];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
        return fallback;
    }
    if (httpd_query_key_value(query, key, value, sizeof(value)) != ESP_OK) {
        return fallback;
    }
    return (uint32_t)strtoul(value, NULL, 10);
}

/* ------------------------------------------------------------------ */
/* Serialisers                                                        */
/* ------------------------------------------------------------------ */

static void emit_profile(json_out_t *j, const cell_resolved_profile_t *p)
{
    json_obj_open(j, "profile");
    json_kv_str(j, "chemistry", cell_chemistry_name(p->chemistry));
    json_kv_str(j, "model", p->model_name);
    json_kv_f(j, "capacity_mah", p->capacity_mah, 0);
    json_kv_f(j, "charge_v_max", p->charge_v_max, 3);
    json_kv_f(j, "discharge_v_min", p->discharge_v_min, 3);
    json_kv_f(j, "storage_v", p->storage_v, 3);
    json_kv_f(j, "charge_current_a", p->charge_current_a, 3);
    json_kv_f(j, "discharge_current_a", p->discharge_current_a, 3);
    json_kv_f(j, "charge_term_current_a", p->charge_term_current_a, 3);
    json_kv_f(j, "temp_min_c", p->temp_min_c, 1);
    json_kv_f(j, "temp_max_c", p->temp_max_c, 1);
    json_kv_f(j, "rest_tolerance_pct", p->rest_tolerance_pct, 1);
    json_kv_u(j, "rest_minutes", p->rest_minutes);
    json_obj_close(j);
}

static void emit_result(json_out_t *j, const char *key, const slot_result_t *r)
{
    json_obj_open(j, key);
    json_kv_bool(j, "valid", r->valid);
    if (!r->valid) {
        json_obj_close(j);
        return;
    }
    json_kv_str(j, "serial", r->serial);
    json_kv_str(j, "model", r->model_name);
    json_kv_str(j, "chemistry", cell_chemistry_name(r->chemistry));
    json_kv_f(j, "start_voltage_v", r->start_voltage_v, 3);
    json_kv_f(j, "end_voltage_v", r->end_voltage_v, 3);
    json_kv_f(j, "rested_voltage_v", r->rested_voltage_v, 3);
    json_kv_f(j, "discharge_mah", r->discharge_mah, 1);
    json_kv_f(j, "discharge_mwh", r->discharge_mwh, 1);
    json_kv_f(j, "max_temp_c", r->max_temp_c, 1);
    json_kv_f(j, "max_current_a", r->max_current_a, 3);
    json_kv_f(j, "min_voltage_v", r->min_voltage_v, 3);
    json_kv_f(j, "max_voltage_v", r->max_voltage_v, 3);
    json_kv_u(j, "discharge_seconds", r->discharge_seconds);
    json_kv_bool(j, "recharged", r->recharged);
    json_kv_f(j, "recharge_mah", r->recharge_mah, 1);
    json_kv_f(j, "shipping_voltage_v", r->shipping_voltage_v, 3);
    /*
     * The BTS's own accumulators, for comparison against the locally
     * integrated figures above - see bts_link_stats_are_live().
     */
    json_obj_open(j, "bts_raw");
    json_kv_bool(j, "live", bts_link_stats_are_live());
    json_kv_f(j, "discharge_mah", r->bts_discharge_mah, 3);
    json_kv_f(j, "discharge_mwh", r->bts_discharge_mwh, 3);
    json_kv_f(j, "charge_mah", r->bts_charge_mah, 3);
    json_kv_f(j, "charge_mwh", r->bts_charge_mwh, 3);
    json_obj_close(j);
    json_kv_i(j, "completed_uptime_s", r->completed_unix);
    json_obj_close(j);
}

static void emit_slot(json_out_t *j, uint8_t slot, const slot_status_t *st,
                      bool include_result)
{
    json_obj_open(j, NULL);
    json_kv_u(j, "slot", slot);
    json_kv_str(j, "state", slot_state_name(st->state));
    json_kv_str(j, "fault", slot_fault_name(st->fault));
    json_kv_bool(j, "configured", st->configured);
    json_kv_f(j, "voltage_v", st->voltage_v, 3);
    json_kv_f(j, "current_a", st->current_a, 3);
    json_kv_f(j, "temp_c", st->temp_c, 1);
    json_kv_f(j, "live_mah", (float)st->live_mah, 1);
    json_kv_f(j, "live_mwh", (float)st->live_mwh, 1);
    json_kv_f(j, "progress", st->progress, 3);
    json_kv_u(j, "elapsed_s", st->elapsed_s);
    json_kv_u(j, "state_elapsed_s", st->state_elapsed_s);
    /* Resting because the cell is too hot to charge yet. */
    json_kv_bool(j, "cooling", st->cooling);
    json_kv_u(j, "bts_status", st->status_bits);
    json_kv_str(j, "serial", st->config.serial);

    /*
     * The BTS's own view of the slot. `restored` is the one an operator has
     * to act on: the unit reset mid-run and is holding the counters, so
     * whether resuming is safe depends on whether the cell was changed.
     */
    json_obj_open(j, "bts");
    json_kv_bool(j, "paused", st->bts_paused);
    json_kv_bool(j, "watchdog_tripped", st->bts_wd_tripped);
    json_kv_bool(j, "restored", st->bts_restored);
    json_kv_bool(j, "ended", st->bts_ended);
    json_kv_bool(j, "const_voltage", st->bts_const_voltage);
    json_kv_bool(j, "const_current", st->bts_const_current);
    json_kv_bool(j, "waiting", st->bts_waiting);
    json_kv_bool(j, "balancing", st->bts_balancing);
    json_kv_bool(j, "ready", st->bts_ready);
    json_kv_bool(j, "soft_start", st->bts_soft_start);
    json_kv_f(j, "charge_mah", st->bts_charge_mah, 1);
    json_kv_f(j, "charge_mwh", st->bts_charge_mwh, 1);
    json_kv_f(j, "charge_seconds", st->bts_charge_seconds, 0);
    json_kv_f(j, "discharge_mah", st->bts_discharge_mah, 1);
    json_kv_f(j, "discharge_mwh", st->bts_discharge_mwh, 1);
    json_kv_f(j, "discharge_seconds", st->bts_discharge_seconds, 0);
    json_obj_close(j);

    if (st->configured) {
        json_obj_open(j, "config");
        json_kv_str(j, "chemistry", cell_chemistry_name(st->config.chemistry));
        json_kv_str(j, "model", st->config.model_name);
        json_kv_f(j, "capacity_mah", st->config.capacity_mah, 0);
        json_kv_f(j, "charge_c", st->config.charge_c, 2);
        json_kv_f(j, "discharge_c", st->config.discharge_c, 2);
        json_kv_bool(j, "auto_recharge_to_shipping",
                     st->config.auto_recharge_to_shipping);
        json_kv_f(j, "shipping_pct", st->config.shipping_pct, 1);
        json_kv_u(j, "max_duration_minutes", st->config.max_duration_minutes);
        json_obj_close(j);
        emit_profile(j, &st->profile);
    }

    if (include_result) {
        emit_result(j, "last_result", &st->last_result);
    }
    json_obj_close(j);
}

static void emit_unit(json_out_t *j)
{
    bts_snapshot_t snap;
    bts_link_get_snapshot(&snap);

    json_obj_open(j, "unit");
    json_kv_bool(j, "online", snap.unit.online);
    json_kv_u(j, "unit_state", (uint32_t)snap.unit.unit_state);
    json_kv_f(j, "input_voltage_v", snap.unit.input_voltage_v, 3);
    json_kv_u(j, "trip_status", snap.unit.trip_status);
    json_kv_u(j, "consecutive_errors", snap.unit.consecutive_errors);
    /* Why the C2000 last started; from CPU1_HANG up it was a fault. */
    json_kv_str(j, "reset_cause", bts_reset_cause_name(snap.unit.reset_cause));
    json_kv_u(j, "fault_restarts", snap.unit.reset_count);
    /*
     * The unit publishes its configured host-watchdog timeout but not the
     * remaining count, so a client can show the setting and whether it is
     * armed, not a countdown. 0 means the watchdog is disabled.
     */
    json_kv_f(j, "watchdog_timeout_s", snap.unit.watchdog_timeout_s, 0);
    json_kv_bool(j, "watchdog_enabled", snap.unit.watchdog_timeout_s > 0.0f);
    /*
     * Strap configuration, fixed at the unit's power-on. slot_enable is the
     * index of the highest enabled slot (7 = all eight), not a bitmask.
     * slots_enabled is that index made into a count, because every consumer
     * so far wanted the count and got the off-by-one wrong.
     */
    json_kv_u(j, "slot_mode", snap.unit.slot_mode);
    json_kv_u(j, "slot_enable", snap.unit.slot_enable);
    json_kv_u(j, "slots_enabled", (uint32_t)snap.unit.slot_enable + 1u);
    json_kv_u(j, "group_size", snap.unit.group_size);
    json_kv_u(j, "slots", SLOT_COUNT);
    json_kv_f(j, "max_current_a", BTS_UNIT_MAX_CURRENT_A, 1);
    json_kv_f(j, "max_voltage_v", BTS_UNIT_MAX_VOLTAGE_V, 1);
    json_kv_bool(j, "bts_accumulators_live", bts_link_stats_are_live());
    json_kv_u(j, "uptime_s", (uint32_t)(esp_timer_get_time() / 1000000));
    json_kv_bool(j, "wifi_sta", wifi_mgr_connected());
    json_kv_bool(j, "wifi_ap", wifi_mgr_ap_active());
    json_obj_close(j);
}

/* ------------------------------------------------------------------ */
/* Handlers                                                           */
/* ------------------------------------------------------------------ */

static esp_err_t h_status(httpd_req_t *req)
{
    json_out_t j;
    chunk_begin(req, &j);

    json_obj_open(&j, NULL);
    emit_unit(&j);
    json_arr_open(&j, "slots");
    for (uint8_t slot = 0; slot < SLOT_COUNT; slot++) {
        slot_status_t st;
        test_engine_get_status(slot, &st);
        /* Results are omitted here to keep the poll response small; fetch
         * them per slot or from /api/results. */
        emit_slot(&j, slot, &st, false);
        if (chunk_flush(req, &j) != ESP_OK) {
            return httpd_resp_send_chunk(req, NULL, 0);
        }
    }
    json_arr_close(&j);
    json_obj_close(&j);

    return chunk_end(req, &j);
}

static esp_err_t h_slot_get(httpd_req_t *req)
{
    const int slot = slot_from_uri(req->uri);
    if (slot < 0) {
        return send_error(req, "404 Not Found", "bad slot");
    }

    slot_status_t st;
    test_engine_get_status((uint8_t)slot, &st);

    json_out_t j;
    json_init(&j, s_resp, sizeof(s_resp));
    emit_slot(&j, (uint8_t)slot, &st, true);
    return send_json(req, &j);
}

static esp_err_t h_slot_result(httpd_req_t *req)
{
    const int slot = slot_from_uri(req->uri);
    if (slot < 0) {
        return send_error(req, "404 Not Found", "bad slot");
    }

    slot_result_t r;
    memset(&r, 0, sizeof(r));
    (void)test_engine_get_result((uint8_t)slot, &r);

    json_out_t j;
    json_init(&j, s_resp, sizeof(s_resp));
    json_obj_open(&j, NULL);
    json_kv_u(&j, "slot", (uint32_t)slot);
    emit_result(&j, "result", &r);
    json_obj_close(&j);
    return send_json(req, &j);
}

static esp_err_t h_slot_config(httpd_req_t *req)
{
    const int slot = slot_from_uri(req->uri);
    if (slot < 0) {
        return send_error(req, "404 Not Found", "bad slot");
    }

    char body[REQ_BUF];
    const int len = read_body(req, body, sizeof(body));
    if (len < 0) {
        return send_error(req, "400 Bad Request", "body too large");
    }

    /*
     * Start from the slot's current configuration so a POST can change one
     * field. A bench UI sending only {"serial":"..."} should not silently
     * reset the chemistry.
     */
    slot_status_t st;
    test_engine_get_status((uint8_t)slot, &st);
    slot_config_t cfg = st.config;

    char   sbuf[64];
    double num;
    bool   flag;

    if (json_get_str(body, (size_t)len, "chemistry", sbuf, sizeof(sbuf))) {
        cell_chemistry_t chem;
        if (!cell_chemistry_from_name(sbuf, &chem)) {
            return send_error(req, "400 Bad Request", "unknown chemistry");
        }
        cfg.chemistry = chem;
    }
    if (json_get_str(body, (size_t)len, "model", sbuf, sizeof(sbuf))) {
        if (sbuf[0] != '\0' && cell_model_find(sbuf) == NULL) {
            return send_error(req, "400 Bad Request", "unknown model");
        }
        if (!copy_field(cfg.model_name, sizeof(cfg.model_name), sbuf)) {
            return send_error(req, "400 Bad Request", "model name too long");
        }
    }
    if (json_get_str(body, (size_t)len, "serial", sbuf, sizeof(sbuf))) {
        /*
         * Rejected rather than truncated: a half-written barcode on a test
         * record is worse than a failed scan, because it looks like a
         * genuine serial.
         */
        if (!copy_field(cfg.serial, sizeof(cfg.serial), sbuf)) {
            return send_error(req, "400 Bad Request", "serial too long");
        }
    }
    if (json_get_num(body, (size_t)len, "capacity_mah", &num)) {
        cfg.capacity_mah = (float)num;
    }
    if (json_get_num(body, (size_t)len, "charge_c", &num)) {
        cfg.charge_c = (float)num;
    }
    if (json_get_num(body, (size_t)len, "discharge_c", &num)) {
        cfg.discharge_c = (float)num;
    }
    if (json_get_num(body, (size_t)len, "shipping_pct", &num)) {
        if (num <= 0.0 || num > 100.0) {
            return send_error(req, "400 Bad Request", "shipping_pct out of range");
        }
        cfg.shipping_pct = (float)num;
    }
    if (json_get_num(body, (size_t)len, "max_duration_minutes", &num)) {
        cfg.max_duration_minutes = (uint32_t)num;
    }
    if (json_get_bool(body, (size_t)len, "auto_recharge_to_shipping", &flag)) {
        cfg.auto_recharge_to_shipping = flag;
    }
    if (cfg.shipping_pct <= 0.0f) {
        cfg.shipping_pct = SHIPPING_PCT_DEFAULT;
    }

    const esp_err_t err = test_engine_configure((uint8_t)slot, &cfg);
    if (err == ESP_ERR_INVALID_STATE) {
        return send_error(req, "409 Conflict", "slot is running");
    }
    if (err != ESP_OK) {
        return send_error(req, "400 Bad Request", esp_err_to_name(err));
    }

    /* Echo the resolved profile so the client sees what it actually got. */
    test_engine_get_status((uint8_t)slot, &st);
    json_out_t j;
    json_init(&j, s_resp, sizeof(s_resp));
    emit_slot(&j, (uint8_t)slot, &st, false);
    return send_json(req, &j);
}

static esp_err_t h_slot_serial(httpd_req_t *req)
{
    const int slot = slot_from_uri(req->uri);
    if (slot < 0) {
        return send_error(req, "404 Not Found", "bad slot");
    }

    char body[REQ_BUF];
    const int len = read_body(req, body, sizeof(body));
    if (len <= 0) {
        return send_error(req, "400 Bad Request", "missing body");
    }

    char serial[SERIAL_MAX];
    if (!json_get_str(body, (size_t)len, "serial", serial, sizeof(serial))) {
        return send_error(req, "400 Bad Request", "missing serial");
    }
    if (test_engine_set_serial((uint8_t)slot, serial) != ESP_OK) {
        return send_error(req, "500 Internal Server Error", "set failed");
    }
    return send_ok(req);
}

static esp_err_t h_slot_action(httpd_req_t *req)
{
    const int slot = slot_from_uri(req->uri);
    if (slot < 0) {
        return send_error(req, "404 Not Found", "bad slot");
    }

    /*
     * Matched on the trailing segment, not with strstr: "/abort" is a
     * substring of nothing here, but "/pause" and "/resume" would both have
     * to be tested before "/start" if they were, and the ordering trap is
     * exactly what the route table's comment warns about.
     */
    const char *action = strrchr(req->uri, '/');
    if (action == NULL || action[1] == '\0') {
        return send_error(req, "404 Not Found", "unknown action");
    }
    action++;

    esp_err_t err;
    if (strcmp(action, "start") == 0) {
        err = test_engine_start((uint8_t)slot);
    } else if (strcmp(action, "abort") == 0) {
        err = test_engine_abort((uint8_t)slot);
    } else if (strcmp(action, "clear") == 0) {
        err = test_engine_clear_fault((uint8_t)slot);
    } else if (strcmp(action, "pause") == 0) {
        err = test_engine_pause((uint8_t)slot);
    } else if (strcmp(action, "resume") == 0) {
        err = test_engine_resume((uint8_t)slot);
    } else {
        return send_error(req, "404 Not Found", "unknown action");
    }

    if (err == ESP_ERR_INVALID_STATE) {
        return send_error(req, "409 Conflict",
                          "slot is not in a state that accepts this action");
    }
    if (err == ENGINE_ERR_TOO_HOT) {
        return send_error(req, "409 Conflict", "the cell is too hot to charge");
    }
    if (err != ESP_OK) {
        return send_error(req, "500 Internal Server Error", esp_err_to_name(err));
    }
    return send_ok(req);
}

static esp_err_t h_abort_all(httpd_req_t *req)
{
    test_engine_abort_all();
    return send_ok(req);
}

static esp_err_t h_results(httpd_req_t *req)
{
    const uint32_t offset = query_u32(req, "offset", 0);
    uint32_t limit = query_u32(req, "limit", RESULTS_PAGE);
    if (limit == 0 || limit > RESULTS_PAGE) {
        limit = RESULTS_PAGE;
    }

    const size_t total = result_store_history_count();

    json_out_t j;
    chunk_begin(req, &j);
    json_obj_open(&j, NULL);
    json_kv_u(&j, "total", (uint32_t)total);
    json_kv_u(&j, "offset", offset);
    json_arr_open(&j, "results");

    for (uint32_t i = 0; i < limit; i++) {
        slot_result_t r;
        if (result_store_history_at(offset + i, &r) != ESP_OK) {
            break;
        }
        json_sep(&j);
        /* emit_result opens its own object, so wrap it to keep the array
         * elements as plain objects. */
        json_obj_open(&j, NULL);
        json_kv_u(&j, "index", offset + i);
        emit_result(&j, "result", &r);
        json_obj_close(&j);
        if (chunk_flush(req, &j) != ESP_OK) {
            return httpd_resp_send_chunk(req, NULL, 0);
        }
    }

    json_arr_close(&j);
    json_obj_close(&j);
    return chunk_end(req, &j);
}

static esp_err_t h_catalog(httpd_req_t *req)
{
    json_out_t j;
    chunk_begin(req, &j);

    json_obj_open(&j, NULL);

    json_arr_open(&j, "chemistries");
    for (int i = 0; i < CELL_CHEM_COUNT; i++) {
        const cell_chemistry_profile_t *cp = cell_chemistry_get((cell_chemistry_t)i);
        if (cp == NULL) {
            continue;
        }
        json_obj_open(&j, NULL);
        json_kv_str(&j, "name", cp->name);
        json_kv_f(&j, "nominal_v", cp->nominal_v, 2);
        json_kv_f(&j, "charge_v_max", cp->charge_v_max, 3);
        json_kv_f(&j, "discharge_v_min", cp->discharge_v_min, 3);
        json_kv_f(&j, "storage_v", cp->storage_v, 3);
        json_kv_f(&j, "default_charge_c", cp->default_charge_c, 2);
        json_kv_f(&j, "default_discharge_c", cp->default_discharge_c, 2);
        json_kv_f(&j, "charge_term_c", cp->charge_term_c, 3);
        json_kv_f(&j, "temp_min_c", cp->temp_min_c, 1);
        json_kv_f(&j, "temp_max_c", cp->temp_max_c, 1);
        json_kv_f(&j, "rest_tolerance_pct", cp->rest_tolerance_pct, 1);
        json_kv_u(&j, "rest_minutes", cp->rest_minutes);
        json_obj_close(&j);
        if (chunk_flush(req, &j) != ESP_OK) {
            return httpd_resp_send_chunk(req, NULL, 0);
        }
    }
    json_arr_close(&j);

    json_arr_open(&j, "models");
    for (size_t i = 0; i < cell_model_count(); i++) {
        const cell_model_t *m = cell_model_at(i);
        if (m == NULL) {
            continue;
        }
        json_obj_open(&j, NULL);
        json_kv_str(&j, "name", m->name);
        json_kv_str(&j, "manufacturer", m->manufacturer);
        json_kv_str(&j, "chemistry", cell_chemistry_name(m->chemistry));
        json_kv_f(&j, "capacity_mah", m->capacity_mah, 0);
        json_kv_f(&j, "charge_current_max_a", m->charge_current_max_a, 2);
        json_kv_f(&j, "discharge_current_max_a", m->discharge_current_max_a, 2);
        json_kv_f(&j, "charge_v_max", m->charge_v_max, 3);
        json_kv_f(&j, "discharge_v_min", m->discharge_v_min, 3);
        json_kv_bool(&j, "custom", cell_model_is_custom(m));
        json_obj_close(&j);
        if (chunk_flush(req, &j) != ESP_OK) {
            return httpd_resp_send_chunk(req, NULL, 0);
        }
    }
    json_arr_close(&j);

    json_obj_close(&j);
    return chunk_end(req, &j);
}

/*
 * Overrides a chemistry profile and persists it.
 *
 * Every field is optional; what is not supplied keeps its current value, so
 * a client can nudge one cutoff without restating the whole envelope.
 */
static esp_err_t h_chemistry_post(httpd_req_t *req)
{
    const char *name = strrchr(req->uri, '/');
    if (name == NULL || name[1] == '\0') {
        return send_error(req, "404 Not Found", "missing chemistry");
    }
    name++;

    cell_chemistry_t chem;
    if (!cell_chemistry_from_name(name, &chem)) {
        return send_error(req, "404 Not Found", "unknown chemistry");
    }

    const cell_chemistry_profile_t *current = cell_chemistry_get(chem);
    if (current == NULL) {
        return send_error(req, "500 Internal Server Error", "no profile");
    }
    cell_chemistry_profile_t p = *current;

    char body[REQ_BUF];
    const int len = read_body(req, body, sizeof(body));
    if (len <= 0) {
        return send_error(req, "400 Bad Request", "missing body");
    }

    double num;
    if (json_get_num(body, (size_t)len, "nominal_v", &num))           p.nominal_v = (float)num;
    if (json_get_num(body, (size_t)len, "charge_v_max", &num))        p.charge_v_max = (float)num;
    if (json_get_num(body, (size_t)len, "discharge_v_min", &num))     p.discharge_v_min = (float)num;
    if (json_get_num(body, (size_t)len, "storage_v", &num))           p.storage_v = (float)num;
    if (json_get_num(body, (size_t)len, "default_charge_c", &num))    p.default_charge_c = (float)num;
    if (json_get_num(body, (size_t)len, "default_discharge_c", &num)) p.default_discharge_c = (float)num;
    if (json_get_num(body, (size_t)len, "charge_term_c", &num))       p.charge_term_c = (float)num;
    if (json_get_num(body, (size_t)len, "temp_min_c", &num))          p.temp_min_c = (float)num;
    if (json_get_num(body, (size_t)len, "temp_max_c", &num))          p.temp_max_c = (float)num;
    if (json_get_num(body, (size_t)len, "rest_tolerance_pct", &num))  p.rest_tolerance_pct = (float)num;
    if (json_get_num(body, (size_t)len, "rest_minutes", &num))        p.rest_minutes = (uint32_t)num;

    /*
     * Sanity bounds before it goes to flash. cell_profile_resolve() clamps
     * to the unit envelope later, but a profile whose cutoff sits above its
     * charge ceiling would produce a test that terminates instantly, and
     * that is worth rejecting here rather than diagnosing at the bench.
     */
    if (p.charge_v_max <= p.discharge_v_min ||
        p.charge_v_max > BTS_UNIT_MAX_VOLTAGE_V ||
        p.discharge_v_min < 0.0f ||
        p.temp_max_c <= p.temp_min_c ||
        p.default_charge_c <= 0.0f || p.default_discharge_c <= 0.0f) {
        return send_error(req, "400 Bad Request", "profile fails sanity check");
    }

    const esp_err_t err = cell_chemistry_override_save(chem, &p);
    if (err != ESP_OK) {
        return send_error(req, "500 Internal Server Error", esp_err_to_name(err));
    }
    ESP_LOGI(TAG, "chemistry %s overridden", p.name);
    return send_ok(req);
}

/*
 * Custom cell models, stored in NVS beside the built-ins.
 *
 *   POST   /api/model/<name>   add, or replace the custom model of that name
 *   DELETE /api/model/<name>   remove it
 *
 * The name comes from the URI and is the model's identity; the body carries
 * the figures. Required: chemistry and capacity_mah. Optional, 0 to inherit
 * the chemistry: charge_current_max_a, discharge_current_max_a, charge_v_max,
 * discharge_v_min; manufacturer is free text.
 *
 * Refusals say why, so a host uploading a profile file can report the bad
 * entry: 400 for a bad name or figures, 409 for a built-in's name, 507 when
 * all CELL_CUSTOM_MAX are in use, 404 deleting a model that is not custom.
 * The catalog (GET /api/catalog, and BLE 0008/0009) lists the custom models
 * after the built-ins and marks them "custom": true.
 */
static const char *model_name_from_uri(httpd_req_t *req)
{
    const char *name = strrchr(req->uri, '/');
    if (name == NULL || name[1] == '\0') {
        return NULL;
    }
    return name + 1;
}

static esp_err_t h_model_post(httpd_req_t *req)
{
    const char *name = model_name_from_uri(req);
    if (name == NULL) {
        return send_error(req, "404 Not Found", "missing model name");
    }

    char body[REQ_BUF];
    const int len = read_body(req, body, sizeof(body));
    if (len <= 0) {
        return send_error(req, "400 Bad Request", "missing body");
    }

    cell_model_t m;
    memset(&m, 0, sizeof(m));
    if (strlen(name) >= CELL_CUSTOM_NAME_MAX) {
        return send_error(req, "400 Bad Request", "model name too long (7 max)");
    }
    snprintf(m.name, sizeof(m.name), "%s", name);

    char sbuf[CELL_NAME_MAX * 2];
    if (!json_get_str(body, (size_t)len, "chemistry", sbuf, sizeof(sbuf)) ||
        !cell_chemistry_from_name(sbuf, &m.chemistry)) {
        return send_error(req, "400 Bad Request", "missing or unknown chemistry");
    }
    if (json_get_str(body, (size_t)len, "manufacturer", sbuf, sizeof(sbuf))) {
        if (!copy_field(m.manufacturer, sizeof(m.manufacturer), sbuf)) {
            return send_error(req, "400 Bad Request", "manufacturer too long");
        }
    }

    double num;
    if (!json_get_num(body, (size_t)len, "capacity_mah", &num)) {
        return send_error(req, "400 Bad Request", "missing capacity_mah");
    }
    m.capacity_mah = (float)num;
    if (json_get_num(body, (size_t)len, "charge_current_max_a", &num))    m.charge_current_max_a = (float)num;
    if (json_get_num(body, (size_t)len, "discharge_current_max_a", &num)) m.discharge_current_max_a = (float)num;
    if (json_get_num(body, (size_t)len, "charge_v_max", &num))            m.charge_v_max = (float)num;
    if (json_get_num(body, (size_t)len, "discharge_v_min", &num))         m.discharge_v_min = (float)num;

    const esp_err_t err = cell_model_custom_save(&m);
    switch (err) {
    case ESP_OK:
        return send_ok(req);
    case ESP_ERR_INVALID_ARG:
        return send_error(req, "400 Bad Request",
                          "model fails validation (name A-Z 0-9 - _, 7 max; "
                          "capacity > 0; figures inside the unit envelope)");
    case ESP_ERR_NOT_ALLOWED:
        return send_error(req, "409 Conflict", "name is a built-in model");
    case ESP_ERR_NO_MEM:
        return send_error(req, "507 Insufficient Storage", "custom model store is full");
    default:
        return send_error(req, "500 Internal Server Error", esp_err_to_name(err));
    }
}

static esp_err_t h_model_delete(httpd_req_t *req)
{
    const char *name = model_name_from_uri(req);
    if (name == NULL) {
        return send_error(req, "404 Not Found", "missing model name");
    }
    const esp_err_t err = cell_model_custom_delete(name);
    if (err == ESP_ERR_NOT_FOUND) {
        return send_error(req, "404 Not Found", "no custom model of that name");
    }
    if (err != ESP_OK) {
        return send_error(req, "500 Internal Server Error", esp_err_to_name(err));
    }
    return send_ok(req);
}

static esp_err_t h_wifi_post(httpd_req_t *req)
{
    char body[REQ_BUF];
    const int len = read_body(req, body, sizeof(body));
    if (len <= 0) {
        return send_error(req, "400 Bad Request", "missing body");
    }

    /*
     * Buffers twice the field width. json_get_str() truncates silently, so
     * with exact-size buffers a 40-character SSID would arrive as a valid
     * 32-character one and be saved - the device would then spend every
     * boot trying to join a network that does not exist. Over-sized buffers
     * let the over-long value through to wifi_set_credentials(), which
     * refuses it.
     */
    char ssid[66];
    char pass[130] = {0};
    if (!json_get_str(body, (size_t)len, "ssid", ssid, sizeof(ssid))) {
        return send_error(req, "400 Bad Request", "missing ssid");
    }

    /*
     * An explicitly empty SSID forgets the network. Without this there was
     * no way back from a wrong one short of erasing flash: the device would
     * keep scanning for it on every boot, unsettling the AP each time.
     */
    if (ssid[0] == '\0') {
        const esp_err_t err = wifi_forget_credentials();
        if (err == ESP_ERR_NOT_FINISHED) {
            return send_error(req, "503 Service Unavailable",
                              "forgotten, but the radio is busy; AP only "
                              "from the next restart");
        }
        if (err != ESP_OK) {
            return send_error(req, "500 Internal Server Error", "erase failed");
        }
        return send_ok(req);
    }
    (void)json_get_str(body, (size_t)len, "password", pass, sizeof(pass));

    /*
     * WPA2 needs 8 to 63 characters (64 is the raw hex PSK). Anything from 1
     * to 7 can never join, and would only surface as a silent auth failure
     * after the operator has walked away.
     */
    const size_t plen = strlen(pass);
    if (plen > 0 && plen < 8) {
        return send_error(req, "400 Bad Request",
                          "password must be 8 or more characters, or empty "
                          "for an open network");
    }

    const esp_err_t err = wifi_set_credentials(ssid, pass);
    if (err == ESP_ERR_INVALID_SIZE) {
        return send_error(req, "400 Bad Request",
                          "SSID is limited to 32 characters, password to 64");
    }
    if (err == ESP_ERR_NOT_FINISHED) {
        return send_error(req, "503 Service Unavailable",
                          "saved, but the radio is busy; it takes effect at "
                          "the next restart");
    }
    if (err != ESP_OK) {
        return send_error(req, "500 Internal Server Error", "save failed");
    }
    return send_ok(req);
}

/*
 * What the setup page needs to show the WiFi card.
 *
 * The password is deliberately absent: it is write-only through this API.
 * Reading it back would hand the site network's key to anyone who can reach
 * the open SoftAP, which is a strictly worse trade than an operator having
 * to retype it.
 */
static esp_err_t h_wifi_get(httpd_req_t *req)
{
    wifi_mgr_info_t info;
    wifi_mgr_get_info(&info);

    json_out_t j;
    json_init(&j, s_resp, sizeof(s_resp));
    json_obj_open(&j, NULL);
    json_kv_str(&j, "ssid", info.ssid);
    json_kv_bool(&j, "connected", info.connected);
    json_kv_str(&j, "ip", info.ip);
    json_kv_bool(&j, "ap_active", info.ap_active);
    json_kv_str(&j, "ap_ssid", info.ap_ssid);
    json_kv_str(&j, "ap_ip", info.ap_ip);
    json_kv_i(&j, "rssi", info.rssi);
    json_obj_close(&j);
    return send_json(req, &j);
}

/* ------------------------------------------------------------------ */
/* Firmware update                                                    */
/* ------------------------------------------------------------------ */

static esp_err_t h_ota_get(httpd_req_t *req)
{
    ota_status_t st;
    ota_get_status(&st);

    json_out_t j;
    json_init(&j, s_resp, sizeof(s_resp));
    json_obj_open(&j, NULL);
    json_kv_str(&j, "version", st.version);
    json_kv_str(&j, "date", st.date);
    json_kv_str(&j, "time", st.time);
    json_kv_str(&j, "idf_version", st.idf_ver);
    json_kv_str(&j, "elf_sha", st.elf_sha);
    json_kv_str(&j, "running", st.running_label);
    json_kv_str(&j, "next", st.next_label);
    json_kv_bool(&j, "pending_verify", st.pending_verify);
    json_kv_bool(&j, "confirmed", st.confirmed);
    json_kv_bool(&j, "rollback_possible", st.rollback_possible);
    json_kv_bool(&j, "key_set", st.key_set);
    json_kv_bool(&j, "in_progress", st.in_progress);
    json_kv_u(&j, "uptime_s", st.uptime_s);
    json_obj_close(&j);
    return send_json(req, &j);
}

static esp_err_t h_ota_key_post(httpd_req_t *req)
{
    char body[REQ_BUF];
    const int len = read_body(req, body, sizeof(body));
    if (len <= 0) {
        return send_error(req, "400 Bad Request", "missing body");
    }

    /*
     * Twice the field width, for the reason h_wifi_post() gives: the JSON
     * parser truncates without saying so. With exact-size buffers a 70
     * character key was cut to 64 and saved, and the operator walked away
     * holding a key the unit did not have - found on the bench. Over-sized
     * buffers let ota_key_set() see the real length and refuse it.
     */
    char current[2 * OTA_KEY_MAX] = {0};
    char next[2 * OTA_KEY_MAX]    = {0};
    (void)json_get_str(body, (size_t)len, "current", current, sizeof(current));
    if (!json_get_str(body, (size_t)len, "key", next, sizeof(next))) {
        return send_error(req, "400 Bad Request", "missing key");
    }

    const esp_err_t err = ota_key_set(current, next);
    if (err == ESP_ERR_INVALID_STATE) {
        return send_error(req, "403 Forbidden", "current key does not match");
    }
    if (err == ESP_ERR_INVALID_SIZE) {
        return send_error(req, "400 Bad Request",
                          "key is limited to 64 characters");
    }
    if (err != ESP_OK) {
        return send_error(req, "500 Internal Server Error", esp_err_to_name(err));
    }
    return send_ok(req);
}

/*
 * Counts slots that a restart would cut short.
 *
 * Two views, because either alone misses a case. The BTS bits catch a slot
 * driven straight through the register API, which the engine never saw; the
 * engine states catch a test resting between phases, where the converter is
 * off but the test is very much in progress. Paused slots are not counted:
 * test_engine_init() leaves a paused slot held across a reboot, so a restart
 * does not disturb it.
 */
static int slots_a_restart_would_stop(void)
{
    bts_snapshot_t snap;
    bts_link_get_snapshot(&snap);

    int busy = 0;
    for (uint8_t slot = 0; slot < SLOT_COUNT; slot++) {
        const bts_channel_state_t *ch = &snap.channel[slot];
        const bool bts_running = ch->valid && !ch->paused &&
                                 (ch->status_bits & BTS_STATUS_RUNNING) != 0;

        slot_status_t st;
        test_engine_get_status(slot, &st);
        bool engine_busy;
        switch (st.state) {
        case SLOT_STATE_IDLE:
        case SLOT_STATE_COMPLETE:
        case SLOT_STATE_FAULT:
        case SLOT_STATE_ABORTED:
        case SLOT_STATE_BTS_PAUSED:
            engine_busy = false;
            break;
        default:
            engine_busy = true;
            break;
        }

        if (bts_running || engine_busy) {
            busy++;
        }
    }
    return busy;
}

/*
 * Streams the posted image into the spare partition.
 *
 * The body is the raw .bin, not multipart: parsing a multipart envelope on
 * the way to flash would mean finding the boundary in a stream being written
 * sector by sector, for no gain. The page posts the File object directly,
 * and curl needs --data-binary.
 *
 * Every error path aborts the OTA and returns a failure, which closes the
 * socket - the rest of the request body is still coming and there is no
 * point draining a megabyte of it to keep the connection alive.
 */
static esp_err_t h_ota_post(httpd_req_t *req)
{
    static char chunk[OTA_CHUNK];

    if (!ota_key_is_set()) {
        return send_error(req, "403 Forbidden",
                          "no update key is set; set one before updating");
    }

    char key[OTA_KEY_MAX] = {0};
    if (httpd_req_get_hdr_value_str(req, "X-OTA-Key", key,
                                    sizeof(key)) != ESP_OK ||
        !ota_key_check(key)) {
        ESP_LOGW(TAG, "firmware upload refused: bad or missing key");
        return send_error(req, "403 Forbidden", "bad or missing X-OTA-Key");
    }

    if (req->content_len == 0) {
        return send_error(req, "400 Bad Request", "empty body");
    }

    /*
     * The restart at the end stops every slot that is not paused - see
     * stop_unheld_channels() in test_engine.c, which has to, because a
     * freshly booted proxy cannot know what an unheld channel is doing. So
     * an update in the middle of a shift would end every running test. That
     * is refused unless the caller says it means it with ?force=1.
     */
    const int busy = slots_a_restart_would_stop();
    if (busy > 0 && query_u32(req, "force", 0) == 0) {
        /* Under 160 with the JSON envelope, which is send_error's body. */
        char msg[112];
        snprintf(msg, sizeof(msg),
                 "%d slot%s running; the restart would stop %s. "
                 "Pause or finish them, or add ?force=1",
                 busy, busy == 1 ? " is" : "s are", busy == 1 ? "it" : "them");
        return send_error(req, "409 Conflict", msg);
    }

    /*
     * Shed every load this board controls before the radio and the flash
     * start working hard. An upload browned the ESP32 out on its backup cell;
     * the strip and the slots are the two things it can switch off. All slots
     * are stopped - the restart at the end would stop the unheld ones anyway,
     * and a slot already refused above as running cannot reach here without
     * ?force=1. The LEDs stay dark for the rest of the update; the restart
     * brings them back.
     */
    led_strip_blank();
    (void)test_engine_abort_all();
    ESP_LOGW(TAG, "firmware upload: all slots stopped and slot LEDs blanked "
                  "to conserve power");

    esp_err_t err = ota_begin((size_t)req->content_len);
    if (err != ESP_OK) {
        /* No update after all: give the indicators back. */
        led_strip_resume();
    }
    if (err == ESP_ERR_INVALID_STATE) {
        return send_error(req, "409 Conflict", "an update is already running");
    }
    if (err == ESP_ERR_INVALID_SIZE) {
        return send_error(req, "413 Payload Too Large",
                          "image is larger than the partition");
    }
    if (err != ESP_OK) {
        return send_error(req, "500 Internal Server Error", esp_err_to_name(err));
    }

    ESP_LOGW(TAG, "firmware upload started, %d bytes", req->content_len);

    size_t remaining = (size_t)req->content_len;
    int    stalls    = 0;
    while (remaining > 0) {
        const size_t want = (remaining < sizeof(chunk)) ? remaining : sizeof(chunk);
        const int got = httpd_req_recv(req, chunk, want);
        if (got == HTTPD_SOCK_ERR_TIMEOUT && ++stalls < OTA_MAX_STALLS) {
            continue;       /* slow client, not a failed one - yet */
        }
        if (got <= 0) {
            ota_abort();
            led_strip_resume();
            ESP_LOGE(TAG, "upload socket failed with %u bytes to go",
                     (unsigned)remaining);
            return send_error(req, "400 Bad Request", "upload interrupted");
        }

        err = ota_write(chunk, (size_t)got);
        if (err != ESP_OK) {
            ota_abort();
            led_strip_resume();
            return send_error(req,
                              err == OTA_ERR_BAD_IMAGE
                                  ? "400 Bad Request"
                                  : "500 Internal Server Error",
                              err == OTA_ERR_BAD_IMAGE
                                  ? "not a valid image for this device"
                                  : esp_err_to_name(err));
        }
        remaining -= (size_t)got;
        stalls     = 0;
    }

    err = ota_finish();
    if (err != ESP_OK) {
        led_strip_resume();
        return send_error(req, "400 Bad Request",
                          err == OTA_ERR_BAD_IMAGE
                              ? "image failed verification"
                              : esp_err_to_name(err));
    }

    /*
     * Answer before restarting, and leave time for the response to reach the
     * client - a reboot inside the handler would look like a failed upload
     * from the browser's side.
     */
    const esp_err_t sent = send_ok(req);
    ota_schedule_restart(1500);
    return sent;
}

/* ------------------------------------------------------------------ */
/* Setup page                                                         */
/* ------------------------------------------------------------------ */

/*
 * The one HTML page: unit state, WiFi credentials and firmware update.
 *
 * Served from flash with no templating - everything on it is filled in by
 * fetch() against the JSON API, so the page itself is a constant and the
 * API stays the single source of truth.
 */
static esp_err_t h_root(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, index_html_start,
                           (size_t)(index_html_end - index_html_start - 1));
}

/*
 * Raw register dump, for bring-up and for verifying the block strides
 * against a live unit. Not part of the control surface.
 */
static esp_err_t h_registers(httpd_req_t *req)
{
    const uint32_t addr  = query_u32(req, "addr", 0);
    uint32_t       count = query_u32(req, "count", 8);
    if (count == 0 || count > 32) {
        count = 32;
    }
    if (addr % BTS_REGISTER_SIZE != 0) {
        return send_error(req, "400 Bad Request", "addr must be a multiple of 4");
    }

    float values[32];
    const esp_err_t err = bts_link_read_block((uint16_t)addr, values, count);

    json_out_t j;
    json_init(&j, s_resp, sizeof(s_resp));
    json_obj_open(&j, NULL);
    json_kv_u(&j, "addr", addr);
    json_kv_u(&j, "count", count);
    json_kv_bool(&j, "ok", err == ESP_OK);
    if (err != ESP_OK) {
        json_kv_str(&j, "error", esp_err_to_name(err));
    } else {
        json_arr_open(&j, "values");
        for (uint32_t i = 0; i < count; i++) {
            json_sep(&j);
            json_kv_f(&j, NULL, values[i], 4);
        }
        json_arr_close(&j);
    }
    json_obj_close(&j);
    return send_json(req, &j);
}

/*
 * Generic register write, the mirror of the read-only GET above.
 *
 * Deliberately unguarded beyond the address checks: this is the escape
 * hatch for bring-up and for anything the typed endpoints do not cover, and
 * the unit enforces its own RW access list per register.
 */
static esp_err_t h_registers_post(httpd_req_t *req)
{
    char body[REQ_BUF];
    const int len = read_body(req, body, sizeof(body));
    if (len <= 0) {
        return send_error(req, "400 Bad Request", "missing body");
    }

    double addr_num;
    double value_num;
    if (!json_get_num(body, (size_t)len, "addr", &addr_num)) {
        return send_error(req, "400 Bad Request", "missing addr");
    }
    if (!json_get_num(body, (size_t)len, "value", &value_num)) {
        return send_error(req, "400 Bad Request", "missing value");
    }
    if (addr_num < 0.0 ||
        addr_num > (double)((BTS_TOTAL_REGISTERS - 1) * BTS_REGISTER_SIZE)) {
        return send_error(req, "400 Bad Request", "addr out of range");
    }

    const uint32_t addr = (uint32_t)addr_num;
    if (addr % BTS_REGISTER_SIZE != 0) {
        return send_error(req, "400 Bad Request", "addr must be a multiple of 4");
    }

    const esp_err_t err = bts_link_write_reg((uint16_t)addr, (float)value_num);
    if (err != ESP_OK) {
        return send_error(req, "502 Bad Gateway", esp_err_to_name(err));
    }
    return send_ok(req);
}

/* ------------------------------------------------------------------ */
/* Calibration                                                        */
/* ------------------------------------------------------------------ */

static void emit_cal(json_out_t *j, const bts_cal_state_t *cal)
{
    json_obj_open(j, "calibration");
    json_kv_bool(j, "active", cal->active);
    json_kv_u(j, "slot", cal->slot);
    json_kv_u(j, "status", cal->status_bits);
    json_kv_u(j, "result", cal->result);
    json_kv_str(j, "result_text", bts_link_cal_result_name(cal->result));

    /* The status bits broken out, so a client does not have to carry its own
     * copy of the bit numbering. */
    json_obj_open(j, "captures");
    json_kv_bool(j, "voltage_low",  (cal->status_bits & BTS_CAL_ST_V_LOW) != 0);
    json_kv_bool(j, "voltage_high", (cal->status_bits & BTS_CAL_ST_V_HIGH) != 0);
    json_kv_bool(j, "current_zero", (cal->status_bits & BTS_CAL_ST_I_ZERO) != 0);
    json_kv_bool(j, "current_loaded", (cal->status_bits & BTS_CAL_ST_I_LOADED) != 0);
    json_kv_bool(j, "voltage_computed", (cal->status_bits & BTS_CAL_ST_V_COMPUTED) != 0);
    json_kv_bool(j, "current_computed", (cal->status_bits & BTS_CAL_ST_I_COMPUTED) != 0);
    json_kv_bool(j, "saved", (cal->status_bits & BTS_CAL_ST_SAVED) != 0);
    json_kv_bool(j, "driving", (cal->status_bits & BTS_CAL_ST_DRIVING) != 0);
    json_kv_bool(j, "failed", (cal->status_bits & BTS_CAL_ST_FAILED) != 0);
    json_obj_close(j);

    json_obj_open(j, "live");
    json_kv_f(j, "ads_v_pu", cal->ads_v_pu, 5);
    json_kv_f(j, "ads_i_pu", cal->ads_i_pu, 5);
    json_kv_f(j, "ads_v_v", cal->ads_v_v, 4);
    json_kv_f(j, "ads_i_a", cal->ads_i_a, 4);
    json_kv_f(j, "f28_v_pu", cal->f28_v_pu, 5);
    json_kv_f(j, "f28_i_pu", cal->f28_i_pu, 5);
    json_kv_f(j, "f28_v_v", cal->f28_v_v, 4);
    json_kv_f(j, "f28_i_a", cal->f28_i_a, 4);
    json_kv_f(j, "temp_c", cal->temp_c, 1);
    json_obj_close(j);

    json_obj_open(j, "ticks");
    json_kv_bool(j, "voltage_valid", cal->v_tick);
    json_kv_bool(j, "current_valid", cal->i_tick);
    json_obj_close(j);

    json_obj_close(j);
}

static esp_err_t h_calibration_get(httpd_req_t *req)
{
    bts_snapshot_t snap;
    bts_link_get_snapshot(&snap);

    json_out_t j;
    json_init(&j, s_resp, sizeof(s_resp));
    json_obj_open(&j, NULL);
    emit_cal(&j, &snap.cal);

    /* The persisted gains of the selected slot, so a client can show a
     * before/after table without a second round trip. */
    if (snap.cal.slot < BTS_NUM_CHANNELS) {
        float gains[12];
        if (bts_link_read_block(BTS_CAL_ADDR(snap.cal.slot, BTS_CAL_F28V_GAIN),
                                gains, 12) == ESP_OK) {
            json_obj_open(&j, "gains");
            json_kv_f(&j, "f28v_gain", gains[0], 6);
            json_kv_f(&j, "f28v_offset", gains[1], 6);
            json_kv_f(&j, "f28i_gain", gains[2], 6);
            json_kv_f(&j, "f28i_offset", gains[3], 6);
            json_kv_f(&j, "iout_gain_pu", gains[4], 6);
            json_kv_f(&j, "iout_offset_pu", gains[5], 6);
            json_kv_f(&j, "iout_gain_a", gains[6], 6);
            json_kv_f(&j, "iout_offset_a", gains[7], 6);
            json_kv_f(&j, "vout_gain_pu", gains[8], 6);
            json_kv_f(&j, "vout_offset_pu", gains[9], 6);
            json_kv_f(&j, "vout_gain_v", gains[10], 6);
            json_kv_f(&j, "vout_offset_v", gains[11], 6);
            json_obj_close(&j);
        }
    }
    json_obj_close(&j);
    return send_json(req, &j);
}

/* Reports the command's outcome, with the unit's refusal code spelled out. */
static esp_err_t send_cal_result(httpd_req_t *req, esp_err_t err, uint32_t result)
{
    if (err == ESP_ERR_INVALID_ARG) {
        return send_error(req, "400 Bad Request", "argument out of range");
    }
    if (err != ESP_OK) {
        return send_error(req, "502 Bad Gateway", esp_err_to_name(err));
    }
    if (result != BTS_CAL_ERR_OK) {
        return send_error(req, "409 Conflict", bts_link_cal_result_name(result));
    }
    return send_ok(req);
}

/*
 * One number out of the body, for the three commands that carry an
 * argument. Returns false and answers the request when it is absent.
 */
static bool cal_body_num(httpd_req_t *req, const char *key, double *out,
                         esp_err_t *sent)
{
    char body[REQ_BUF];
    const int len = read_body(req, body, sizeof(body));
    if (len <= 0 || !json_get_num(body, (size_t)len, key, out)) {
        *sent = send_error(req, "400 Bad Request", "missing argument");
        return false;
    }
    return true;
}

static esp_err_t h_cal_enter(httpd_req_t *req)
{
    double slot;
    esp_err_t sent;
    if (!cal_body_num(req, "slot", &slot, &sent)) {
        return sent;
    }
    if (slot < 0.0 || slot >= (double)SLOT_COUNT) {
        return send_error(req, "400 Bad Request", "bad slot");
    }

    uint32_t result = 0;
    const esp_err_t err = bts_link_cal_enter((uint8_t)slot, &result);
    return send_cal_result(req, err, result);
}

static esp_err_t h_cal_exit(httpd_req_t *req)
{
    uint32_t result = 0;
    const esp_err_t err = bts_link_cal_exit(&result);
    return send_cal_result(req, err, result);
}

static esp_err_t h_cal_clear(httpd_req_t *req)
{
    uint32_t result = 0;
    const esp_err_t err = bts_link_cal_clear(&result);
    return send_cal_result(req, err, result);
}

static esp_err_t h_cal_voltage(httpd_req_t *req)
{
    double measured;
    esp_err_t sent;
    if (!cal_body_num(req, "measured_v", &measured, &sent)) {
        return sent;
    }

    uint32_t result = 0;
    const esp_err_t err = bts_link_cal_capture_voltage((float)measured, &result);
    return send_cal_result(req, err, result);
}

static esp_err_t h_cal_zero_current(httpd_req_t *req)
{
    uint32_t result = 0;
    const esp_err_t err = bts_link_cal_zero_current(&result);
    return send_cal_result(req, err, result);
}

static esp_err_t h_cal_fixed_current(httpd_req_t *req)
{
    double pu;
    esp_err_t sent;
    if (!cal_body_num(req, "pu", &pu, &sent)) {
        return sent;
    }

    uint32_t result = 0;
    const esp_err_t err = bts_link_cal_set_fixed_current((float)pu, &result);
    return send_cal_result(req, err, result);
}

static esp_err_t h_cal_current(httpd_req_t *req)
{
    double measured;
    esp_err_t sent;
    if (!cal_body_num(req, "measured_a", &measured, &sent)) {
        return sent;
    }

    uint32_t result = 0;
    const esp_err_t err = bts_link_cal_capture_current((float)measured, &result);
    return send_cal_result(req, err, result);
}

static esp_err_t h_cal_save(httpd_req_t *req)
{
    uint32_t result = 0;
    const esp_err_t err = bts_link_cal_compute_save(&result);
    return send_cal_result(req, err, result);
}

/*
 * Bus-level I2C diagnostic, for bring-up.
 *
 * Distinguishes "a line is stuck low" (wiring, pull-ups) from "the bus is
 * idle but nothing answers" (address, power, SDA/SCL swapped) - both of
 * which surface as a bare ESP_ERR_TIMEOUT through /api/registers.
 */
static esp_err_t h_i2c_diag(httpd_req_t *req)
{
    bts_bus_diag_t diag;
    uint8_t found[16];
    const int n = bts_link_bus_diagnose(&diag, found, (int)(sizeof(found) / sizeof(found[0])));

    json_out_t j;
    json_init(&j, s_resp, sizeof(s_resp));
    json_obj_open(&j, NULL);
    json_kv_bool(&j, "sda_high", diag.sda_high);
    json_kv_bool(&j, "scl_high", diag.scl_high);
    json_kv_u(&j, "expected_addr", BTS_I2C_ADDRESS);
    json_kv_u(&j, "targets_found", (uint32_t)n);

    json_arr_open(&j, "addresses");
    const int shown = (n < (int)(sizeof(found) / sizeof(found[0])))
                          ? n : (int)(sizeof(found) / sizeof(found[0]));
    for (int i = 0; i < shown; i++) {
        json_sep(&j);
        json_kv_u(&j, NULL, found[i]);
    }
    json_arr_close(&j);

    const char *verdict;
    if (!diag.sda_high || !diag.scl_high) {
        verdict = "a bus line is stuck low - check pull-ups and wiring";
    } else if (n == 0) {
        verdict = "bus idle but no target answered - check address, power, "
                  "or whether SDA and SCL are swapped";
    } else {
        verdict = "bus healthy";
    }
    json_kv_str(&j, "verdict", verdict);
    json_obj_close(&j);
    return send_json(req, &j);
}

/* Preflight for the cross-origin POSTs above. */
static esp_err_t h_options(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, POST, DELETE, OPTIONS");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type");
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, NULL, 0);
}

/* ------------------------------------------------------------------ */
/* Registration                                                       */
/* ------------------------------------------------------------------ */

/*
 * Slot routing.
 *
 * httpd_uri_match_wildcard() only honours a TRAILING asterisk. A pattern
 * with the wildcard in the middle, such as the slot number followed by an
 * action segment, never matches: the matcher compares the literal prefix up
 * to the asterisk and then accepts any tail. Registering the per-action
 * patterns individually therefore does not work - they all collapse onto
 * the "/api/slot/" prefix, and whichever was registered first wins every
 * request. That is what made a config POST return 405: the GET pattern
 * matched it first.
 *
 * So one pattern is registered per method and the trailing segment is
 * dispatched here. h_slot_get/h_slot_result already parse the slot number
 * out of the URI themselves, so this only has to pick the handler.
 */
static esp_err_t h_slot_get_dispatch(httpd_req_t *req)
{
    if (strstr(req->uri, "/result") != NULL) {
        return h_slot_result(req);
    }
    return h_slot_get(req);
}

static esp_err_t h_slot_post_dispatch(httpd_req_t *req)
{
    if (strstr(req->uri, "/config") != NULL) {
        return h_slot_config(req);
    }
    if (strstr(req->uri, "/serial") != NULL) {
        return h_slot_serial(req);
    }
    /* Everything else is a bare action verb; h_slot_action matches it on the
     * trailing segment and 404s what it does not recognise. */
    return h_slot_action(req);
}

/*
 * Calibration actions, dispatched the same way and for the same reason: the
 * wildcard would otherwise collapse every /api/calibration/<action> onto one
 * pattern and hand them all to whichever was registered first.
 */
static esp_err_t h_cal_post_dispatch(httpd_req_t *req)
{
    const char *action = strrchr(req->uri, '/');
    if (action == NULL || action[1] == '\0') {
        return send_error(req, "404 Not Found", "missing action");
    }
    action++;

    if (strcmp(action, "enter") == 0)         return h_cal_enter(req);
    if (strcmp(action, "exit") == 0)          return h_cal_exit(req);
    if (strcmp(action, "clear") == 0)         return h_cal_clear(req);
    if (strcmp(action, "voltage") == 0)       return h_cal_voltage(req);
    if (strcmp(action, "zero_current") == 0)  return h_cal_zero_current(req);
    if (strcmp(action, "fixed_current") == 0) return h_cal_fixed_current(req);
    if (strcmp(action, "current") == 0)       return h_cal_current(req);
    if (strcmp(action, "save") == 0)          return h_cal_save(req);

    return send_error(req, "404 Not Found", "unknown calibration action");
}

static const httpd_uri_t s_routes[] = {
    { .uri = "/",                    .method = HTTP_GET,  .handler = h_root         },
    { .uri = "/index.html",          .method = HTTP_GET,  .handler = h_root         },
    { .uri = "/api/status",          .method = HTTP_GET,  .handler = h_status       },
    { .uri = "/api/catalog",         .method = HTTP_GET,  .handler = h_catalog      },
    { .uri = "/api/results",         .method = HTTP_GET,  .handler = h_results      },
    { .uri = "/api/registers",       .method = HTTP_GET,  .handler = h_registers    },
    { .uri = "/api/registers",       .method = HTTP_POST, .handler = h_registers_post },
    { .uri = "/api/calibration",     .method = HTTP_GET,  .handler = h_calibration_get },
    { .uri = "/api/i2c_diag",        .method = HTTP_GET,  .handler = h_i2c_diag     },
    { .uri = "/api/abort_all",       .method = HTTP_POST, .handler = h_abort_all    },
    { .uri = "/api/wifi",            .method = HTTP_GET,  .handler = h_wifi_get     },
    { .uri = "/api/wifi",            .method = HTTP_POST, .handler = h_wifi_post    },
    /*
     * `/api/ota` before `/api/ota/key`: both are exact patterns so the order
     * does not matter to the matcher, but keeping the bare path first mirrors
     * how the calibration pair above is written.
     */
    { .uri = "/api/ota",             .method = HTTP_GET,  .handler = h_ota_get      },
    { .uri = "/api/ota",             .method = HTTP_POST, .handler = h_ota_post     },
    { .uri = "/api/ota/key",         .method = HTTP_POST, .handler = h_ota_key_post },
    { .uri = "/api/chemistry/*",     .method = HTTP_POST, .handler = h_chemistry_post },
    { .uri = "/api/model/*",         .method = HTTP_POST,   .handler = h_model_post   },
    { .uri = "/api/model/*",         .method = HTTP_DELETE, .handler = h_model_delete },
    /*
     * One entry per method; the action is dispatched from the trailing
     * segment above. These must stay after the exact paths, because the
     * matcher takes the first registered pattern that matches.
     */
    { .uri = "/api/calibration/*",   .method = HTTP_POST, .handler = h_cal_post_dispatch  },
    { .uri = "/api/slot/*",          .method = HTTP_POST, .handler = h_slot_post_dispatch },
    { .uri = "/api/slot/*",          .method = HTTP_GET,  .handler = h_slot_get_dispatch  },
    { .uri = "/*",                   .method = HTTP_OPTIONS, .handler = h_options   },
};

esp_err_t web_api_init(const web_api_config_t *config)
{
    const web_api_config_t defaults = {
        .ap_ssid = "BTS-Tester",
        .ap_password = NULL,
        .port = 80,
    };
    if (config == NULL) {
        config = &defaults;
    }

    esp_err_t err = wifi_mgr_start(config->ap_ssid, config->ap_password);
    if (err != ESP_OK) {
        return err;
    }

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port      = config->port ? config->port : 80;
    cfg.max_uri_handlers = sizeof(s_routes) / sizeof(s_routes[0]) + 2;
    cfg.stack_size       = 8192;
    cfg.lru_purge_enable = true;
    /* Wildcards in the route table need the matcher that understands them. */
    cfg.uri_match_fn     = httpd_uri_match_wildcard;

    err = httpd_start(&s_server, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start: %s", esp_err_to_name(err));
        return err;
    }

    for (size_t i = 0; i < sizeof(s_routes) / sizeof(s_routes[0]); i++) {
        err = httpd_register_uri_handler(s_server, &s_routes[i]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "route %s: %s", s_routes[i].uri, esp_err_to_name(err));
            return err;
        }
    }

    ESP_LOGI(TAG, "HTTP API on port %u", cfg.server_port);
    return ESP_OK;
}

bool web_api_sta_connected(void)
{
    return wifi_mgr_connected();
}
