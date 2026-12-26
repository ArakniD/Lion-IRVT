/*
 * bts_regs.h
 *
 * Mirror of the BTS register map exposed by the TI F2837xD over I2C.
 *
 * This is a transcription of tida-010086/bts_F2837xD_8ch/registers.h. When
 * that file changes, this one must be updated to match - there is no build
 * coupling between the C2000 project and this one.
 *
 * MAP VERSION 2
 * -------------
 * Every address moved in v2. The map is three regions rather than nine
 * scattered blocks, so a slot's live data is one contiguous burst and a poll
 * cycle costs ~10 transactions instead of ~33. Both sides must be flashed
 * together; there is no compatibility window.
 *
 * WIRE FORMAT
 * -----------
 * The unit is an I2C target at 0x50 on I2CA. A register access is:
 *
 *   read:   S ADDR+W  regHi regLo  Sr ADDR+R  pad b0 b1 b2 b3  P
 *   write:  S ADDR+W  regHi regLo  b0 b1 b2 b3  P
 *
 * Note the lead-in `pad` byte on every read: the C2000 starts clocking out
 * whatever its transmit register holds the instant it acknowledges the
 * repeated start, which is before its ISR can run. Read 1 + count*4 bytes and
 * discard the first - see bus_read_block() in bts_link.c.
 *
 * Every register is a 4-byte IEEE-754 float. The register address on the
 * wire is a BYTE address (index * 4).
 *
 * Both directions auto-increment by 4 after a complete register, so a burst
 * read of a whole block is a single transaction (see i2cSlaveISR() in
 * com_cpu2.c). A burst WRITE must NOT resend the address for subsequent
 * registers - the target keeps its own pointer across them.
 *
 * Any register read also reloads the unit's host watchdog, so the poll task
 * keeps the link supervision alive without a dedicated keep-alive write.
 *
 * BYTE ORDER
 * ----------
 * The C2000 is a 16-bit-word machine. floatGetWireByte() in com_cpu2.c emits
 *   index 0 -> word1 high, 1 -> word1 low, 2 -> word0 high, 3 -> word0 low
 * where word0 is the low half of the float. That is big-endian byte order
 * for the float as a whole, NOT the little-endian assumed by the older
 * ESPHome bts_i2c component in esp32-controller/. Use bts_wire_to_f32() and
 * bts_f32_to_wire() below rather than memcpy.
 *
 * REGIONS
 * -------
 *   runtime   RO   base 0     stride 48 B (12 regs)    0 - 383
 *   settings  RW   base 384   stride 72 B (18 regs)    384 - 959
 *   unit      mixed base 960                           960 - 1064
 *   tuning    RW   base 1068  13 regs, unit-wide       1068 - 1116
 *   reset     RO   base 1120  2 regs                   1120 - 1124
 *
 * This comment described the v1 map long after the values below moved to
 * v2.1 - settings went to an 18-register stride when the charge and
 * discharge limits merged, which pulled the unit base down from 1152 to 960.
 * The #defines were correct throughout; only this block was stale.
 *
 * There is a THIRD transcription of this map, in the Home Assistant
 * integration at lion-lvrt-integration/.../protocol/registers.py. It is
 * current as of v2.1, but it is a separate file with no build coupling to
 * either this one or registers.h, so a map change means editing all three.
 * That directory is a git submodule (ha-lion-irvt), so its edit is a commit
 * in that repo plus a pointer update here.
 *
 * The strides are deliberately larger than the fields in use, so adding a
 * field later does not move every slot again.
 */

#ifndef BTS_REGS_H
#define BTS_REGS_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BTS_I2C_ADDRESS         0x50
#define BTS_NUM_CHANNELS        8
#define BTS_REGISTER_SIZE       4
#define BTS_TOTAL_REGISTERS     282

/* Region bases and per-channel byte strides. */
#define BTS_RT_BASE             0
#define BTS_RT_STRIDE           48
#define BTS_RT_REG_COUNT        12

#define BTS_SET_BASE            384
#define BTS_SET_STRIDE          72
#define BTS_SET_REG_COUNT       18

#define BTS_UNIT_BASE           960

