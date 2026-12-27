/*
 * bts_link.c
 *
 * I2C transport and polling loop for the TIDA-010086 BTS unit.
 */

#include <string.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "driver/i2c_master.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_check.h"
#include "esp_timer.h"
#include "bts_link.h"

static const char *TAG = "bts_link";

/*
 * Per-transfer timeout. The longest transfer is a 32-register HTTP read,
 * 2 + 1 + 128 bytes - ~1.2 k bit times, ~8 ms at 150 kHz, and still well
 * inside this if the bus is ever run slower again.
 */
#define BTS_XFER_TIMEOUT_MS     200

/*
 * Bus clock: 150 kHz since 2026-11-12.
 *
 * HISTORY. It ran at 50 kHz against the BTS board's 10 kOhm pull-ups, which
 * over the ribbon rise in ~850 ns at 100 pF - too slow for anything faster.
 * With cells fitted and converters switching, reads came back with values
 * from the wrong registers (a slot 1 "current" of 1262.15, which is slot 8's
 * charge mAh) and status flags flickering, so it was dropped to 20 kHz. That
 * did not cure it.
 *
 * THE HARDWARE FIX. A 4.7 kOhm resistor was added in parallel with each
 * 10 kOhm pull-up on SDA and SCL, ESP32 to C2000: 3.2 kOhm per line. At the
 * same 100 pF that rises in ~270 ns, a third of the time, and a stiffer
 * pull-up is three times harder for coupled switching noise to move. With
 * it, 150 kHz has the rise time to spare - inside standard mode's 1000 ns and
 * fast mode's 300 ns at up to ~110 pF - and the I2C reads were stable with
 * slots charging.
 *
 * Do NOT run this fast on a board without the extra pull-ups: at 10 kOhm the
 * edges miss the bit period and every transfer becomes a gamble. See
 * Docs/hardware-resources.md section 10.
 *
 * Cost of the speed: none. A poll cycle (9 reads, ~460 bytes) takes ~30 ms,
 * so readings refresh about every 280 ms.
 */
#define BTS_I2C_SCL_HZ          150000

/*
 * Minimum gap between two register WRITES to the unit.
 *
 * The C2000 hands each I2C write from CPU2 to CPU1 through a one-slot IPC
 * mailbox, and CPU1 empties it only from task B3, about every 15 ms. A write
 * that arrives while the mailbox is still full has its hand-off DROPPED - the
 * value lands in registers[] but CPU1 never acts on it. CPU1 acts on the mode
 * from the mailbox, so a start sent straight after the five limit writes was
 * the one dropped: the mode register read 3 and the slot never ran.
 *
 * 30 ms is two B3 periods, so the mailbox has always drained before the next
 * write. Reads are not paced - they never reach the mailbox. This is a
 * workaround for the C2000 side; see ToDo 09.
 */
#define BTS_WRITE_GAP_MS        30

static int64_t s_last_write_us;
#define BTS_POLL_TASK_STACK     4096
#define BTS_POLL_TASK_PRIO      6

static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_dev;
static SemaphoreHandle_t       s_bus_mutex;
static SemaphoreHandle_t       s_snap_mutex;
static bts_snapshot_t          s_snapshot;
static bool                    s_stats_live;
static uint32_t                s_poll_interval_ms = 250;
static int                     s_sda_gpio = -1;
static int                     s_scl_gpio = -1;
/*
 * Set by every calibration command so the next poll reads the window even
 * though no channel has reported BTS_STATUS_CALIBRATING yet. Without it a
 * host that enters calibration and immediately asks for the state sees the
 * pre-command snapshot.
 */
static volatile bool           s_cal_poll_due;

/*
 * Stops the unit has not yet been seen to act on. See bts_link.h.
 *
 * STOP_CONFIRM_US has to outlast the unit's soft stop (up to 250 ms), its 8 Hz
 * status refresh (125 ms) and a poll (~280 ms), or a stop that is working would
 * be sent again on top of itself.
 */
#define STOP_CONFIRM_US         800000LL
static volatile bool           s_stop_wanted[BTS_NUM_CHANNELS];
static int64_t                 s_stop_sent_us[BTS_NUM_CHANNELS];

/* A write that fails is tried once more: every one of them is idempotent, and
 * one glitched transfer in the six a start needs used to fail the whole test. */
#define BTS_WRITE_ATTEMPTS      2

/* ------------------------------------------------------------------ */
/* Low-level bus access. Callers must NOT hold s_bus_mutex.            */
/* ------------------------------------------------------------------ */

/*
 * Return the controller to a clean state after a failed transfer.
 *
 * WHY THIS EXISTS. The proxy crashed on 2026-10-08 with a LoadProhibited
 * inside the ESP-IDF v6.1 driver, s_i2c_write_command(), reading from
 * 0xaeaf2135 - an op whose data pointer was 0xaeae49f1 and whose
 * bytes_used was 55108. That op was not one of ours. It came from
 * i2c_master_probe(), which:
 *
 *   - points bus->i2c_trans.ops at an array on ITS OWN STACK and never
 *     clears it, so after it returns the bus holds a dangling op list;
 *   - does not reset the controller FSM on a NACK or a timeout, unlike
 *     the device transfer paths.
 *
 * A late interrupt from a failed probe then gives cmd_semphr
 * unconditionally (i2c_master.c, the non-async branch of the ISR). The
 * next transaction's s_i2c_send_commands() takes that stale semaphore
 * straight away and walks ops[] before its own command list is in
 * charge - reading stack memory the poll task has since reused.
 *
 * It only happened while the C2000 was not answering, because that is the
 * only time this file used to probe during normal running. The fix is not
 * to probe while the poll task runs at all, and to reset the FSM after
 * anything that failed, so no transfer ever inherits a dirty one.
 *
 * i2c_master_bus_reset() is the public way to do what the driver does
 * internally on its own errors: reset the FSM, clear the bus, and return
 * the status to idle. Callers must hold s_bus_mutex.
 */
static void bus_recover(void)
{
    if (s_bus == NULL) {
        return;
    }
    esp_err_t err = i2c_master_bus_reset(s_bus);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "bus reset failed: %s", esp_err_to_name(err));
    }
}

