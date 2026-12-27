/*
 * test_engine.h
 *
 * Per-slot battery test state machine.
 *
 * SEQUENCE
 * --------
 * A slot is armed with a cell configuration and then started. Every test
 * charges first, however full the cell looks, so the discharge always starts
 * from a full cell:
 *
 *   IDLE
 *     -> CHECK_REST      a cell is there, the right way round; note its voltage
 *     -> CHARGE          CC then CV, until the current tapers
 *     -> REST            rest_minutes, then the cell must read at least
 *                        charge_v_max * (1 - rest_tolerance_pct/100):
 *        below it, once    -> CHARGE again
 *        below it, twice   -> FAULT, NOT_FULL
 *                        (so does a charge past 1.3 x the rated capacity)
 *     -> DISCHARGE       CC at the discharge C rate until the cell reaches
 *                        discharge_v_min, integrating mAh/mWh locally
 *     -> DISCHARGE_REST  settle, then record the true end voltage
 *     -> RECHARGE        only if auto_recharge_to_shipping is set: put back
 *                        shipping_pct of the mAh just removed, by coulomb
 *                        count, then stop
 *     -> COMPLETE
 *
 * Any state can transition to FAULT or ABORTED.
 *
 * NO CHARGE STARTS ON A HOT CELL. From 35 degC up the slot stays in the state it
 * is resting in until the cell has cooled: before the first charge, a repeated
 * one, and the recharge. A charge under way stops at 45 degC, a discharge at the
 * chemistry's own limit, 60 degC for NMC. The two stops hold for EVERY run on the
 * unit, also one that Home Assistant or the AT console started - see
 * watch_unowned() - because the C2000 leaves cell temperature to this board.
 *
 * WHY THE ENGINE TERMINATES THE DISCHARGE
 * ---------------------------------------
 * It is one of two that do. The BTS ends a run at the same cutoff and sets
 * BTS_STATUS_FINISHED, and the engine watches the cell voltage itself as well,
 * so a phase ends on whichever sees it first. A slot that reads stopped WITHOUT
 * that bit has not finished: that is SLOT_FAULT_BTS_STOPPED.
 *
 * SLOTS THE BTS IS HOLDING
 * ------------------------
 * A slot can arrive PAUSED without the engine having started it: the host
 * watchdog fired while the link was down, or the unit reset and restored the
 * run from F-RAM. Those land in SLOT_STATE_BTS_PAUSED, which is neither a
 * fault nor an idle slot the engine may reuse. Nothing auto-resumes - the
 * cell may have been swapped while the unit was off - and a start or a
 * reconfigure is refused until an operator resumes or aborts it.
 *
 * A RESTART OF THIS BOARD
 * -----------------------
 * Does not end a test. Every run is checkpointed to flash, and at boot a slot
 * the unit is still driving is taken up in the phase it was in, with what the
 * unit counted meanwhile. See "Run persistence" in test_engine.c.
 *
 * SAFETY
 * ------
 * Every state that has the power stage enabled is subject to per-tick
 * limit checks: over-temperature, over-current, trip bits, unit state, and
 * a wall-clock timeout. Any of them stops the channel and moves to FAULT.
 * The engine also stops every channel on a BTS comms blackout, so a dropped
 * I2C link cannot leave a cell on load indefinitely.
 */

#ifndef TEST_ENGINE_H
#define TEST_ENGINE_H

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"
#include "bts_link.h"
#include "cell_profiles.h"
#include "coulomb_counter.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SLOT_COUNT          BTS_NUM_CHANNELS
#define SERIAL_MAX          32

/* test_engine_run_direct() and test_engine_resume(): the cell is at or above
 * BTS_CHARGE_START_MAX_C and would be charged. */
#define ENGINE_ERR_TOO_HOT  0x7E01

