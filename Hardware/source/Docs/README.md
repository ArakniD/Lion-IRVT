# Slot Calibration — Bench Procedure

How to calibrate one or more slots on the eight-channel battery test system
(BTS), with the hardware in front of you.

This is the operator's document. You do not need to read anything else to run
a calibration.

### The other documents in this directory

| File | What it is |
|---|---|
| [`api-specification.md`](api-specification.md) | Part 1 the HTTP API; Part 2 the **complete I2C register map** — 280 registers in four regions, verified against `registers.h`. The authority for any address |
| [`ble-specification.md`](ble-specification.md) | The GATT service: 12 characteristics, packed record layouts, notify behaviour, protocol versioning |
| [`data-flow.md`](data-flow.md) | How measurements, commands, settings and calibration move between CPU1, CPU2, the ESP32 and a host. Diagrams, the measured rates, the CLA telemetry filter, and the dead paths |
| [`supervision-and-state-design.md`](supervision-and-state-design.md) | The design contract for the PAUSED state, the host watchdog and F-RAM state persistence |
| [`calibration-design.md`](calibration-design.md) | The calibration mathematics, opcodes and state machine. A design document — for any address, `api-specification.md` §2.8 is the authority |
| [`calibration-flow.md`](calibration-flow.md) | The calibration procedure and state machine as diagrams |
| [`hardware-resources.md`](hardware-resources.md) | PIE, ACK groups, XINT, X-BAR, ADC base and CLA1 allocation across both cores |
| [`esp32-hardware-connections.md`](esp32-hardware-connections.md) | ESP32 proxy pin usage: the ST7789 LCD, rotary encoder, WS2812B slot LEDs and I2C link, by header pin and GPIO |

---

## Read this first

> ### Status, firmware v0.5.1, 2026-12-26 - all eight slots, no extra power
>
> - **All eight slots discharge together at 7.8 A per slot without issue**, on
>   VTC5 cells into the 48P4S bank on the input. That is about 62 A of cell
>   current in total, and the NMC default of 3C for a 2600 mAh cell.
> - **The ESP32 is stable without external power.** It runs from the board alone,
>   with no USB cable plugged in as an extra supply. On v0.3.0 it browned out
>   repeatedly (2026-11-17). Since then Wi-Fi is off while Bluetooth is
>   connected and the slot LEDs run at 5% (v0.4.0).
>
> Both were seen in normal use on the bench unit. Two cautions remain: **a
> firmware update over Wi-Fi still needs USB or a solid 5 V supply**, as it has
> not been retried without one, and the ESP32 sometimes needs its reset pressed
> after the board is powered up.