/* Runtime block, byte offsets within a channel. All REG_ACCESS_RO. */
#define BTS_RT_STATUS                   0
#define BTS_RT_CELL_VOLTAGE             4    /* internal 12-bit ADC       */
#define BTS_RT_CELL_CURRENT             8    /* internal 12-bit ADC       */
#define BTS_RT_SENSE_VOLTAGE            12   /* ADS131M08 16-bit          */
#define BTS_RT_SENSE_CURRENT            16   /* ADS131M08 16-bit          */
#define BTS_RT_CELL_TEMP                20   /* ADS1119                   */
#define BTS_RT_CHARGE_MAH               24
#define BTS_RT_CHARGE_MWH               28
#define BTS_RT_CHARGE_SECONDS           32
#define BTS_RT_DISCHARGE_MAH            36
#define BTS_RT_DISCHARGE_MWH            40
#define BTS_RT_DISCHARGE_SECONDS        44

/*
 * Settings block, byte offsets within a channel.
 *
 * All 18 registers are used; there is no spare. The 12 calibration registers
 * keep their internal order, so BTS_CAL_* below remain offsets 0..44
 * relative to BTS_CAL_ADDR(ch, 0).
 *
 * Compressed 2026-09-22 from 24 registers (stride 96 -> 72). Charge and
 * discharge no longer have separate limits: the mode register already selects
 * direction, so one voltage pair and one current pair serves both. The
 * minimum cell temperature and the per-slot spare are gone.
 */
#define BTS_SET_MODE                    0
#define BTS_SET_V_MIN                   4
#define BTS_SET_V_MAX                   8
#define BTS_SET_I_MIN                   12
#define BTS_SET_I_MAX                   16
#define BTS_SET_MAX_CELL_TEMP           20
#define BTS_SET_CAL_FIRST               24

/* Unit block. */
#define BTS_REG_CHARGE_DISABLE_V        960
#define BTS_REG_CHARGE_RESTRICT_V       964
#define BTS_REG_DISCHARGE_RESTRICT_V    968
#define BTS_REG_DISCHARGE_DISABLE_V     972
#define BTS_REG_CALIBRATION_MODE        976
#define BTS_REG_UNIT_STATE              980
#define BTS_REG_INPUT_VOLTAGE           984
#define BTS_REG_TRIP_STATUS             988
/* Slot grouping, latched from the MODE/ENABLE straps by CPU1 at boot. */
#define BTS_REG_SLOT_MODE               992
#define BTS_REG_SLOT_ENABLE             996
#define BTS_REG_GROUP_SIZE              1000
/*
 * Host watchdog timeout in seconds, RW, default 30. Any host command -
 * including a register READ - reloads the unit's countdown; when it expires
 * every running slot is paused with BTS_STATUS_WD_TRIPPED. Writing 0
 * disables it, which is a bench-only setting and is logged loudly by the
 * unit. There is no register for the remaining seconds, only the timeout.
 */
#define BTS_REG_HOST_WATCHDOG_S         1004

/*
 * Calibration control block (unit-level).
 *
 * Unit-scoped rather than per-slot because only one slot calibrates at a
 * time - the per-slot form would not fit in CPU2TOCPU1RAM. eCalSlot names
 * the slot the telemetry block below refers to.
 */
#define BTS_REG_CAL_SLOT                1008
#define BTS_REG_CAL_COMMAND             1012
#define BTS_REG_CAL_ARGUMENT            1016
#define BTS_REG_CAL_STATUS              1020
#define BTS_REG_CAL_RESULT              1024

/*
 * Live host-watchdog countdown, seconds, RO. Reads 0 both when the watchdog
 * has FIRED and when it is DISABLED - distinguish the two by reading
 * BTS_REG_HOST_WATCHDOG_S, which is in the same burst.
 *
 * This register was missing from this mirror while it existed on the C2000
 * (registers.h, eWatchdogRemaining_s = 1028). Its absence shifted every
 * calibration telemetry address below by one register, so ads_v_pu actually
 * carried this countdown and every captured pu value was wrong. Fixed
 * 2026-09-20 - the telemetry block now starts at 1032, matching the C2000.
 */