typedef enum {
    SLOT_STATE_IDLE = 0,
    SLOT_STATE_CHECK_REST,
    SLOT_STATE_CHARGE,
    SLOT_STATE_REST,
    SLOT_STATE_DISCHARGE,
    SLOT_STATE_DISCHARGE_REST,
    SLOT_STATE_RECHARGE,
    SLOT_STATE_COMPLETE,
    SLOT_STATE_FAULT,
    SLOT_STATE_ABORTED,
    /*
     * The BTS holds a run for this slot that it paused rather than finished:
     * either the host watchdog fired, or the unit reset and restored the
     * slot from F-RAM. The engine has no test of its own here - it did not
     * start this run, or it lost its own state with the reboot - so the
     * slot is parked, visible, and resumable only by an operator.
     */
    SLOT_STATE_BTS_PAUSED,
    /*
     * A bare charge or discharge started with test_engine_run_direct(), not
     * a test. The engine supervises it exactly as it does a test phase -
     * temperature, over-current, trips, unit state and the time limit - and
     * ends it when the BTS terminates or the voltage limit is reached, but it
     * records no result. Appended rather than inserted so every existing
     * state keeps its number on the wire.
     */
    SLOT_STATE_DIRECT,
    SLOT_STATE_COUNT,
} slot_state_t;

typedef enum {
    SLOT_FAULT_NONE = 0,
    SLOT_FAULT_OVER_TEMP,
    SLOT_FAULT_UNDER_TEMP,
    SLOT_FAULT_OVER_CURRENT,
    SLOT_FAULT_CMPSS_TRIP,
    SLOT_FAULT_GPIO_TRIP,
    SLOT_FAULT_TIMEOUT,
    SLOT_FAULT_BTS_OFFLINE,
    SLOT_FAULT_UNIT_STATE,
    SLOT_FAULT_NO_CELL,
    SLOT_FAULT_CELL_REVERSED,
    SLOT_FAULT_COMMS,
    /*
     * A charge carried the cell past its charge_v_max by OVER_VOLTAGE_MARGIN_V.
     * The C2000's CV loop should hold it there; this is the engine's backstop
     * for when it does not. Appended, so every earlier fault keeps its number.
     */
    SLOT_FAULT_OVER_VOLTAGE,
    /*
     * The unit stopped a running slot with its group-disconnect bit set: its
     * two voltage readings disagreed (a cell pulled or a contact opened), or
     * a group member strayed. Appended, so every earlier fault keeps its
     * number on the wire.
     */
    SLOT_FAULT_DISCONNECT,
    /*
     * The unit shows the slot stopped without having ended the run: it refused
     * the start, something else stopped it, or the slot was found stopped after
     * this board restarted. Appended.
     */
    SLOT_FAULT_BTS_STOPPED,
    /*
     * The cell will not fill. Either it was charged twice and still rested
     * below the full threshold - it is discharging itself, or its resistance is
     * so high that the charge ended early - or it took 1.3 times its rated
     * capacity without the charge ending. No capacity is measured. Appended.
     */
    SLOT_FAULT_NOT_FULL,
    SLOT_FAULT_COUNT,
} slot_fault_t;

/*
 * Default shipping state of charge, percent of the capacity the test just
 * measured. 30%: the safe state for shipping lithium-ion cells (IATA caps
 * air-freight cells at 30% SoC) and a good long-term storage level. It was
 * 60% until 2026-11-19, which was a mistake in the original research.
 * Every interface - panel, BLE, HTTP - falls back to this one figure.
 */
#define SHIPPING_PCT_DEFAULT    30.0f

/* Caller-supplied configuration for one slot. */
typedef struct {
    cell_chemistry_t chemistry;
    char             model_name[CELL_NAME_MAX];
    char             serial[SERIAL_MAX];       /* barcode, optional */
    float            capacity_mah;             /* 0 => model default */
    float            charge_c;                 /* 0 => chemistry default */
    float            discharge_c;              /* 0 => chemistry default */
    bool             auto_recharge_to_shipping;
    float            shipping_pct;             /* default SHIPPING_PCT_DEFAULT, 30 */
    uint32_t         max_duration_minutes;     /* 0 => built-in default */

    /*
     * Direct overrides, set from the front panel. Each is 0 to inherit the
     * chemistry/model value, and a non-zero one replaces it after resolution.
     * They are clamped to the unit envelope and, for the two currents, to the
     * model's own continuous rating - so an operator who dials in more than
     * the cell is rated for gets the rating, and sees it read back.
     *
     * A current override wins over the matching C rate.
     *
     * They are bounded by the cell, not only by the unit: the charge voltage
     * cannot be raised above the chemistry/model ceiling, the temperature
     * limit cannot be raised above the chemistry's, and the cutoff cannot
     * go below the chemistry's floor. Overrides exist to be more
     * conservative than the defaults, never less.
     *
     * test_engine_configure() drops every override whenever the chemistry or
     * model changes - whichever interface asked - because a voltage that was
     * right for one chemistry is wrong for another.
     */
    float            charge_v_max;
    float            discharge_v_min;
    float            charge_current_a;
    float            discharge_current_a;
    float            charge_term_current_a;
    float            temp_max_c;
} slot_config_t;