> ### Hardware status, 2026-10-08 - converter verified, trip levels not
>
> Slot 1 has now run real current both ways on this firmware, and ended on its
> own termination rule. Measured on the bench:
>
> | Test | Result |
> |---|---|
> | Charge, 1 A into a short | ran 205 s, regulated at 1.00 A, no trip |
> | Discharge, 1 A into a 3.46 V supply | ran 206 s, 57.7 mAh, no trip on enable |
> | Discharge, 100 mA | ran until stopped, no trip on enable |
> | Discharge termination, `V_MIN` 0.5 V | supply wound to 0 V; slot ended as **END** (`FINISHED`), not as a trip |
>
> The two current paths agree at 1 A (ADS131M08 1.00 A, internal ADC 0.98 A),
> and the charge counter integrates to the commanded current (57.0 mAh in
> 205 s at 1 A). Before this, a discharge latched the CMPSS low comparator on
> every enable; the deadband input fix and the converter duty seed cleared it.
>
> **What is still unproven is the trip LEVEL**, which is why the section below
> stands. The comparators have now been seen to latch - wrongly, on the old
> deadband - but never against a real over-current at the ±9.75 A threshold.
>
> **Two things that look like faults and are not:**
>
> - **A discharge that runs below its set current**, with status bit 22
>   (`BUS_LIMITED`), is the input-bus foldback. The energy a discharge removes
>   goes back onto the input; as the bus nears `eDischargeRestrictV` every
>   discharging slot gives up the same share of current to hold it there. Six
>   slots at 8 A lifted this bench's supply from 14.5 V to 15.0 V. The limits
>   are set for the 48P4S bank on the input: discharge folds back from 16.4 V
>   and stops at 16.8 V (4.2 V per cell, also the firmware ceiling); charge
>   folds back from 13.0 V and stops at 12.8 V. `AT+DRV?`, `AT+DDV?`, `AT+CRV?`
>   and `AT+CDV?` read the live values. Before 2026-12-26 the slots were
>   stopped at the restrict limit, with no fault bit, and a limit written by a
>   host was lost at the next power cycle.
> - **A discharge that ends at once as `FINISHED`** is the `V_MIN` cutoff, not
>   a trip. A bench supply in current limit collapses the slot voltage the
>   moment the converter starts drawing; give it more current headroom.
>
> **The internal-ADC current reads ~60 mA high at low current** (0.16 A
> against the ADS131M08's 0.10 A at a 100 mA setpoint), while agreeing to 2%
> at 1 A - a fixed zero offset, uncorrected because the slot has not been
> through the two-point routine. The control loop and the counters use the
> ADS131M08, so regulation is unaffected; anything reading `eChX_CellCurrent`
> at low current is not.

> ### The hardware over-current trips have not been tested at their level
>
> All eight are **enabled** in this build (`BTS_TRIP_HW_CH1..8_ENABLED (true)`,
> [`bts_user_settings.h`](../tida-010086/bts_F2837xD_8ch/bts_user_settings.h)),
> and they are **armed only while a slot is running** — `serviceTripArming()`
> in `bts_cpu1.c` arms the comparators once a slot is commanded to run and
> disarms when the last one stops. Arming at boot is not possible: an unpowered
> sense chain reads as −10 A and would latch a trip on every slot before the
> board did anything.
>
> So a calibrating slot is covered from the moment it starts driving current —
> with one exception worth knowing: a group is **all-or-nothing**. If the
> ENABLE strap masks off any member of the group you are calibrating, the whole
> group is left unrouted and none of it has a hardware trip, even while
> running. In an ungrouped build (MODE 0) each slot is its own group and the
> exception does not arise.
>
> The caution is therefore not "there is no trip". It is this: **the trips are
> live and have been seen to latch, but never against a real over-current.**
> The levels (±9.75 A hardware, above the 9 A software trip) have not been
> measured, so treat the supply's own limit as the protection you trust.
>
> Three consequences, all of which matter during calibration because
> calibration deliberately drives real current:
>
> 1. **Do not run calibration unattended.** Stay at the bench with a hand near
>    the supply's output switch.
> 2. **Set the bench supply's own current limit before you start.** 3 A is a
>    sensible backstop for the 2.5 A the procedure draws. Treat it as your
>    fast protection until the unit's own trip has been seen to work.
> 3. **An untested trip can fail the other way too.** If a sense chain does not
>    behave as documented, a slot may latch a trip the instant it starts rather
>    than failing quietly. A slot that trips immediately on every start is this,
>    not a wiring fault at the terminals.

> ### Enter the DMM current as a MAGNITUDE
>
> Calibration runs in **discharge**, and the firmware applies the discharge
> sign itself. When the meter reads `-2.4991 A`, you enter `2.4991`.
>
> Entering `-2.4991` is the single easiest way to end up with an inverted
> current reading on that slot — it will look plausible, pass validation, and
> report every subsequent discharge with the wrong sign. `calibrate.py` takes
> the absolute value for you; if you are driving the sequence by hand over
> HTTP, this is on you.

---

## What calibration does, and why

Each slot has two independent measurement paths looking at the same cell:

| Path | Converter | Resolution | Used for |
|---|---|---|---|
| External | ADS131M08 | 16-bit | the control loop's current reference, and reporting |
| Internal | F2837xD on-chip ADC | 12-bit at a 2.5 V reference | the cell voltage and current a host reads today |

Neither is accurate out of the box. Component tolerance in the sense
resistors, the divider networks and the converter references means each slot
reads a few percent off, and differently from its neighbours.

Calibration measures that error against a **traceable external reference** —
your DMM — at two points per quantity, fits a straight line through them, and
stores the resulting gain and offset for that slot. Both paths are calibrated
at the same time, from the same physical stimulus, so they agree with each
other as well as with the meter.

The results live in the FM24V10 F-RAM on the unit and are reloaded at every
boot. They survive a power cycle. (The function names in the firmware say
`readEEPROM` / `writeEEPROM`, but the part is F-RAM — there is no write-cycle
budget to worry about and no erase delay.)

**A slot needs calibrating when:** it is a new or repaired unit, a sense
resistor or converter has been replaced, the slot disagrees with a meter by
more than about 1 %, or the firmware's calibration header revision has changed
(after which every slot falls back to compiled defaults and reports no ticks).

---

## Equipment

| | |
|---|---|
| **DC bench supply** | 0–5 V, 3 A, with an adjustable current limit and a genuine constant-current mode. This is both the voltage source for the voltage phase and the current sink path for the current phase. |
| **DMM** | Agilent/Keysight with a LAN port, SCPI on TCP 5025. Verified models: 34401A, 34410A, 34411A, 34450A, 34460A, 34461A, 34465A, 34470A. It must measure DC volts and DC amps to at least 2.5 A. |
| **Host** | A PC with Python 3.10+, `bleak` installed, on the same network as the DMM and in Bluetooth range of the tester. |
| **Leads** | Two pairs of test leads for the slot terminals, plus a set for the DMM. Use leads rated for 3 A on the current path — thin probe leads drop enough voltage at 2.5 A to matter. |
| **The tester** | Powered from its DC input, advertising over BLE as `BTS-Tester`. |

You do **not** need a cell in the slot. Calibration uses the external supply
for both phases. Remove any cell before you start.

---

## Bench preconditions

These two will waste an afternoon if you skip them.

**1. The DC input must be above `eChargeDisableV` (default 9 V).**

Below it, the unit settles into `eInputLow_ChargeDisabled` and **no slot will
start** — the guard is checked both when a mode is written and again at 10 Hz
while running, so a marginal input stops a slot a fraction of a second after
it starts, which looks like an intermittent fault rather than a supply
problem. Check the reported input voltage before you begin:

```
curl http://<tester-ip>/api/status | grep input_voltage
```

Note this is the guard on the **input bus**, not the cell voltage on the slot.

**2. A latched `TZOSTFLG` cannot be cleared while its trip source is still
asserted.**

If a slot tripped earlier, clearing the fault does nothing until you remove
whatever is asserting the trip. A clear that "doesn't take" is this, not a
dead slot. Fix the cause, then clear.

**3. Slots may come back from a reset as `PAUSED` + `RESTORED`.**

The unit saves each slot's run state to F-RAM every 6 s. If it was power-cycled
or reset while a slot was running, that slot comes back **paused, with its
counters intact, and deliberately refuses to resume on its own** — the cell
may have been swapped while the unit was off.

Calibration is refused while any slot is running a test, and a restored slot
still counts as running for that check. `/api/status` shows it as
`bts.restored: true`. Stop it (`POST /api/abort_all`) before you calibrate;
resuming it is the wrong move if you are about to pull the cell out anyway.

**4. The host watchdog will pause running slots after 30 s of silence.**

If nothing is polling the unit — no ESP32, no script — every slot that is
charging or discharging pauses after 30 seconds, with `bts.watchdog_tripped`
set. This does **not** affect the slot you are calibrating: a calibrating slot
is not "running" in that sense and the watchdog leaves it alone. It affects
any *other* slot that happened to be mid-test, which is another reason to stop
everything before a calibration session.

`calibrate.py` drives the unit over BLE, and each of its commands becomes an
I2C write through the proxy, so the traffic does reach the watchdog. But the
thing that keeps it fed reliably is the proxy's own 250 ms I2C poll — **leave
the ESP32 powered and connected** for the whole session.

That same poll is what lights the slot LEDs. The proxy owns the strip, so
unplugging the ESP32 mid-session does not just stop the watchdog being fed —
it stops the indicators telling you anything. See the troubleshooting table.

---

## Wiring

Calibration has two phases and they need different connections. The script
prompts you at each change; this is what those prompts mean.

### Voltage phase — DMM in PARALLEL

The supply sets the slot terminal voltage; the DMM measures what is really
there.

```
    DC bench supply                    BTS slot N
    +-------------+                  +-----------+
    |          (+)|------------+-----| (+)       |
    |             |            |     |           |
    |          (-)|------+-----|-----| (-)       |
    +-------------+      |     |     +-----------+
                         |     |
                       (-)|   |(+)
                      +---------+
                      |   DMM   |   CONF:VOLT:DC
                      +---------+
```

Connect the DMM **at the slot terminals**, not at the supply. The lead
resistance between them is exactly the error you are trying to calibrate out.

Supply output ON, current limit 0.5 A is plenty for this phase.

### Current phase — DMM in SERIES

The slot draws a fixed discharge current; the supply is the sink path for it,
and the DMM counts every amp on the way through.

```
    DC bench supply                    BTS slot N
    +-------------+                  +-----------+
    |          (+)|---+          +---| (+)       |
    |             |   |          |   |           |
    |             | +---------+  |   |           |
    |             | |   DMM   |--+   |           |
    |             | +---------+      |           |
    |             |   |  CONF:CURR:DC|           |
    |             |   +--------------+           |
    |          (-)|---------------------| (-)    |
    +-------------+                  +-----------+
```

Move the DMM's lead from the volts jack to the **amps jack** — on most
Keysight meters that is a physically different terminal, and forgetting is the
usual cause of a reading of zero.

Set the supply to about 3.7 V and **set its current limit to 3 A**. That limit
is the safety backstop for the whole procedure.

---

## Procedure

### The automated way

```powershell
cd esp32-btle-proxy
py -3.10 tools\calibrate.py
```

On the first run it asks for the DMM's IP address, the SCPI port (5025) and
the tester's BLE address (leave blank to scan for `BTS-Tester`). Those are
saved to `tools\calibrate.ini` and reused.

The script then walks slots 1 to 8, prompting at each connection change and
refusing to advance until the slot's live reading is inside the required
window. Useful flags:

| Flag | Effect |
|---|---|
| `--slots 3,5` | only those slots; `--slots 2-4` also works |
| `--dry-run` | the whole flow against a simulated tester and DMM, no hardware |
| `--reconfigure` | re-prompt for the addresses |
| `--report out.json` | where the JSON report goes |

At any prompt, `s` skips the current slot; Ctrl-C stops the run. Both paths
issue `CAL_CMD_EXIT`, so a slot is never left driving current.

### What happens per slot

1. **Connect** — supply and DMM across the slot, DMM in parallel.
2. **Enter calibration** — the slot stops regulating and zeroes its reference,
   but keeps measuring. Its LED flashes white.
3. **Voltage, low point** — set the supply to about **0.85 V**. Wait for the
   live per-unit reading to settle below 0.2. The DMM reading is captured.
4. **Voltage, high point** — raise the supply to about **4.25 V**, per-unit
   above 0.8. Captured.
5. **Current, zero point** — supply output off, current path broken. The slot
   captures what it reads with no current flowing. This is the offset.
6. **Current, loaded point** — DMM into series, supply to 3.7 V with its limit
   at 3 A, output on. The slot drives 0.25 pu of discharge (about 2.5 A) and
   settles for two seconds. The DMM reading is captured as a magnitude.
7. **Compute and save** — the two-point fit runs, the results are validated
   against their expected windows, written to F-RAM and reloaded into the
   control core.
8. **Exit** — the reference is zeroed and the slot returns to normal.
9. **Verify** — the script reads the slot's status bits back and confirms both
   ticks are set.

> **Why 0.85 V and 4.25 V, when the design document's worked example says 1.0 V
> and 4.0 V?** At the gain these slots actually have, 1.0 V reads 0.2024
> per-unit — just *above* the `< 0.2` low window, so the capture is rejected.
> 4.0 V clears the high window by only 1.5 %. The values here leave margin at
> both ends. If your slot's gain differs, follow the live per-unit number the
> script prints rather than the voltage.

### Doing it by hand

Every step is an HTTP POST, if you would rather drive it yourself. Full
request and response shapes are in
[`api-specification.md`](api-specification.md).

```bash
T=http://<tester-ip>
curl -X POST $T/api/calibration/enter         -d '{"slot":2}'
curl -X POST $T/api/calibration/voltage       -d '{"measured_v":0.84968}'
curl -X POST $T/api/calibration/voltage       -d '{"measured_v":4.24992}'
curl -X POST $T/api/calibration/zero_current  -d '{}'
curl -X POST $T/api/calibration/fixed_current -d '{"pu":0.25}'
sleep 2
curl -X POST $T/api/calibration/current       -d '{"measured_a":2.4991}'   # MAGNITUDE
curl -X POST $T/api/calibration/save          -d '{}'
curl -X POST $T/api/calibration/exit          -d '{"slot":2}'
curl     $T/api/calibration
```

`slot` is **0-based** on the wire (slot 3 on the front panel is `{"slot":2}`).
The script shows you 1-based numbers and converts.

---

## Reading the display

The panel is 320x240, landscape. Normally it shows every slot at once, with a
menu pane on the right that the rotary encoder drives:

```
+--------------------------------------------------------------------+
| BTS LINK OK   Vin 14.32                                   (wifi)(bt)|
| # MODE    VOLTS     AMPS   mAh  C/m |  SLOT 3 MENU               |
| 1 CHG    4.105    1.50    1234 23.1 |  > Run mode   >            |
|   CC                       4.6k   12 |    Settings   >            |
| 2 IDL    0.003    0.00       0   --  |    Clear fault             |
| 3 FLT    3.712    0.00     812 24.0 |    < Back                  |
|  ...                                 |                            |
+--------------------------------------------------------------------+
```

### The slot table

One row per slot. **Volts and amps are large** - they are what you read from
across the bench - and come from the **16-bit ADS131M08**, the converter the
BTS regulates against and integrates its counters from, not the 12-bit
internal ADC. (BLE and HTTP still report the 12-bit pair, so a client and the
panel can differ by the two converters' disagreement; the calibration screen
shows both side by side.) Everything else is small:

- **Mode**, a three-letter code:

  | Code | Meaning |
  |---|---|
  | `IDL` | Idle |
  | `CHG` / `DSG` | Charging / discharging - a test phase, or a bare run from the menu or a host |
  | `CHK` | Measuring the open-circuit voltage before a test |
  | `RST` | Resting between test phases |
  | `RCH` | Recharging to shipping charge after a test |
  | `END` | Finished |
  | `FLT` | Faulted - see the fault dialog below |
  | `ABT` | Aborted |
  | `PSE` | Paused by a command |
  | `PWD` | Paused because the host link was lost (the unit's watchdog) |
  | `PRS` | Paused because the unit reset mid-run - **check the cell before resuming** |
  | `BAL` / `SS` / `RDY` | Pre-charge: balancing, soft start, ready for a cell |
  | `OFF` | Disabled by the ENABLE strap |

- **CC / CV** under the mode, while a slot is regulating: which half of the
  charge law is in control. CV means the taper has started.
- **mAh over mWh**, then **temperature over minutes**. Temperature turns red
  at the slot's limit, and reads `--` with no sensor.

### The menu

Everything is the encoder: **turn to move, press to choose.**

1. Turn to pick a slot - it is highlighted with a `>` - and press.
2. The slot's menu opens in the right-hand pane:
   - **Run mode** - Idle, Auto-test, Discharge, Charge. A tick marks what the
     slot is doing now. Idle stops whatever is running.
   - **Settings** - every cell setting (below).
   - **Clear fault**, **Pause**, **Resume** - only when they apply.
3. **Long press goes back one level.** KEY0 goes straight back to the slot
   list from anywhere. After a minute with no input the panel returns to the
   slot list by itself and drops anything not saved.

### Emergency stop

**Hold KEY0 for about a second to stop every slot.** It switches the converter
off on all eight slots and ends any test or direct run, from any menu, and also
while the panel is waiting for the unit or showing the calibration screen.
The panel shows "ALL STOPPED".

- It stops **everything**, not just the selected slot.
- It does **not clear faults.** A faulted slot stays faulted and visible, and
  still cannot be started until you clear it.
- It stops the converters, so a slot that was PAUSED by the unit stays paused
  with its counters kept - resuming is still your decision.
- If the stop cannot reach the unit - the I2C link is down - the panel shows
  "STOP FAILED". **Do not trust it in that case:** the BTS's own watchdog will
  pause running slots after 30 s without a host, and the hardware over-current
  trips remain, but remove power if you need the slots off now.
- It is a software stop over a bus. It is not a hardware e-stop and does not
  replace one.

Refusals appear in the pane's top line for a few seconds - "Clear fault 1st",
"Busy or not set", "Tripped/paused" - so the reason is never only in a log.

### Slot settings

Chemistry, model, capacity, charge voltage, cutoff voltage, charge, discharge
and termination current, temperature limit, time limit, recharge-to-shipping
and its percentage. Press a setting to edit it, turn to change it, press to
accept. **"< Save" at the bottom writes them**; backing out with a long press
also saves.

- **Turning speed sets the step.** Slow, deliberate turns move 1 mV or 1 mA.
  Turning faster moves 10, then 100, then 1000 (voltages stop at 100 mV a
  step - the whole range is only 5 V).
- **Each value starts from what the slot will actually use**, so you adjust
  from the real number, not from zero.
- **Settings can only be made more conservative than the cell allows.** The
  charge voltage cannot go above the chemistry or model's limit, the cutoff
  cannot go below it, and the temperature limit cannot be raised. Spinning
  past the limit stops at the limit.
- **Changing the chemistry or model resets the voltages and currents** to the
  new cell's defaults. A 4.2 V target is wrong for an LFP cell.
- **A slot has to be set up before it will run.** Auto-test, Charge and
  Discharge are refused on a slot with no settings saved.

### Faults

When a slot faults, a large red dialog opens over everything, naming the slot
and the reason. Turn to choose:

- **CLEAR** acknowledges the fault on the ESP32 and on the unit, including a
  latched over-current trip.
- **IGNORE** closes the dialog. The slot stays faulted and **cannot be
  started until it is cleared** - from the slot's menu, or over BLE or HTTP.

### Calibration

While a slot is calibrating, the panel switches to the calibration screen and
shows only that slot:

```
+--------------------------------+
| CALIBRATION      SLOT 3        |
+--------------------------------+
|           ADS131    F28 ADC    |
|  V        4.1982    4.1975  [v]|
|  pu       0.8412    0.8409     |
|  A       -2.4991   -2.4987  [v]|
|  pu      -0.2502   -0.2499     |
|  T        23.4 C               |
+--------------------------------+
| LO set  HI set   I0 set        |
+--------------------------------+
```

- **Two number columns.** `ADS131` is the 16-bit external converter, `F28 ADC`
  the 12-bit internal one. They should agree to roughly the resolution of the
  12-bit path — around 1 mV on voltage. A large disagreement after a
  successful calibration means one path's wiring is not what you think.
- **`pu` rows** are the raw per-unit readings the two-point maths consumes,
  before any gain is applied. These are the numbers the capture windows
  (< 0.2, > 0.8) are checked against.
- **The green ticks `[v]`** at the right of the V and A rows are the point of
  the whole exercise. A tick means that slot has valid, persisted calibration
  for that quantity. They are driven from what is stored in F-RAM, not from
  this session's captures, so **a slot calibrated last month still shows its
  ticks today**. A slot with no tick is running on compiled defaults.
- **The footer** lists which capture points are currently held: `LO set`,
  `HI set`, `I0 set`, `I1 set`. They clear when you exit or clear.
- **The slot's LED flashes white** while it is calibrating. A fault colour
  out-ranks it — if the LED shows a trip, the trip is what matters.
- **The LEDs come from the ESP32 proxy, not from the unit.** The proxy reads
  each slot's state over its 250 ms I2C poll and drives the strip itself, so a
  colour can lag the slot it describes by up to about a quarter of a second.
  It also means the strip has two failure modes of its own — all eight amber,
  and frozen — both in the troubleshooting table below.

The encoder does nothing during calibration, or while the panel is waiting
for the unit: input is discarded rather than acted on behind a screen that
hides the menus. The calibration procedure is driven over BLE or HTTP.

### The slot LEDs run in reverse

The LED strip is chained from slot 8: **LED 1 shows slot 8 and LED 8 shows
slot 1**, so each LED sits above its own slot.

---

## Troubleshooting

| What you see | What it means | What to do |
|---|---|---|
| `per-unit reading outside the required window` | The supply is set so the slot reads between 0.2 and 0.8 pu — the firmware cannot tell which point you meant. | Follow the live pu number the script prints. Below 0.2 for the low point, above 0.8 for the high. Roughly 0.85 V and 4.25 V. |
| `busy - another slot is already in calibration` | Only one slot calibrates at a time. | `CAL_CMD_EXIT` the other slot. `CAL_CMD_ENTER` force-exits the others, so this usually means a stale session from a crashed script. |
| `slot is running a test - stop it first` | A charge or discharge test is active somewhere on the unit. **A slot that came back `PAUSED` + `RESTORED` after a reset counts as running.** | Stop it: `POST /api/abort_all`. |
| `slot is disabled by its ENABLE strap, or is a group follower` | The ENABLE dip switch masks this slot off, or it follows a lower-numbered leader and has no control loop of its own. | Check the MODE/ENABLE straps. In a group, calibrate the leader. |
| `insufficient captures` | Voltage needs both points; current needs the zero plus one loaded point. | Capture the missing point. Save computes and stores whichever of the two is complete, so a partial result is normal, not a failure. |
| `computed gain failed validation` | The fit landed outside its expected window — `IoutGain_pu` outside 0.05–0.20, or `VoutGain_pu` outside 0.10–0.40. | Almost always a wiring error: DMM on the wrong terminals, in the wrong jack, or measuring a different slot. Check and redo. |
| `F-RAM write failed` | The I2C write to the FM24V10 did not complete. | Check the I2C bus: `GET /api/i2c_diag`. |
| The slot never starts; nothing happens | The input bus is below `eChargeDisableV` and the unit is in `eInputLow_ChargeDisabled`. | Bring the DC input above 9 V. Check `/api/status`. |
| The slot stops about half a second after starting | Same cause. The input guard runs again at 10 Hz. | As above. |
| The slot trips during the current phase | Real over-current, or a trip source still asserted. Calibration exits and zeroes the reference — as designed. | Check the wiring for a short. A latched `TZOSTFLG` will not clear while its source is asserted. |
| Nothing happens for two minutes, then the slot stops | The dead-man timeout. If no calibration command arrives for 120 s while a slot is driving current, it auto-exits. | Expected. Re-enter and continue. |
| DMM reads 0 A in the current phase | The lead is in the volts jack. | Move it to the amps jack. |
| Another slot paused itself partway through the session | The host watchdog. Nothing talked to the unit for 30 s, so every *running* slot paused. The slot under calibration is unaffected. | Expected. Check the ESP32 is powered and its I2C link is up (`GET /api/i2c_diag`), then resume or stop the slot. |
| A slot shows `restored` after you power-cycled the unit | The F-RAM state block. It was mid-run when the unit went down, and came back paused with its counters rather than resuming into a cell that may have been changed. | Working as designed. Stop it before calibrating; resume it only if you know the same cell is still in the slot. |
| All eight LEDs flashing amber together | The ESP32 proxy cannot reach the unit over I2C. The proxy itself is alive — it is still driving the strip — but it has nothing current to show. Amber is used for nothing else, so this is always the link, never a slot condition. | Check the I2C wiring between the proxy and the unit, and `GET /api/i2c_diag`. Everything the proxy reports — display, HTTP, BLE — is stale until it clears. |
| The LEDs are frozen on a colour and never change | The ESP32 is dead, unplugged or held in reset. It drives the strip, and a WS2812B holds its last colour indefinitely once the frames stop — so you are looking at whatever was true when the proxy stopped. **Do not trust them.** A slot showing green may have tripped since. | Confirm it: the display, HTTP and BLE all come from the same ESP32, so they will be gone too. Power-cycle the proxy, then read the slot state back before touching anything. |
| The AT console answers only garbage | **Build skew**, not a hardware fault. The console is served by **CPU2**, and `SCI_setConfig()` derives its divisor from `DEVICE_LSPCLK_FREQ`. Editing the clock config and rebuilding only CPU1 leaves CPU2's divisor built for the old clock. | Rebuild and reload **both** cores, then connect at **115200 8N1**. |
| The AT console says nothing at all to `AT` | **By design.** `uartRxISR()` matches only `"AT+"`; a bare `AT` is dropped with no `OK` and no `ERROR`. | Probe with a real command, e.g. `AT+InputVoltage?`. |
| Current reads the right size with the wrong sign afterwards | A signed value was entered where a magnitude was wanted. | Recalibrate that slot's current. Enter the absolute value. |
| `unsupported DMM` on connect | `*IDN?` returned a model the script does not know. | Check it is the right instrument. `--allow-unknown-dmm` overrides, if you are sure it speaks the same SCPI. |
| Both ticks stay grey after a successful save | The save reported bit 7 but the status bits did not follow. | Re-read `/api/calibration`. If it persists, the F-RAM image may have failed validation on reload — power-cycle and check. |

---

## After calibration

The script prints a before/after gain table per slot and writes a JSON report
(`calibration-report.json` by default). Keep it with the unit's records — it is
the evidence of what the slot measured against a traceable reference, on what
date.

Verify the result independently before you trust the unit:

1. Put a known voltage on the slot and confirm the reported voltage matches the
   DMM.
2. Confirm the external and internal paths agree to about the 12-bit path's
   resolution.
3. Power-cycle the unit and confirm the values and the green ticks survive.
4. Deliberately provoke an over-current during a calibration and confirm the
   slot still trips and exits. Do this once on a new unit — it is the check
   that the safety path is real, and as of this writing **no board has been
   seen to trip**, so on an early unit this is not a formality. Put a scope on
   the slot's PWM and start low.

---

## Safety summary

- **The hardware over-current trips are enabled but unproven.** All eight are
  armed while a slot runs, at ±9.75 A, above the 9 A software trip. No board has
  been seen to trip. Keep the bench supply's current limit set and stay at the
  bench until one has.
- **The host watchdog is not over-current protection.** It pauses running
  slots 30 s after the host goes quiet — a supervision timeout measured in
  seconds, not a fast trip. It does not make unattended high-current testing
  safe.
- Calibration current is **discharge** — the external supply is the sink.
- Enter DMM currents as **magnitudes**.
- Only one slot calibrates at a time. Entering on one force-exits the others.
- Calibration is refused while any slot is running a test — including a slot
  restored as `PAUSED` after a reset.
- **A slot never resumes power by itself after a reset.** A restored slot
  holds its counters and waits for an explicit command. Do not script around
  this.
- The fixed-current setpoint is clamped to 0.8 pu (about 8 A).
- A trip, an exit, a host disconnect or a unit state change all zero the
  reference before anything else changes.
- A slot driving current with no command for 120 s auto-exits.
- Remove cells from the slot before calibrating it.

---

## Known issues

None in the debug console today. The spurious
`WARNING: host watchdog DISABLED` banner that earlier revisions described here
was removed from the firmware on 2026-09-22; if you see it, the unit is
running an old build.

> ### The AT console baud rate is no longer an issue — it works at 115200
>
> Earlier revisions of this document told you to connect at ~7267 baud. That
> was wrong, and the advice is withdrawn.
>
> The console runs correctly at the configured **115200 8N1** on the
> controlCARD FTDI backchannel. What looked like a wrong baud rate was **build
> skew**: the console is served by CPU2, `SCI_setConfig()` derives BRR from
> `DEVICE_LSPCLK_FREQ`, and the clock configuration was being edited with only
> CPU1 rebuilt and reloaded. CPU2 kept running a divisor built for the previous
> clock, so the apparent baud shifted every time — which was misread as
> confirmation of a hardware fault.
>
> The clock itself was never wrong. SYSCLK measures **179.7 MHz** against a
> configured 180 MHz (20 MHz XTAL ×18 /2), 0.17 % error. LSPCLK is 45 MHz and
> the driver programs BRR = 47, giving 117188 baud — 1.7 % off 115200 and
> comfortably inside UART tolerance.
>
> **Two practical rules from this.** Rebuild and reload *both* cores after any
> clock change. And probe the console with a real command such as
> `AT+InputVoltage?` — a bare `AT` is silently ignored by design, which reads
> exactly like a dead console.