#define BTS_REG_WATCHDOG_REMAINING_S    1028

/* Calibration live telemetry for the slot named by eCalSlot. */
#define BTS_REG_CAL_ADS_V_PU            1032
#define BTS_REG_CAL_ADS_I_PU            1036
#define BTS_REG_CAL_ADS_V_V             1040
#define BTS_REG_CAL_ADS_I_A             1044
#define BTS_REG_CAL_F28_V_PU            1048
#define BTS_REG_CAL_F28_I_PU            1052
#define BTS_REG_CAL_F28_V_V             1056
#define BTS_REG_CAL_F28_I_A             1060
#define BTS_REG_CAL_TEMP_C              1064

/* Registers 1008..1064 inclusive, readable as one burst. */
#define BTS_CAL_WINDOW_COUNT            15

/*
 * Slot tuning, 1068..1116. The DCL biquad coefficients for the CC and CV
 * control loops, held as writable registers so a unit can be tuned in the
 * field instead of rebuilt.
 *
 * NOT part of any poll window, deliberately. These are written once by the
 * system builder during slot tuning and read back only when someone asks;
 * an end user never touches them, and adding them to the 9-transaction poll
 * cycle would cost a round trip every 250 ms for data that changes once in
 * the life of a unit.
 *
 * ONE SET FOR THE WHOLE UNIT - every slot is the same converter, so there is
 * no per-slot stride here.
 *
 * Z0/Z1/P1 are the CV zero and pole frequencies the coefficients were
 * derived from. The firmware does not use them; they are carried so a later
 * re-derivation has the design intent rather than having to work backwards
 * from the biquad.
 */
#define BTS_REG_DCL_CC_B0               1068
#define BTS_REG_DCL_CC_B1               1072
#define BTS_REG_DCL_CC_B2               1076
#define BTS_REG_DCL_CC_A1               1080
#define BTS_REG_DCL_CC_A2               1084
#define BTS_REG_DCL_CV_Z0               1088
#define BTS_REG_DCL_CV_Z1               1092
#define BTS_REG_DCL_CV_P1               1096
#define BTS_REG_DCL_CV_B0               1100
#define BTS_REG_DCL_CV_B1               1104
#define BTS_REG_DCL_CV_B2               1108
#define BTS_REG_DCL_CV_A1               1112
#define BTS_REG_DCL_CV_A2               1116

#define BTS_TUNING_BASE                 BTS_REG_DCL_CC_B0
#define BTS_TUNING_COUNT                13

/*
 * Why the C2000 last started, and how many times its watchdog or a fault
 * handler has restarted it since power-on. Both read 0 on firmware from
 * before v0.5.0, which has no such registers.
 */
#define BTS_REG_RESET_CAUSE             1120
#define BTS_REG_RESET_COUNT             1124

typedef enum {
    BTS_RESET_POWER_ON   = 0,
    BTS_RESET_EXTERNAL   = 1,   /* reset pin, or the debugger */
    /* From here up it was a fault: every stage was switched off, both cores
     * restarted, and running slots came back PAUSED. */
    BTS_RESET_CPU1_HANG  = 2,
    BTS_RESET_CPU1_CRASH = 3,
    BTS_RESET_HARDWARE   = 4,   /* memory error or clock failure */
    BTS_RESET_SENSING    = 5,   /* current and voltage converter stopped */
    BTS_RESET_CPU2_LOST  = 6,
    BTS_RESET_CAUSE_COUNT,
} bts_reset_cause_t;

/*
 * Unit poll window: eCalibrationMode (976) .. eHostWatchdog_s (1004), the
 * eight consecutive registers the poll task needs every cycle.
 */
#define BTS_UNIT_WINDOW_FIRST           BTS_REG_CALIBRATION_MODE
#define BTS_UNIT_WINDOW_COUNT           8

/* Address helpers. Prefer these over open-coded arithmetic. */
#define BTS_RT_ADDR(ch, off)    (BTS_RT_BASE  + (ch) * BTS_RT_STRIDE  + (off))
#define BTS_SET_ADDR(ch, off)   (BTS_SET_BASE + (ch) * BTS_SET_STRIDE + (off))
#define BTS_CAL_ADDR(ch, off)   (BTS_SET_ADDR((ch), BTS_SET_CAL_FIRST) + (off))