/* Recorded result of a completed test. */
typedef struct {
    bool     valid;
    char     serial[SERIAL_MAX];
    char     model_name[CELL_NAME_MAX];
    cell_chemistry_t chemistry;

    float    start_voltage_v;      /* OCV before the discharge began    */
    float    end_voltage_v;        /* at the cutoff, under load         */
    float    rested_voltage_v;     /* after DISCHARGE_REST settled      */
    float    discharge_mah;
    float    discharge_mwh;
    float    max_temp_c;
    float    max_current_a;
    float    min_voltage_v;
    float    max_voltage_v;
    uint32_t discharge_seconds;

    /* Populated only when the recharge-to-shipping step ran. */
    bool     recharged;
    float    recharge_mah;
    float    shipping_voltage_v;

    /*
     * The BTS's own accumulators at the end of the discharge, for comparison
     * against the locally integrated figures above - see coulomb_counter.h.
     * The discharge pair is the one to compare; the charge pair is carried
     * so a recharge-to-shipping step can be checked the same way.
     */
    float    bts_discharge_mah;
    float    bts_discharge_mwh;
    float    bts_charge_mah;
    float    bts_charge_mwh;

    int64_t  completed_unix;
} slot_result_t;

/* Live view of a slot, for the API and GATT layers. */
typedef struct {
    slot_state_t     state;
    slot_fault_t     fault;
    bool             configured;
    slot_config_t    config;
    cell_resolved_profile_t profile;

    /*
     * voltage_v / current_a are the 16-bit ADS131M08 pair
     * (eChX_SenseVoltage / eChX_SenseCurrent): what the CC loop regulates
     * against and the BTS's own counters integrate. BLE, HTTP, the panel and
     * the engine's own checks and coulomb counting all use these, so every
     * host reports the same figure. sense_voltage_v / sense_current_a carry
     * the same values and are kept for the callers that name them.
     *
     * They used to be the 12-bit internal-ADC pair (eChX_CellVoltage /
     * eChX_CellCurrent), which runs a few percent off the ADS131M08 before
     * calibration - ~10% low in current on slot 1 - so Home Assistant and the
     * panel disagreed.
     */
    float            voltage_v;
    float            current_a;
    float            sense_voltage_v;
    float            sense_current_a;
    float            temp_c;
    uint32_t         status_bits;

    /*
     * The BTS's own view of the slot, decoded from status_bits. A restored
     * pause is the one that matters to an operator: the unit reset while the
     * slot was running, and the cell in the holder may not be the cell the
     * counters belong to.
     */
    bool             bts_paused;
    bool             bts_wd_tripped;
    bool             bts_restored;
    bool             bts_ended;
    /*
     * SLOT_STATE_DIRECT only: the direction the engine COMMANDED, which is
     * known the instant the run starts. The status word's CHARGING and
     * DISCHARGING bits come from the BTS on the next 250 ms poll, and until
     * then they still describe the slot's previous state - a slot that has
     * just been stopped has neither set. A reader that took the direction
     * from the bits would show a charge as a discharge for up to a poll. Use
     * this for a DIRECT run; the bits are for everything the engine did not
     * start.
     */
    bool             direct_charge;
    /* Resting because the cell is too hot to charge yet. */
    bool             cooling;
    /*
     * Which half of the BTS's CCCV law is regulating. A charge crosses from
     * CC to CV at the voltage limit and then tapers, so CV is the signal
     * that the taper has started.
     */
    bool             bts_const_voltage;
    bool             bts_const_current;
    /* Pre-charge balance, straight through from the BTS. */
    bool             bts_waiting;
    bool             bts_balancing;
    bool             bts_ready;
    bool             bts_soft_start;
    /* The BTS's per-direction counters, which survive a pause. */
    float            bts_charge_mah;
    float            bts_charge_mwh;
    float            bts_charge_seconds;
    float            bts_discharge_mah;
    float            bts_discharge_mwh;
    float            bts_discharge_seconds;

    double           live_mah;
    double           live_mwh;
    uint32_t         elapsed_s;
    uint32_t         state_elapsed_s;
    /* Fraction of the expected capacity moved so far, 0..1+. */
    float            progress;

    slot_result_t    last_result;
} slot_status_t;