static esp_err_t bus_read_block(uint16_t reg_addr, float *out, size_t count)
{
    if (count == 0 || count > BTS_TOTAL_REGISTERS) {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t addr_buf[2] = {
        (uint8_t)((reg_addr >> 8) & 0xFFu),
        (uint8_t)(reg_addr & 0xFFu),
    };

    /*
     * One transaction for the whole block: the target auto-increments its
     * address after each complete 4-byte register on read.
     */
    /*
     * One lead-in byte.
     *
     * The C2000 target starts clocking data out the instant it
     * acknowledges the repeated start, which is before its interrupt can
     * possibly be serviced. Whatever its transmit register happens to
     * hold at that moment goes onto the wire first, so every reply is
     * preceded by one byte of padding. That is a property of the
     * peripheral, not a bug that can be fixed on the target - so read one
     * extra byte and step over it.
     */
    uint8_t rx[1 + BTS_TOTAL_REGISTERS * BTS_REGISTER_SIZE];
    size_t rx_len = 1u + (count * BTS_REGISTER_SIZE);

    esp_err_t err = i2c_master_transmit_receive(s_dev, addr_buf, sizeof(addr_buf),
                                                rx, rx_len, BTS_XFER_TIMEOUT_MS);
    if (err != ESP_OK) {
        /* Never let the next transfer inherit this one's state. */
        bus_recover();
        return err;
    }

    for (size_t i = 0; i < count; i++) {
        out[i] = bts_wire_to_f32(&rx[1u + (i * BTS_REGISTER_SIZE)]);
    }
    return ESP_OK;
}

static esp_err_t bus_write_reg(uint16_t reg_addr, float value)
{
    /*
     * Called with the bus mutex held, so every write path - limits, mode,
     * calibration, the raw register API - is paced against every other. See
     * BTS_WRITE_GAP_MS.
     */
    const int64_t since_us = esp_timer_get_time() - s_last_write_us;
    if (since_us < (int64_t)BTS_WRITE_GAP_MS * 1000) {
        const int64_t wait_ms = BTS_WRITE_GAP_MS - since_us / 1000;
        vTaskDelay(pdMS_TO_TICKS(wait_ms > 0 ? wait_ms : 1) + 1);
    }

    uint8_t buf[2 + BTS_REGISTER_SIZE];
    buf[0] = (uint8_t)((reg_addr >> 8) & 0xFFu);
    buf[1] = (uint8_t)(reg_addr & 0xFFu);
    bts_f32_to_wire(value, &buf[2]);

    esp_err_t err = ESP_FAIL;
    for (int attempt = 0; attempt < BTS_WRITE_ATTEMPTS && err != ESP_OK; attempt++) {
        err = i2c_master_transmit(s_dev, buf, sizeof(buf), BTS_XFER_TIMEOUT_MS);
        s_last_write_us = esp_timer_get_time();
        if (err != ESP_OK) {
            bus_recover();
        }
    }
    if (err != ESP_OK) {
        return err;
    }

    /*
     * REALIGN THE READ STREAM.
     *
     * The C2000 stages a reply byte as soon as a register address arrives,
     * because it cannot know yet whether a read will follow. A write never
     * sends it, and C2000 builds before 2026-11-11 left it queued - so the
     * first read after any write came back one byte late and decoded as
     * garbage. That read is the next cycle's unit block, and a garbage
     * eTripStatus is what faulted slots 1 and 2 with a "cmpss_trip" the unit
     * never raised, stopping a slot that was running happily.
     *
     * One throwaway read of the register just written absorbs the stray byte
     * whatever the C2000 build, and costs nothing against a 30 ms write gap.
     * On a fixed C2000 it is simply a correct read that is discarded.
     *
     * NOT through bus_read_block(): that keeps a whole-map receive buffer,
     * 1121 bytes, on the caller's stack, and writes come from the NimBLE host
     * task too, whose stack is 4 KB. A resume sent over BLE overflowed it and
     * panicked the proxy (2026-11-12). Five bytes are all this needs.
     */
    {
        const uint8_t addr_buf[2] = {
            (uint8_t)((reg_addr >> 8) & 0xFFu),
            (uint8_t)(reg_addr & 0xFFu),
        };
        uint8_t discard[1 + BTS_REGISTER_SIZE];
        if (i2c_master_transmit_receive(s_dev, addr_buf, sizeof(addr_buf),
                                        discard, sizeof(discard),
                                        BTS_XFER_TIMEOUT_MS) != ESP_OK) {
            bus_recover();
        }
    }
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* Public register access                                             */
/* ------------------------------------------------------------------ */

esp_err_t bts_link_read_block(uint16_t reg_addr, float *out_values, size_t count)
{
    if (out_values == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (xSemaphoreTake(s_bus_mutex, pdMS_TO_TICKS(500)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t err = bus_read_block(reg_addr, out_values, count);
    xSemaphoreGive(s_bus_mutex);
    return err;
}

esp_err_t bts_link_read_reg(uint16_t reg_addr, float *out_value)
{
    return bts_link_read_block(reg_addr, out_value, 1);
}

/* The slot whose mode register this address is, or -1. */
static int mode_reg_slot(uint16_t reg_addr)
{
    if (reg_addr < BTS_SET_BASE ||
        reg_addr >= BTS_SET_BASE + BTS_NUM_CHANNELS * BTS_SET_STRIDE ||
        (reg_addr - BTS_SET_BASE) % BTS_SET_STRIDE != BTS_SET_MODE) {
        return -1;
    }
    return (reg_addr - BTS_SET_BASE) / BTS_SET_STRIDE;
}

/* Not through bts_link_get_snapshot(): that is over 1 KB on the caller's stack,
 * and BLE writes come from the 4 KB NimBLE host task. */
static bool puts_hot_cell_on_charge(int slot, uint32_t mode)
{
    bool hot = false;
    if (xSemaphoreTake(s_snap_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        const bts_channel_state_t *ch = &s_snapshot.channel[slot];
        /* A resume goes the way the paused slot was going, whatever else the
         * mode word says. */
        const bool charge = (mode & BTS_MODE_RESUME)
                                ? (ch->status_bits & BTS_STATUS_CHARGING) != 0
                                : (mode & BTS_MODE_CHARGE) != 0;
        hot = charge && ch->valid &&
              ch->cell_temp_c >= BTS_CHARGE_START_MAX_C + 1.0f;
        xSemaphoreGive(s_snap_mutex);
    }
    return hot;
}

/*
 * Every host-side mode write comes through here - the engine, BLE, HTTP and
 * the AT console - so this is where a stop is noted and a start cancels one.
 */
esp_err_t bts_link_write_reg(uint16_t reg_addr, float value)
{
    const int  slot    = mode_reg_slot(reg_addr);
    const bool is_stop = (slot >= 0) && (value == (float)BTS_MODE_STOP);
    /* Only these set the slot running. A pause or a fault clear leaves a stop
     * that is still being chased alone. */
    const bool is_run  = (slot >= 0) && value > 0.0f &&
                         ((uint32_t)value & (BTS_MODE_RUN | BTS_MODE_RESUME)) != 0;

    /* Home Assistant and the AT console can start a charge without the test
     * engine, which is what waits for a hot cell. Calibration drives a bench
     * short, not a cell. */
    if (is_run && !((uint32_t)value & BTS_MODE_CALIBRATE) &&
        puts_hot_cell_on_charge(slot, (uint32_t)value)) {
        ESP_LOGW(TAG, "ch%d: charge refused, the cell is too hot", slot);
        return ESP_ERR_NOT_ALLOWED;
    }

    /* Noted before the bus is taken: a stop that cannot get the bus is
     * exactly the one the poll task has to send later. */
    if (is_stop) {
        s_stop_wanted[slot] = true;
    }
    if (xSemaphoreTake(s_bus_mutex, pdMS_TO_TICKS(500)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    /* Again under the mutex, so the last write to reach the unit decides. */
    if (is_stop || is_run) {
        s_stop_wanted[slot] = is_stop;
    }
    esp_err_t err = bus_write_reg(reg_addr, value);
    if (is_stop) {
        s_stop_sent_us[slot] = esp_timer_get_time();
    }
    xSemaphoreGive(s_bus_mutex);
    return err;
}

/* ------------------------------------------------------------------ */
/* Control helpers                                                    */
/* ------------------------------------------------------------------ */

esp_err_t bts_link_set_mode(uint8_t channel, uint32_t mode)
{
    if (channel >= BTS_NUM_CHANNELS) {
        return ESP_ERR_INVALID_ARG;
    }
    return bts_link_write_reg(BTS_SET_ADDR(channel, BTS_SET_MODE), (float)mode);
}

esp_err_t bts_link_stop_channel(uint8_t channel)
{
    return bts_link_set_mode(channel, BTS_MODE_STOP);
}

/*
 * Pause and resume are edge commands: the bit is acted on at the write and
 * not retained, so there is nothing to clear afterwards and no read-modify
 * of the mode register is needed.
 */
esp_err_t bts_link_pause_channel(uint8_t channel)
{
    return bts_link_set_mode(channel, BTS_MODE_PAUSE);
}

esp_err_t bts_link_resume_channel(uint8_t channel)
{
    return bts_link_set_mode(channel, BTS_MODE_RESUME);
}

esp_err_t bts_link_clear_fault_channel(uint8_t channel)
{
    return bts_link_set_mode(channel, BTS_MODE_CLEAR_FAULT);
}

esp_err_t bts_link_stop_all(void)
{
    esp_err_t first_err = ESP_OK;
    for (uint8_t ch = 0; ch < BTS_NUM_CHANNELS; ch++) {
        esp_err_t err = bts_link_stop_channel(ch);
        if (err != ESP_OK && first_err == ESP_OK) {
            first_err = err;
        }
    }
    return first_err;
}

static float clampf(float v, float lo, float hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

esp_err_t bts_link_set_limits(uint8_t channel, const bts_channel_limits_t *lim,
                              bts_limits_dir_t dir)
{
    if (channel >= BTS_NUM_CHANNELS || lim == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    /*
     * Last line of defence before the power stage. cell_profiles.c has
     * already clamped, but this function is reachable from the web API with
     * caller-supplied numbers, so clamp again here.
     */
    /*
     * The current ceiling is per SLOT, so a group's leader - whose current
     * register is the group total, divided across the members by the C2000 -
     * may hold up to that many slots' worth. Voltage is not scaled: parallel
     * slots share one voltage.
     */
    const float vmax = BTS_UNIT_MAX_VOLTAGE_V;
    const float imax = BTS_UNIT_MAX_CURRENT_A * (float)bts_link_group_members(channel);

    /*
     * The unit's limits became direction-agnostic in the 2026-09-22 register
     * compression: one VoltageMin/VoltageMax and one CurrentMin/CurrentMax
     * pair per slot, because the mode register already selects charge or
     * discharge. bts_channel_limits_t keeps the four-way split because the
     * cell profiles think in directions.
     *
     * VOLTAGES are combined as a window, which is right for them: V_MAX is the
     * charge target, V_MIN the discharge cutoff, and each direction reads only
     * its own one.
     *
     *   VoltageMin = min(charge_voltage_min, discharge_voltage_min)
     *   VoltageMax = max(charge_voltage_max, discharge_voltage_max)
     *
     * CURRENTS are NOT combined. They used to be, as max() / min() of the two
     * directions, and that was wrong: I_MAX is the SETPOINT the converter
     * regulates to, not a ceiling. A charge set to 1 A ran at the discharge
     * current whenever that was higher, and a charge's termination taper was
     * written as the discharge's 0, so the unit never ended a charge on it.
     * They are written for the direction about to start - see
     * bts_limits_dir_t - and not at all when nothing is starting.
     *
     * min_cell_temp no longer exists on the unit - only a maximum is
     * enforced - so it is accepted and dropped.
     */
    const float v_min = fminf(clampf(lim->charge_voltage_min, 0.0f, vmax),
                              clampf(lim->discharge_voltage_min, 0.0f, vmax));
    const float v_max = fmaxf(clampf(lim->charge_voltage_max, 0.0f, vmax),
                              clampf(lim->discharge_voltage_max, 0.0f, vmax));

    float i_min = 0.0f;
    float i_max = 0.0f;
    if (dir == BTS_LIMITS_CHARGE) {
        i_max = clampf(lim->charge_current_max, 0.0f, imax);
        i_min = clampf(lim->charge_current_min, 0.0f, i_max);
    } else if (dir == BTS_LIMITS_DISCHARGE) {
        i_max = clampf(lim->discharge_current_max, 0.0f, imax);
        i_min = 0.0f;
    }

    struct { uint16_t addr; float value; } writes[5];
    size_t n = 0;
    writes[n].addr = BTS_SET_ADDR(channel, BTS_SET_V_MIN);         writes[n++].value = v_min;
    writes[n].addr = BTS_SET_ADDR(channel, BTS_SET_V_MAX);         writes[n++].value = v_max;
    if (dir != BTS_LIMITS_NEUTRAL) {
        writes[n].addr = BTS_SET_ADDR(channel, BTS_SET_I_MIN);     writes[n++].value = i_min;
        writes[n].addr = BTS_SET_ADDR(channel, BTS_SET_I_MAX);     writes[n++].value = i_max;
    }
    writes[n].addr = BTS_SET_ADDR(channel, BTS_SET_MAX_CELL_TEMP); writes[n++].value = lim->max_cell_temp;

    if (xSemaphoreTake(s_bus_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t err = ESP_OK;
    for (size_t i = 0; i < n; i++) {
        /*
         * Deliberately one transaction per register rather than a burst.
         * Each RW write raises an IPC flag to CPU1, and these land in the
         * limit registers that modeCallback() will latch; keeping them
         * separate keeps the failure granularity per-register.
         */
        err = bus_write_reg(writes[i].addr, writes[i].value);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "ch%u limit write to 0x%03X failed: %s",
                     channel, writes[i].addr, esp_err_to_name(err));
            break;
        }
    }

    xSemaphoreGive(s_bus_mutex);
    return err;
}

/* ------------------------------------------------------------------ */
/* Calibration commands                                               */
/* ------------------------------------------------------------------ */

/*
 * How long the unit takes to publish a calibration command's result.
 *
 * eCalResult is not written by the I2C write: CPU1 acts on the opcode from
 * task B3 (about every 15 ms), and CPU2 copies CPU1's result into registers[]
 * from its 8 Hz timer - up to 125 ms later. Reading it straight after the
 * opcode returned the PREVIOUS command's result, so a refusal surfaced one
 * command late, against the wrong step. 250 ms is two CPU2 ticks.
 */
#define BTS_CAL_RESULT_SETTLE_MS    250

/*
 * One calibration command, as the three-step sequence the design requires:
 * argument, opcode, result.
 *
 * The argument and the opcode go out under one take of the bus mutex. The
 * opcode is consumed on write and self-clears, so an argument that lands after
 * it - which is what an interleaved caller would produce - would be applied to
 * nothing. The mutex is released while the result settles so the poll loop is
 * not stalled for it.
 */
static esp_err_t cal_command(uint8_t opcode, float argument, uint32_t *out_result)
{
    if (xSemaphoreTake(s_bus_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t err = bus_write_reg(BTS_REG_CAL_ARGUMENT, argument);
    if (err == ESP_OK) {
        err = bus_write_reg(BTS_REG_CAL_COMMAND, (float)opcode);
    }

    xSemaphoreGive(s_bus_mutex);

    float result = 0.0f;
    if (err == ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(BTS_CAL_RESULT_SETTLE_MS));
        if (xSemaphoreTake(s_bus_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
            err = ESP_ERR_TIMEOUT;
        } else {
            err = bus_read_block(BTS_REG_CAL_RESULT, &result, 1);
            xSemaphoreGive(s_bus_mutex);
        }
    }

    if (out_result != NULL) {
        *out_result = (err == ESP_OK) ? (uint32_t)result : 0u;
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "cal opcode %u failed: %s", opcode, esp_err_to_name(err));
        return err;
    }

    /* Refresh the window on the next poll rather than waiting for the unit
     * to start reporting BTS_STATUS_CALIBRATING on some channel. */
    s_cal_poll_due = true;

    if ((uint32_t)result != BTS_CAL_ERR_OK) {
        ESP_LOGW(TAG, "cal opcode %u refused: %s", opcode,
                 bts_link_cal_result_name((uint32_t)result));
    }
    return ESP_OK;
}

esp_err_t bts_link_cal_enter(uint8_t slot, uint32_t *out_result)
{
    if (slot >= BTS_NUM_CHANNELS) {
        return ESP_ERR_INVALID_ARG;
    }
    /*
     * The slot rides in the ARGUMENT of the ENTER command. eCalSlot is also
     * written, for older C2000 firmware that still reads it, but it is a
     * status mirror that CPU2 rewrites at 8 Hz - on its own it was overwritten
     * before CPU1 read it, and ENTER failed with "argument out of range".
     */
    esp_err_t err = bts_link_write_reg(BTS_REG_CAL_SLOT, (float)slot);
    if (err != ESP_OK) {
        return err;
    }
    return cal_command(BTS_CAL_CMD_ENTER, (float)slot, out_result);
}

esp_err_t bts_link_cal_exit(uint32_t *out_result)
{
    return cal_command(BTS_CAL_CMD_EXIT, 0.0f, out_result);
}

esp_err_t bts_link_cal_clear(uint32_t *out_result)
{
    return cal_command(BTS_CAL_CMD_CLEAR, 0.0f, out_result);
}

esp_err_t bts_link_cal_capture_voltage(float measured_v, uint32_t *out_result)
{
    return cal_command(BTS_CAL_CMD_CAPTURE_VOLTAGE, measured_v, out_result);
}

esp_err_t bts_link_cal_zero_current(uint32_t *out_result)
{
    return cal_command(BTS_CAL_CMD_ZERO_CURRENT, 0.0f, out_result);
}

esp_err_t bts_link_cal_set_fixed_current(float pu, uint32_t *out_result)
{
    /*
     * The unit clamps this too, but rejecting here keeps an out-of-range
     * request off the wire entirely - this one puts real current through a
     * cell holder.
     */
    if (!(pu >= 0.0f) || pu > 0.8f) {
        return ESP_ERR_INVALID_ARG;
    }
    return cal_command(BTS_CAL_CMD_SET_FIXED_CURRENT, pu, out_result);
}

esp_err_t bts_link_cal_capture_current(float measured_a, uint32_t *out_result)
{
    /* The firmware applies the discharge sign itself; a signed value here
     * would invert the slot's stored gain. */
    return cal_command(BTS_CAL_CMD_CAPTURE_CURRENT, fabsf(measured_a), out_result);
}

esp_err_t bts_link_cal_compute_save(uint32_t *out_result)
{
    return cal_command(BTS_CAL_CMD_COMPUTE_SAVE, 0.0f, out_result);
}

const char *bts_link_cal_result_name(uint32_t result)
{
    switch (result) {
    case BTS_CAL_ERR_OK:               return "ok";
    case BTS_CAL_ERR_BUSY:             return "another slot is calibrating";
    case BTS_CAL_ERR_TESTING:          return "slot is running a test";
    case BTS_CAL_ERR_SLOT_UNAVAILABLE: return "slot disabled or not a group leader";
    case BTS_CAL_ERR_PU_RANGE:         return "pu outside the required window";
    case BTS_CAL_ERR_INSUFFICIENT:     return "insufficient captures";
    case BTS_CAL_ERR_VALIDATE:         return "computed gain failed validation";
    case BTS_CAL_ERR_FRAM:             return "F-RAM write failed";
    case BTS_CAL_ERR_ARG:              return "argument out of range";
    case BTS_CAL_ERR_NOT_ACTIVE:       return "not in the calibration state";
    default:                           return "unknown";
    }
}

/* ------------------------------------------------------------------ */
/* Poll task                                                          */
/* ------------------------------------------------------------------ */

/*
 * Whether a slot's block could be real.
 *
 * The status word is a small whole number and never RUNNING and STOPPED at
 * once; the rest are inside what the sense chains can read. Written so that a
 * NaN fails. A block that fails is treated as a read that failed: the last good
 * values stay, and no engine decision is made on it.
 *
 * C2000 builds before 2026-12-26 could publish a block of uninitialised memory
 * for up to 125 ms - see mirrorCpu1Status() in com_cpu2.c.
 */
static bool runtime_plausible(const float *rt)
{
    const float st = rt[BTS_RT_STATUS        / BTS_REGISTER_SIZE];
    const float v  = rt[BTS_RT_SENSE_VOLTAGE / BTS_REGISTER_SIZE];
    const float i  = rt[BTS_RT_SENSE_CURRENT / BTS_REGISTER_SIZE];
    const float t  = rt[BTS_RT_CELL_TEMP     / BTS_REGISTER_SIZE];

    if (!(st >= 0.0f && st < 16777216.0f) || st != (float)(uint32_t)st) {
        return false;
    }
    const uint32_t both = BTS_STATUS_RUNNING | BTS_STATUS_STOPPED;
    if (((uint32_t)st & both) == both) {
        return false;
    }
    return v >= -6.5f && v <= 6.5f && i >= -15.0f && i <= 15.0f &&
           t >= -50.0f && t <= 150.0f;
}

/*
 * One channel, one transaction.
 *
 * The whole runtime block is 12 consecutive RO registers in map v2, which is
 * the entire point of the reorder: the target auto-increments on read, so
 * status, both measurement paths, the temperature and all six counters
 * arrive in a single burst.
 */
static void poll_one_channel(uint8_t ch, bts_channel_state_t *st, uint32_t trip_bits)
{
    float rt[BTS_RT_REG_COUNT];

    if (bus_read_block(BTS_RT_ADDR(ch, 0), rt, BTS_RT_REG_COUNT) != ESP_OK ||
        !runtime_plausible(rt)) {
        st->valid = false;
        st->consecutive_errors++;
        return;
    }
    st->consecutive_errors = 0;

    const uint32_t status = (uint32_t)rt[BTS_RT_STATUS / BTS_REGISTER_SIZE];

    st->status_bits       = status;
    st->cell_voltage_v    = rt[BTS_RT_CELL_VOLTAGE      / BTS_REGISTER_SIZE];
    st->cell_current_a    = rt[BTS_RT_CELL_CURRENT      / BTS_REGISTER_SIZE];
    st->sense_voltage_v   = rt[BTS_RT_SENSE_VOLTAGE     / BTS_REGISTER_SIZE];
    st->sense_current_a   = rt[BTS_RT_SENSE_CURRENT     / BTS_REGISTER_SIZE];
    st->cell_temp_c       = rt[BTS_RT_CELL_TEMP         / BTS_REGISTER_SIZE];
    st->charge_mah        = rt[BTS_RT_CHARGE_MAH        / BTS_REGISTER_SIZE];
    st->charge_mwh        = rt[BTS_RT_CHARGE_MWH        / BTS_REGISTER_SIZE];
    st->charge_seconds    = rt[BTS_RT_CHARGE_SECONDS    / BTS_REGISTER_SIZE];
    st->discharge_mah     = rt[BTS_RT_DISCHARGE_MAH     / BTS_REGISTER_SIZE];
    st->discharge_mwh     = rt[BTS_RT_DISCHARGE_MWH     / BTS_REGISTER_SIZE];
    st->discharge_seconds = rt[BTS_RT_DISCHARGE_SECONDS / BTS_REGISTER_SIZE];

    st->paused     = (status & BTS_STATUS_PAUSED) != 0;
    st->wd_tripped = (status & BTS_STATUS_WD_TRIPPED) != 0;
    st->restored   = (status & BTS_STATUS_RESTORED) != 0;
    st->ended      = (status & BTS_STATUS_ENDED_MASK) != 0;
    st->const_voltage = (status & BTS_STATUS_CONST_VOLTAGE) != 0;
    st->const_current = (status & BTS_STATUS_CONST_CURRENT) != 0;
    st->waiting       = (status & BTS_STATUS_WAITING) != 0;
    st->balancing     = (status & BTS_STATUS_BALANCING) != 0;
    st->ready         = (status & BTS_STATUS_READY) != 0;
    st->soft_start    = (status & BTS_STATUS_SOFT_START) != 0;
    /*
     * A trip bit is believed only alongside the slot's own over-current bit.
     *
     * The C2000 sets both together - epwmTripISR() raises status bit 3 and
     * the slot's eTripStatus pair in the same pass, and slotClearOverCurrent()
     * clears both together - but they arrive here in two different
     * transactions. Requiring both means a single bad read of the unit block
     * can no longer fault a healthy, running slot, which is exactly what one
     * misaligned read did on 2026-11-11.
     */
    const bool oc = (status & BTS_STATUS_OVERCURRENT) != 0;
    st->cmpss_trip = oc && (trip_bits & BTS_TRIP_CMPSS(ch)) != 0;
    st->gpio_trip  = oc && (trip_bits & BTS_TRIP_GPIO(ch)) != 0;
    st->valid      = true;
}

/*
 * Refreshes the calibration window, registers 1008-1064, as one burst.
 *
 * Called only when calibration is live or a command has just been issued:
 * this feature is idle almost all of the time and there is no reason to
 * lengthen the normal cycle for it.
 */
static void poll_cal_window(bts_cal_state_t *cal, const bts_channel_state_t *chans)
{
    float w[BTS_CAL_WINDOW_COUNT];

    if (bus_read_block(BTS_REG_CAL_SLOT, w, BTS_CAL_WINDOW_COUNT) != ESP_OK) {
        cal->active = false;
        return;
    }

    const uint32_t slot = (uint32_t)w[0];

    /*
     * Indices are offsets from BTS_REG_CAL_SLOT (1008), four bytes apart:
     *   0 eCalSlot      1 eCalCommand   2 eCalArgument  3 eCalStatus
     *   4 eCalResult    5 eWatchdogRemaining_s          6.. telemetry
     *
     * Index 5 is the watchdog countdown, NOT ads_v_pu. It used to be read as
     * ads_v_pu because this mirror was missing eWatchdogRemaining_s, which
     * shifted all nine telemetry floats one register low - a plausible but
     * wrong pu that would land a capture in the wrong window.
     */
    cal->slot        = (slot < BTS_NUM_CHANNELS) ? (uint8_t)slot : BTS_CAL_SLOT_NONE;
    /* w[1] is eCalCommand, which self-clears and carries nothing for a host. */
    cal->status_bits = (uint32_t)w[3];
    cal->result      = (uint32_t)w[4];
    cal->ads_v_pu    = w[6];
    cal->ads_i_pu    = w[7];
    cal->ads_v_v     = w[8];
    cal->ads_i_a     = w[9];
    cal->f28_v_pu    = w[10];
    cal->f28_i_pu    = w[11];
    cal->f28_v_v     = w[12];
    cal->f28_i_a     = w[13];
    cal->temp_c      = w[14];
    cal->active      = (cal->status_bits & BTS_CAL_ST_ACTIVE) != 0;

    /* Ticks come from the slot's own status word, which reflects what is
     * persisted rather than what this session captured. */
    if (cal->slot < BTS_NUM_CHANNELS) {
        const uint32_t st = chans[cal->slot].status_bits;
        cal->v_tick = (st & BTS_STATUS_CAL_V_VALID) != 0;
        cal->i_tick = (st & BTS_STATUS_CAL_I_VALID) != 0;
    } else {
        cal->v_tick = false;
        cal->i_tick = false;
    }
}

/*
 * Re-sends stops the unit has not acted on. Caller holds s_bus_mutex, and the
 * unit has answered this cycle - there is no point retrying into a dead bus.
 */
static void service_stops(const bts_snapshot_t *snap)
{
    const int64_t now = esp_timer_get_time();

    for (uint8_t ch = 0; ch < BTS_NUM_CHANNELS; ch++) {
        if (!s_stop_wanted[ch] || now - s_stop_sent_us[ch] < STOP_CONFIRM_US) {
            continue;
        }
        const bts_channel_state_t *st = &snap->channel[ch];
        /* A follower runs and stops with its leader; the unit ignores a stop
         * sent to one, so there is nothing to wait for. */
        if ((st->valid && !(st->status_bits & BTS_STATUS_RUNNING)) ||
            bts_slot_is_follower(&snap->unit, ch)) {
            s_stop_wanted[ch] = false;
            continue;
        }
        ESP_LOGW(TAG, "ch%u: stop not confirmed, sending it again", ch);
        (void)bus_write_reg(BTS_SET_ADDR(ch, BTS_SET_MODE), (float)BTS_MODE_STOP);
        s_stop_sent_us[ch] = esp_timer_get_time();
    }
}

const char *bts_reset_cause_name(bts_reset_cause_t cause)
{
    static const char *const names[BTS_RESET_CAUSE_COUNT] = {
        "POWER_ON", "EXTERNAL", "CPU1_HANG", "CPU1_CRASH", "HARDWARE",
        "SENSING", "CPU2_LOST",
    };
    return (cause < BTS_RESET_CAUSE_COUNT) ? names[cause] : "?";
}

/*
 * Caller holds the bus. False, keeping the last values, if there is no report
 * yet: the C2000's comms core answers before its control core has published
 * anything, and until then the registers read 0 - which would say POWER_ON
 * straight after a fault. The group size is published with them and is never 0.
 */
static bool poll_reset_report(bts_unit_status_t *unit)
{
    float r[2];
    if (unit->group_size == 0 ||
        bus_read_block(BTS_REG_RESET_CAUSE, r, 2) != ESP_OK ||
        !(r[0] >= 0.0f && r[0] < (float)BTS_RESET_CAUSE_COUNT) ||
        !(r[1] >= 0.0f && r[1] <= 255.0f)) {
        return false;
    }
    const bts_reset_cause_t cause = (bts_reset_cause_t)(uint32_t)r[0];
    const uint32_t          count = (uint32_t)r[1];
    if (cause >= BTS_RESET_CPU1_HANG && count != unit->reset_count) {
        ESP_LOGE(TAG, "the unit restarted itself: %s (%lu since power-on)",
                 bts_reset_cause_name(cause), (unsigned long)count);
    }
    unit->reset_cause = cause;
    unit->reset_count = count;
    return true;
}

static void bts_poll_task(void *arg)
{
    (void)arg;
    bts_snapshot_t local;
    memset(&local, 0, sizeof(local));
    /* Zero is slot 0, so the "none" sentinel has to be set explicitly. */
    local.cal.slot = BTS_CAL_SLOT_NONE;

    /*
     * This cycle is what feeds the unit's 30 s host watchdog, and it issues
     * nothing but reads - 9 transactions, one per slot plus the unit block.
     * So the BTS's reload hook must cover the I2C READ path, not only
     * applyHostRegisterWrite(): a unit that reloads on writes alone would
     * pause every running slot 30 s after the last mode command, however
     * healthily this task is polling.
     */
    for (;;) {
        /* Whether anything answered - one good read is a live unit. */
        bool answered = false;

        if (xSemaphoreTake(s_bus_mutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
            /*
             * Unit block first: eCalibrationMode .. eHostWatchdog_s are
             * eight consecutive registers, so one burst covers all of them
             * and the trip bitfield is then available for the per-channel
             * decode.
             */
            float unit[BTS_UNIT_WINDOW_COUNT];
            esp_err_t unit_err = bus_read_block(BTS_UNIT_WINDOW_FIRST, unit,
                                                BTS_UNIT_WINDOW_COUNT);
            if (unit_err != ESP_OK) {
                static uint32_t err_log;
                if ((err_log++ % 40u) == 0u) {
                    ESP_LOGW(TAG, "unit read err=%d (%s)",
                             unit_err, esp_err_to_name(unit_err));
                }
            }
            if (unit_err == ESP_OK) {
                answered = true;
                /*
                 * The unit state is a small enum and the input voltage a
                 * bounded figure. A misread unit block - see bus_write_reg()
                 * on the stray byte older C2000 builds left behind - decodes
                 * as nonsense in both, and acting on it faulted slot 1 on
                 * 2026-11-11 with "unit_state" while Vin sat at 14.0 V
                 * throughout. So a block whose state is not one of the five
                 * values, or whose Vin is not a plausible supply, is dropped
                 * and the last good one kept - one bad read never decides.
                 */
                const float state_f = unit[1];
                const float vin_f   = unit[2];
                const bool plausible =
                    state_f >= 0.0f && state_f <= (float)BTS_UNIT_INPUT_HIGH_DISCHARGE_DISABLED &&
                    state_f == (float)(uint32_t)state_f &&
                    vin_f >= 0.0f && vin_f < 60.0f;
                if (!plausible) {
                    static uint32_t bad_log;
                    if ((bad_log++ % 20u) == 0u) {
                        ESP_LOGW(TAG, "unit block implausible (state %.3g, Vin %.3g); kept last",
                                 (double)state_f, (double)vin_f);
                    }
                    goto unit_done;
                }
                local.unit.unit_state         = (bts_unit_state_t)(uint32_t)unit[1];
                local.unit.input_voltage_v    = unit[2];
                local.unit.trip_status        = (uint32_t)unit[3];
                /*
                 * Strap-latched grouping. CPU1 fixes these at power-on and
                 * never re-reads the straps, so they are constant for the
                 * boot - but they are read every cycle anyway because they
                 * arrive free inside a burst that is already being made.
                 */
                local.unit.slot_mode          = (uint8_t)(uint32_t)unit[4];
                local.unit.slot_enable        = (uint8_t)(uint32_t)unit[5];
                local.unit.group_size         = (uint8_t)(uint32_t)unit[6];
                local.unit.watchdog_timeout_s = unit[7];
            } else {
                /*
                 * There used to be a 112-address bus scan here, run every
                 * 40 failed cycles. It is gone, and must not come back:
                 * i2c_master_probe() leaves the driver holding a dangling
                 * op list and a dirty FSM (see bus_recover()), and this
                 * branch runs exactly when the C2000 is being reset, halted
                 * or cold-booting - when every probe fails. That is what
                 * crashed the proxy on 2026-10-08.
                 *
                 * The same diagnosis is still available on demand, safely,
                 * from GET /api/i2c_diag.
                 */
                static uint32_t lvl_div;
                if ((lvl_div++ % 40u) == 0u) {
                    /* Pad levels only - no transfer. An idle bus must read
                     * 1/1; anything else is a short, a missing pull-up, or
                     * a peer holding the line. */
                    gpio_num_t sda = (gpio_num_t)s_sda_gpio;
                    gpio_num_t scl = (gpio_num_t)s_scl_gpio;
                    ESP_LOGW(TAG, "link down; bus level: SDA(%d)=%d SCL(%d)=%d",
                             s_sda_gpio, gpio_get_level(sda),
                             s_scl_gpio, gpio_get_level(scl));
                }
            }
unit_done:

            for (uint8_t ch = 0; ch < BTS_NUM_CHANNELS; ch++) {
                poll_one_channel(ch, &local.channel[ch], local.unit.trip_status);
                if (local.channel[ch].valid) {
                    answered = true;
                }
            }
            if (answered) {
                service_stops(&local);

                /* A restart shows as the link dropping, or, when it is quicker
                 * than a poll, as the group size reading 0. */
                static bool     report_due = true;
                static uint32_t report_div;
                if (!local.unit.online || local.unit.group_size == 0 ||
                    (++report_div % 16u) == 0u) {
                    report_due = true;
                }
                if (report_due) {
                    report_due = !poll_reset_report(&local.unit);
                }
            }

            /*
             * The calibration burst is conditional: a slot reporting
             * BTS_STATUS_CALIBRATING, the window already active, or a
             * command just issued. Reading it unconditionally would add a
             * tenth transaction to every 250 ms cycle for a feature used at
             * the bench a few times in a unit's life.
             */
            bool cal_wanted = local.cal.active || s_cal_poll_due;
            for (uint8_t ch = 0; ch < BTS_NUM_CHANNELS && !cal_wanted; ch++) {
                cal_wanted = (local.channel[ch].status_bits &
                              BTS_STATUS_CALIBRATING) != 0;
            }
            if (cal_wanted) {
                s_cal_poll_due = false;
                poll_cal_window(&local.cal, local.channel);
            }

            xSemaphoreGive(s_bus_mutex);
        } else {
            /* No poll at all: every slot went unread this cycle. */
            for (uint8_t ch = 0; ch < BTS_NUM_CHANNELS; ch++) {
                local.channel[ch].consecutive_errors++;
            }
        }

        local.unit.online = answered;
        local.unit.last_poll_us = esp_timer_get_time();
        if (answered) {
            if (local.unit.consecutive_errors != 0) {
                ESP_LOGI(TAG, "BTS link up");
            }
            /* Periodic proof of life with real register content, so a
             * working link is visible rather than merely inferred from
             * the absence of errors. */
            static uint32_t ok_div;
            if ((ok_div++ % 20u) == 0u) {
                ESP_LOGI(TAG,
                    "BTS ok: state=%d Vin=%.2f ch0 V=%.3f I=%.3f T=%.1f",
                    (int)local.unit.unit_state, local.unit.input_voltage_v,
                    local.channel[0].sense_voltage_v,
                    local.channel[0].sense_current_a,
                    local.channel[0].cell_temp_c);
            }
            local.unit.consecutive_errors = 0;
        } else {
            local.unit.consecutive_errors++;
            if (local.unit.consecutive_errors == 1 ||
                local.unit.consecutive_errors % 40 == 0) {
                ESP_LOGW(TAG, "BTS poll failing (%u consecutive)",
                         (unsigned)local.unit.consecutive_errors);
            }
        }

        if (xSemaphoreTake(s_snap_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            memcpy(&s_snapshot, &local, sizeof(s_snapshot));
            xSemaphoreGive(s_snap_mutex);
        }

        vTaskDelay(pdMS_TO_TICKS(s_poll_interval_ms));
    }
}

void bts_link_get_snapshot(bts_snapshot_t *out)
{
    if (out == NULL) {
        return;
    }
    if (xSemaphoreTake(s_snap_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        memcpy(out, &s_snapshot, sizeof(*out));
        xSemaphoreGive(s_snap_mutex);
    } else {
        memset(out, 0, sizeof(*out));
    }
}

uint8_t bts_group_size(const bts_unit_status_t *unit)
{
    if (unit == NULL) {
        return 1;
    }
    const uint8_t gs = unit->group_size;
    return (gs == 2 || gs == 4 || gs == 8) ? gs : 1;
}

uint8_t bts_group_leader(const bts_unit_status_t *unit, uint8_t slot)
{
    const uint8_t gs = bts_group_size(unit);
    return (uint8_t)(slot & (uint8_t)~(uint8_t)(gs - 1u));
}

uint8_t bts_group_members(const bts_unit_status_t *unit, uint8_t slot)
{
    if (unit == NULL) {
        return 1;
    }
    const uint8_t gs     = bts_group_size(unit);
    const uint8_t leader = bts_group_leader(unit, slot);
    uint8_t n = 0;
    for (uint8_t m = leader; m < leader + gs && m < BTS_NUM_CHANNELS; m++) {
        if (m <= unit->slot_enable) {
            n++;
        }
    }
    return n ? n : 1;
}

bool bts_slot_is_follower(const bts_unit_status_t *unit, uint8_t slot)
{
    return bts_group_leader(unit, slot) != slot;
}

uint8_t bts_link_group_members(uint8_t slot)
{
    bts_unit_status_t u;
    memset(&u, 0, sizeof(u));
    if (s_snap_mutex != NULL &&
        xSemaphoreTake(s_snap_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        u = s_snapshot.unit;
        xSemaphoreGive(s_snap_mutex);
    }
    return bts_group_members(&u, slot);
}

void bts_snapshot_group_totals(bts_snapshot_t *snap)
{
    if (snap == NULL) {
        return;
    }
    const uint8_t gs = bts_group_size(&snap->unit);
    if (gs <= 1) {
        return;
    }
    for (uint8_t leader = 0; leader < BTS_NUM_CHANNELS; leader += gs) {
        bts_channel_state_t *L = &snap->channel[leader];
        if (!L->valid || leader > snap->unit.slot_enable) {
            continue;
        }
        for (uint8_t m = leader + 1; m < leader + gs && m < BTS_NUM_CHANNELS; m++) {
            const bts_channel_state_t *M = &snap->channel[m];
            if (m > snap->unit.slot_enable) {
                continue;
            }
            if (!M->valid) {
                L->valid = false;
                if (M->consecutive_errors > L->consecutive_errors) {
                    L->consecutive_errors = M->consecutive_errors;
                }
                break;
            }
            L->cell_current_a  += M->cell_current_a;
            L->sense_current_a += M->sense_current_a;
            L->charge_mah      += M->charge_mah;
            L->charge_mwh      += M->charge_mwh;
            L->discharge_mah   += M->discharge_mah;
            L->discharge_mwh   += M->discharge_mwh;
            L->status_bits     |= M->status_bits & (BTS_STATUS_OVERCURRENT |
                                                    BTS_STATUS_GROUP_DISCONNECT);
            L->cmpss_trip      |= M->cmpss_trip;
            L->gpio_trip       |= M->gpio_trip;
        }
    }
}

bool bts_link_stats_are_live(void)
{
    return s_stats_live;
}

/* ------------------------------------------------------------------ */
/* Init                                                               */
/* ------------------------------------------------------------------ */

/*
 * Probes whether the BTS is populating its own accumulators.
 *
 * One runtime-block read per channel covers both directions' totals. A
 * firmware that integrates leaves a non-zero total behind on any slot that
 * has run since power-up, so this is a positive test only: a unit that is
 * genuinely idle from cold reads all-zero and is indistinguishable from the
 * older firmware that never wrote these registers at all. The result only
 * gates whether the BTS figures are reported beside the local ones, so
 * failing closed costs nothing.
 */
static void probe_stats_liveness(void)
{
    s_stats_live = false;
    for (uint8_t ch = 0; ch < BTS_NUM_CHANNELS; ch++) {
        float rt[BTS_RT_REG_COUNT];

        if (bts_link_read_block(BTS_RT_ADDR(ch, 0), rt, BTS_RT_REG_COUNT) != ESP_OK) {
            continue;
        }
        for (int i = BTS_RT_CHARGE_MAH / BTS_REGISTER_SIZE;
             i < BTS_RT_REG_COUNT; i++) {
            if (rt[i] != 0.0f) {
                s_stats_live = true;
                return;
            }
        }
    }
    ESP_LOGI(TAG,
             "BTS accumulators all zero - either no slot has run since power-up "
             "or this is a build that never populated them; using on-ESP32 "
             "coulomb counting either way");
}

esp_err_t bts_link_init(const bts_link_config_t *config)
{
    if (config == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    s_bus_mutex  = xSemaphoreCreateMutex();
    s_snap_mutex = xSemaphoreCreateMutex();
    if (s_bus_mutex == NULL || s_snap_mutex == NULL) {
        return ESP_ERR_NO_MEM;
    }

    s_poll_interval_ms = config->poll_interval_ms ? config->poll_interval_ms : 250;
    s_sda_gpio = config->sda_gpio;
    s_scl_gpio = config->scl_gpio;

    /*
     * Bring the bus up by trying the plausible combinations rather than
     * assuming one.
     *
     * Two things are uncertain on a new harness: which way round SDA and SCL
     * are wired, and whether the pull-ups are stiff enough for the bit rate.
     * The board pulls up with 10k, which is weak for 100 kHz over a ribbon -
     * the rise time may not make it inside a bit period even though the idle
     * level reads high. Rather than guess, probe at a low rate first and in
     * both pin orders, and keep whichever combination actually answers.
     */
    struct {
        int sda;
        int scl;
        uint32_t hz;
    } attempts[] = {
        { config->sda_gpio, config->scl_gpio, BTS_I2C_SCL_HZ },
        { config->sda_gpio, config->scl_gpio, 10000 },
        { config->scl_gpio, config->sda_gpio, BTS_I2C_SCL_HZ },
        { config->scl_gpio, config->sda_gpio, 10000 },
        { config->sda_gpio, config->scl_gpio,
          config->scl_speed_hz ? config->scl_speed_hz : 100000 },
    };

    bool linked = false;
    for (size_t i = 0; i < sizeof(attempts) / sizeof(attempts[0]); i++) {
        i2c_master_bus_config_t try_cfg = {
            .i2c_port = -1,
            .sda_io_num = attempts[i].sda,
            .scl_io_num = attempts[i].scl,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .flags.enable_internal_pullup = true,
        };
        if (i2c_new_master_bus(&try_cfg, &s_bus) != ESP_OK) {
            continue;
        }

        if (i2c_master_probe(s_bus, BTS_I2C_ADDRESS, 200) == ESP_OK) {
            ESP_LOGW(TAG, "link up: SDA=%d SCL=%d @ %u Hz",
                     attempts[i].sda, attempts[i].scl,
                     (unsigned)attempts[i].hz);
            s_sda_gpio = attempts[i].sda;
            s_scl_gpio = attempts[i].scl;
            linked = true;
            break;
        }

        ESP_LOGW(TAG, "no answer: SDA=%d SCL=%d @ %u Hz",
                 attempts[i].sda, attempts[i].scl, (unsigned)attempts[i].hz);
        i2c_del_master_bus(s_bus);
        s_bus = NULL;
    }

    if (!linked) {
        /* Fall back to the configured pins so the poll task can keep
         * retrying - the unit may simply be powered down. */
        i2c_master_bus_config_t bus_cfg = {
            .i2c_port = -1,
            .sda_io_num = config->sda_gpio,
            .scl_io_num = config->scl_gpio,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .flags.enable_internal_pullup = true,
        };
        ESP_RETURN_ON_ERROR(i2c_new_master_bus(&bus_cfg, &s_bus), TAG, "i2c bus");
    }

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = BTS_I2C_ADDRESS,
        /*
         * BTS_I2C_SCL_HZ, deliberately overriding config->scl_speed_hz
         * (main.c asks for 100 kHz, which reaches only the bring-up probe
         * list). The C2000 target ISR does a fair amount of work per byte,
         * the bus runs over a ribbon to the BTS board, and the board's 10k
         * pull-ups are weak, so rise time and noise margin - not bandwidth -
         * are the binding constraints. See BTS_I2C_SCL_HZ.
         */
        .scl_speed_hz = BTS_I2C_SCL_HZ,
    };
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(s_bus, &dev_cfg, &s_dev), TAG, "i2c dev");

    /* Scan the whole bus once at start-up so a wiring or address fault is
     * distinguishable from a target that is present but not answering. */
    {
        int found = 0;
        for (uint8_t a = 0x08; a < 0x78; a++) {
            if (i2c_master_probe(s_bus, a, 50) == ESP_OK) {
                ESP_LOGW(TAG, "i2c scan: device at 0x%02X", a);
                found++;
            }
        }
        ESP_LOGW(TAG, "i2c scan complete: %d device(s) on SDA=%d SCL=%d",
                 found, config->sda_gpio, config->scl_gpio);
    }

    esp_err_t probe = i2c_master_probe(s_bus, BTS_I2C_ADDRESS, 200);
    if (probe == ESP_OK) {
        ESP_LOGI(TAG, "BTS found at 0x%02X on SDA=%d SCL=%d",
                 BTS_I2C_ADDRESS, config->sda_gpio, config->scl_gpio);
    } else {
        /*
         * Not fatal. The proxy runs on a backup battery and is expected to
         * stay up across a BTS power cycle; the poll task will pick the unit
         * up when it returns.
         */
        ESP_LOGW(TAG, "BTS not responding at 0x%02X (%s); continuing offline",
                 BTS_I2C_ADDRESS, esp_err_to_name(probe));
    }

    if (probe == ESP_OK) {
        probe_stats_liveness();
    }

    /*
     * Everything above may have run i2c_master_probe(), which leaves the
     * driver holding a dangling op list (see bus_recover()). Reset before the
     * poll task's first transfer so it never inherits that state. No mutex
     * yet: the poll task has not been created.
     */
    bus_recover();

    BaseType_t ok = xTaskCreate(bts_poll_task, "bts_poll", BTS_POLL_TASK_STACK,
                                NULL, BTS_POLL_TASK_PRIO, NULL);
    return (ok == pdPASS) ? ESP_OK : ESP_ERR_NO_MEM;
}

/* ------------------------------------------------------------------ */
/* Bus diagnostics                                                    */
/* ------------------------------------------------------------------ */

int bts_link_bus_diagnose(bts_bus_diag_t *diag, uint8_t *found, int max_found)
{
    if (diag == NULL) {
        return 0;
    }
    memset(diag, 0, sizeof(*diag));

    /*
     * Read the two lines as plain inputs. Both should idle high through the
     * pull-ups; either one low is a wiring fault and no transfer can work.
     *
     * The I2C peripheral keeps driving the pads while this runs, so the
     * matrix is pointed at a GPIO input only long enough to sample. That is
     * safe here because the caller holds the bus mutex, so the poll task is
     * not mid-transaction.
     */
    if (xSemaphoreTake(s_bus_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return 0;
    }

    gpio_config_t in_cfg = {
        .pin_bit_mask = BIT64(s_sda_gpio) | BIT64(s_scl_gpio),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    if (gpio_config(&in_cfg) == ESP_OK) {
        /* Let the pull-ups settle before sampling. */
        vTaskDelay(pdMS_TO_TICKS(5));
        diag->sda_high = gpio_get_level(s_sda_gpio) != 0;
        diag->scl_high = gpio_get_level(s_scl_gpio) != 0;
    }

    /*
     * Only scan when both lines idle high - probing a stuck bus just
     * produces 128 timeouts and takes half a minute doing it.
     */
    if (!diag->sda_high || !diag->scl_high) {
        xSemaphoreGive(s_bus_mutex);
        ESP_LOGE(TAG, "I2C lines stuck: SDA=%s SCL=%s",
                 diag->sda_high ? "high" : "LOW",
                 diag->scl_high ? "high" : "LOW");
        return 0;
    }

    /*
     * The scan stays under the bus mutex for its whole length.
     *
     * It used to release the mutex after the pin sample above and then run
     * all 112 probes unlocked, concurrently with the poll task's transfers.
     * Two masters driving one controller is undefined on its own; with
     * i2c_master_probe() leaving a dangling op list behind (bus_recover()),
     * it is a crash. This pauses polling for the length of the scan - a few
     * seconds, on an endpoint an engineer calls by hand.
     */
    int n = 0;
    for (uint8_t addr = 0x08; addr < 0x78; addr++) {
        if (i2c_master_probe(s_bus, addr, 50) == ESP_OK) {
            ESP_LOGI(TAG, "I2C target found at 0x%02X", addr);
            if (found != NULL && n < max_found) {
                found[n] = addr;
            }
            n++;
        }
    }

    /* Leave the controller clean for the poll task. */
    bus_recover();
    xSemaphoreGive(s_bus_mutex);

    diag->target_count = n;
    if (n == 0) {
        ESP_LOGW(TAG, "I2C lines idle high but no target answered "
                      "(check address, power, or SDA/SCL swapped)");
    }
    return n;
}