/*
 * Per-channel calibration block, byte offsets within BTS_CAL_ADDR(ch, .).
 * The order matches BTS_channelCalibration's float members on the C2000, so
 * these double as the F-RAM image layout.
 */
#define BTS_CAL_F28V_GAIN               0
#define BTS_CAL_F28V_OFFSET             4
#define BTS_CAL_F28I_GAIN               8
#define BTS_CAL_F28I_OFFSET             12
#define BTS_CAL_IOUT_GAIN_PU            16
#define BTS_CAL_IOUT_OFFSET_PU          20
#define BTS_CAL_IOUT_GAIN_A             24
#define BTS_CAL_IOUT_OFFSET_A           28
#define BTS_CAL_VOUT_GAIN_PU            32
#define BTS_CAL_VOUT_OFFSET_PU          36
#define BTS_CAL_VOUT_GAIN_V             40
#define BTS_CAL_VOUT_OFFSET_V           44

/*
 * Calibration command opcodes, written to BTS_REG_CAL_COMMAND.
 *
 * The argument register must be written FIRST: the command is consumed on
 * write and self-clears, so an argument that arrives afterwards is too late.
 */
typedef enum {
    BTS_CAL_CMD_NONE             = 0,
    BTS_CAL_CMD_ENTER            = 1,
    BTS_CAL_CMD_EXIT             = 2,
    BTS_CAL_CMD_CAPTURE_VOLTAGE  = 3,  /* arg: measured volts              */
    BTS_CAL_CMD_ZERO_CURRENT     = 4,
    BTS_CAL_CMD_SET_FIXED_CURRENT= 5,  /* arg: pu setpoint, 0.0 .. 0.8     */
    BTS_CAL_CMD_CAPTURE_CURRENT  = 6,  /* arg: measured amps, magnitude    */
    BTS_CAL_CMD_COMPUTE_SAVE     = 7,
    BTS_CAL_CMD_CLEAR            = 8,
} bts_cal_cmd_t;

/* BTS_REG_CAL_STATUS bitfield. */
#define BTS_CAL_ST_ACTIVE           (1u << 0)
#define BTS_CAL_ST_V_LOW            (1u << 1)
#define BTS_CAL_ST_V_HIGH           (1u << 2)
#define BTS_CAL_ST_I_ZERO           (1u << 3)
#define BTS_CAL_ST_I_LOADED         (1u << 4)
#define BTS_CAL_ST_V_COMPUTED       (1u << 5)
#define BTS_CAL_ST_I_COMPUTED       (1u << 6)
#define BTS_CAL_ST_SAVED            (1u << 7)
#define BTS_CAL_ST_DRIVING          (1u << 8)
#define BTS_CAL_ST_FAILED           (1u << 9)

/* BTS_REG_CAL_RESULT codes, the outcome of the last command. */
typedef enum {
    BTS_CAL_ERR_OK               = 0,
    BTS_CAL_ERR_BUSY             = 1,  /* another slot is calibrating      */
    BTS_CAL_ERR_TESTING          = 2,
    BTS_CAL_ERR_SLOT_UNAVAILABLE = 3,  /* strap-disabled or a follower     */
    BTS_CAL_ERR_PU_RANGE         = 4,
    BTS_CAL_ERR_INSUFFICIENT     = 5,
    BTS_CAL_ERR_VALIDATE         = 6,
    BTS_CAL_ERR_FRAM             = 7,
    BTS_CAL_ERR_ARG              = 8,
    BTS_CAL_ERR_NOT_ACTIVE       = 9,
} bts_cal_result_t;

/* eCalSlot value meaning "no slot selected". */
#define BTS_CAL_SLOT_NONE           255u