esp_err_t test_engine_init(void);

/* Arming and control. All are safe from any task. */
esp_err_t test_engine_configure(uint8_t slot, const slot_config_t *config);
esp_err_t test_engine_start(uint8_t slot);
esp_err_t test_engine_abort(uint8_t slot);
esp_err_t test_engine_abort_all(void);
esp_err_t test_engine_clear_fault(uint8_t slot);

/*
 * Pause and resume a slot's run on the BTS.
 *
 * These are for a run the BTS is holding - one it paused on a watchdog
 * timeout or restored from F-RAM at boot. Resuming is deliberately an
 * operator action and never automatic: a slot that comes back PAUSED |
 * RESTORED means the unit reset mid-run, and the cell may have been changed
 * while it was off.
 */
esp_err_t test_engine_pause(uint8_t slot);
esp_err_t test_engine_resume(uint8_t slot);

/*
 * Runs a bare charge or discharge on a slot, outside the test sequence.
 *
 * Pushes the slot's resolved limits and writes the BTS mode register, then
 * holds the slot in SLOT_STATE_DIRECT so the engine supervises it like any
 * test phase: over- and under-temperature, over-current, trips, the unit's
 * input window and the time limit all fault it. That supervision is not
 * optional - the C2000 treats cell temperature as advisory and enforces no
 * temperature limit of its own. The run ends when the BTS terminates it, or
 * at the voltage limit; test_engine_abort() stops it early.
 *
 * Refused (ESP_ERR_INVALID_STATE) on an unconfigured slot, while a test or a
 * held pause owns it, and on a faulted slot; and (ESP_ERR_NOT_ALLOWED) while
 * the unit latches a trip or a group disconnect on it, holds it paused, or
 * it is disabled, a group follower or calibrating. A RUN written to a paused
 * slot is a resume on the BTS, and resuming is an operator decision with its
 * own command.
 */
esp_err_t test_engine_run_direct(uint8_t slot, bool charge);

/*
 * Resolves a configuration into the profile the engine would use: chemistry
 * and model defaults, then the overrides above, clamped. What
 * test_engine_configure() stores, without storing it - so a UI can show the
 * effective value before committing.
 *
 * `slot` sets the current ceiling: 10 A per slot, times the enabled members
 * of its group, because a group leader's currents are the group's total.
 */
esp_err_t test_engine_resolve(uint8_t slot, const slot_config_t *config,
                              cell_resolved_profile_t *out);

/*
 * Assigns a barcode/serial to a slot. Allowed at any point up to the moment
 * the result is persisted, so an operator can scan the cell after starting
 * the test.
 */
esp_err_t test_engine_set_serial(uint8_t slot, const char *serial);

void test_engine_get_status(uint8_t slot, slot_status_t *out);
esp_err_t test_engine_get_result(uint8_t slot, slot_result_t *out);

const char *slot_state_name(slot_state_t state);
const char *slot_fault_name(slot_fault_t fault);

/*
 * Registered by the BLE layer so a state change pushes a notification
 * without the GATT server having to poll.
 */
typedef void (*slot_change_cb_t)(uint8_t slot, const slot_status_t *status);
void test_engine_set_change_callback(slot_change_cb_t cb);

#ifdef __cplusplus
}
#endif

#endif /* TEST_ENGINE_H */