/*
 * Mode register bitfield, consumed by modeCallback() on CPU1.
 *
 * Note the asymmetry: bit 1 clear means DISCHARGE, so "stop" and "start a
 * discharge" differ only in bit 0. modeCallback() also refuses the command
 * outright if the DC input voltage is outside the charge/discharge restrict
 * window, leaving the channel stopped - always read back the status.
 *
 * Bit 2 is a second entry point into calibration, equivalent to writing
 * eCalSlot then CAL_CMD_ENTER. Both route to the same handler on CPU1, so
 * the one-slot-at-a-time rule is enforced once.
 *
 * Bits 3 and 4 are EDGE commands: acted on at the write and not retained, so
 * there is no matching "un-pause" bit to clear afterwards. Resume on a slot
 * that is not paused is a no-op, and writing plain RUN to a paused slot also
 * resumes it, so a host that predates v2 still works.
 */
#define BTS_MODE_STOP               0x00u
#define BTS_MODE_RUN                0x01u
#define BTS_MODE_CHARGE             0x02u
#define BTS_MODE_CALIBRATE          0x04u
#define BTS_MODE_PAUSE              0x08u
#define BTS_MODE_RESUME             0x10u
/* Arms the pre-charge sequence. Only accepted from STOPPED or END. */
#define BTS_MODE_WAITING            0x20u
/*
 * Edge command: acknowledges a fault, clearing the latched over-current
 * (status bit 3, eTripStatus) and group-disconnect indicators on a slot that
 * is not driving. A firmware older than 2026-10-09 ignores it.
 */
#define BTS_MODE_CLEAR_FAULT        0x40u
#define BTS_MODE_RUN_DISCHARGE      (BTS_MODE_RUN)
#define BTS_MODE_RUN_CHARGE         (BTS_MODE_RUN | BTS_MODE_CHARGE)

/*
 * Status register bitfield, as packed by publishStatusToCpu2() on CPU1.
 *
 * The word arrives as a float32, whose 24-bit significand makes integers
 * exact only to bit 23 - the C2000 side must never publish past that.
 *
 * NOTE these are MASKS, while the identically-named BTS_STATUS_* in the
 * C2000 registers.h are bit POSITIONS (RUNNING is 0U there, 1u<<0 here).
 * The same split applies to BTS_CAL_ST_*, and to the BTS_CAL_ and BTS_RT_
 * offsets, which are register indices on the C2000 and byte offsets here.
 * Copying a line between the two files compiles and is silently wrong.
 */
#define BTS_STATUS_RUNNING          (1u << 0)
#define BTS_STATUS_STOPPED          (1u << 1)
#define BTS_STATUS_FINISHED         (1u << 2)
#define BTS_STATUS_OVERCURRENT      (1u << 3)
#define BTS_STATUS_CHARGING         (1u << 4)
#define BTS_STATUS_DISCHARGING      (1u << 5)
#define BTS_STATUS_CONST_VOLTAGE    (1u << 6)
#define BTS_STATUS_CONST_CURRENT    (1u << 7)
#define BTS_STATUS_SLAVE_MODE       (1u << 8)
#define BTS_STATUS_GROUP_DISCONNECT (1u << 9)
#define BTS_STATUS_REVERSE_POLARITY (1u << 10)
#define BTS_STATUS_SLOT_DISABLED    (1u << 11)
#define BTS_STATUS_CALIBRATING      (1u << 12)
/*
 * Bits 13/14 are driven from the PERSISTED calibration validity, not from
 * the in-session capture, so a slot calibrated in an earlier session still
 * shows its ticks on the display after a power cycle.
 */
#define BTS_STATUS_CAL_V_VALID      (1u << 13)
#define BTS_STATUS_CAL_I_VALID      (1u << 14)
/*
 * PAUSED is not a direction of its own: the slot keeps its CHARGING or
 * DISCHARGING bit set alongside it, so a host can see both that it is paused
 * and what it would resume into. WD_TRIPPED and RESTORED say WHY, which is
 * what decides whether resuming is safe - a watchdog pause means the link
 * died mid-run, a restore means the unit reset and the cell may have been
 * swapped while it was off. Both clear on resume.
 */
#define BTS_STATUS_PAUSED           (1u << 15)
#define BTS_STATUS_WD_TRIPPED       (1u << 17)
#define BTS_STATUS_RESTORED         (1u << 18)
/*
 * Pre-charge balance. A cell is seated onto a rail already driven to match
 * it, so the contact closes across near-zero volts.
 *
 *   WAITING    armed and watching for a cell; stays set through the sequence
 *   BALANCING  driving the output capacitors to the cell's voltage
 *   READY      rails matched - safe to seat. Clears if the rail drifts.
 *   SOFT_START diode-emulation start into the now-connected cell
 *
 * MASKS, like everything else in this file, against bit POSITIONS on the
 * C2000. See the warning above.
 */
#define BTS_STATUS_WAITING          (1u << 16)
#define BTS_STATUS_BALANCING        (1u << 19)
#define BTS_STATUS_READY            (1u << 20)
#define BTS_STATUS_SOFT_START       (1u << 21)
/* Running below its set current: the unit is holding its input bus inside the
 * window. Not a fault, and it clears by itself. */
#define BTS_STATUS_BUS_LIMITED      (1u << 22)

/*
 * A normally terminated test is FINISHED, bit 2. That bit was declared but
 * never driven before v2; the firmware now drives it and defines its own
 * BTS_STATUS_END as an alias for it rather than spending a second bit on the
 * same state. Bit 16 is unused and reads a constant 0 - do not test for it.
 *
 * The mask is kept as the single thing consumers test, so if END ever does
 * become a distinct bit this is the one line that changes.
 */
#define BTS_STATUS_END              BTS_STATUS_FINISHED
#define BTS_STATUS_ENDED_MASK       (BTS_STATUS_FINISHED)

/* Trip status bitfield: two bits per channel, CMPSS then GPIO. */
#define BTS_TRIP_CMPSS(ch)          (1u << ((ch) * 2u))
#define BTS_TRIP_GPIO(ch)           (1u << ((ch) * 2u + 1u))

/* eUnitState values, mirroring the UnitState enum in registers.h. */
typedef enum {
    BTS_UNIT_INPUT_LOW_CHARGE_DISABLED      = 0,
    BTS_UNIT_INPUT_LOW_CHARGE_RESTRICTED    = 1,
    BTS_UNIT_INPUT_OK                       = 2,
    BTS_UNIT_INPUT_HIGH_DISCHARGE_RESTRICTED = 3,
    BTS_UNIT_INPUT_HIGH_DISCHARGE_DISABLED  = 4,
} bts_unit_state_t;

/*
 * Hardware envelope of the TIDA-010086 unit itself. Any cell profile that
 * asks for more than this is clamped before it reaches the BTS - see
 * cell_profiles.c.
 *
 * The current is the highest SETPOINT, not the sense chain's 10 A full
 * scale. It mirrors BTS_SETPOINT_MAX_A in the C2000's bts_user_settings.h,
 * which clamps there too. It used to be 10 A, above the C2000's then-8 A
 * software trip, so an 8 A run regulated with its own trip exactly on it and
 * faulted over and over (2026-11-07). The trip is now 9 A and the hardware
 * comparator 9.75 A; change these together.
 */
#define BTS_UNIT_MAX_CURRENT_A      8.0f
#define BTS_UNIT_MAX_VOLTAGE_V      5.0f

/*
 * Wire <-> float conversion.
 *
 * The C2000 emits the float most-significant byte first. These helpers are
 * endian-independent on the ESP32 side: they assemble through a uint32_t
 * rather than aliasing a float, so they are correct regardless of how the
 * compiler lays out the target.
 */
static inline float bts_wire_to_f32(const uint8_t b[4])
{
    union { uint32_t u; float f; } cvt;
    cvt.u = ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) |
            ((uint32_t)b[2] << 8)  | ((uint32_t)b[3]);
    return cvt.f;
}

static inline void bts_f32_to_wire(float value, uint8_t b[4])
{
    union { uint32_t u; float f; } cvt;
    cvt.f = value;
    b[0] = (uint8_t)((cvt.u >> 24) & 0xFFu);
    b[1] = (uint8_t)((cvt.u >> 16) & 0xFFu);
    b[2] = (uint8_t)((cvt.u >> 8)  & 0xFFu);
    b[3] = (uint8_t)(cvt.u & 0xFFu);
}

#ifdef __cplusplus
}
#endif

#endif /* BTS_REGS_H */
