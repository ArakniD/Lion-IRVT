---
name: bts-c2000-program-and-start
description: STRICT programming and start-up rule for the dual-core TMS320F28379D battery tester. MUST be followed whenever this project's C2000 is flashed, loaded, reset, restarted or started through the debugger (XDS100, ccs-debug MCP tools, loadProgram, debugProject, reset, continue). Use it also when the ESP32 panel shows "WAITING FOR BTS" after a load, when CPU2 seems dead, or when CPU1's tasks run slowly after a load. Covers build order, flash order, the CPU2 boot-ROM stop, the emulation boot word, and the checks that prove the start worked.
---

# Programming and start-up rule: F28379D, both cores

Proven on this board 2026-12-26. Every earlier procedure for this project,
including TI's single-core habits and older notes in this repo, had the order
wrong.

## The rule

> **CPU1 STARTS CPU2. THE DEBUGGER NEVER DOES.**
>
> Program both cores with neither running. Reset both. Park CPU2 in its boot
> ROM. Then run CPU1 and let it start CPU2.

CPU1's image is built with `_STANDALONE`. In `main()` it muxes CPU2's pins,
hands over I2CA, I2CB, CANA and GS11-GS15 RAM, and only then sends the boot
command (`tryBootCpu2()`). A CPU2 started any other way runs without its pins,
peripherals and RAM.

## Before you start

- **All slots stopped**, confirmed by the user or by reading status. This
  resets the converter controller.
- **Do not flash one core only** after changing `registers.h`,
  `bts_user_settings.h` or anything shared. Build and flash both.
- Build `cpu1` with the `buildProject` tool. That tool builds only the active
  configuration, so build `cpu2` with
  `C:/ti/ccs2101/ccs/utils/bin/gmake -k -j 4 all -r -O` inside `cpu2/`.
  Its makefile misses header changes: delete `cpu2/*.obj` after editing a `.h`.
- Check the nine shared symbols have the same address in both `.map` files:
  `registers ipcMsg calValidFlags supervision canData cpu1Status startup_mode
  startup_enable ipcAck`.

## Procedure

`coreId` 0 is CPU1 and 2 is CPU2. Do every step, in this order.

| # | Tool call | Why |
|---|---|---|
| 1 | `debugProject bts_F2837xD_8ch` | Connects. It also puts **CPU1's image on CPU2**, so step 4 is not optional |
| 2 | `pause` core 0 **first**, then `pause` core 2 | CPU1 restarts the whole unit when CPU2 stops for a second, so CPU1 must already be halted |
| 3 | `loadProgram` core 0, `cpu1/bts_F2837xD_8ch_cpu1.out` | |
| 4 | `loadProgram` core 2, `cpu2/bts_F2837xD_8ch_cpu2.out` | |
| 5 | `reset` core 0, then `reset` core 2, both `"CPU Reset"` | Both PCs must now be in ROM, `0x3Fxxxx` |
| 6 | `writeMemory` core 0, location `0xD00`, type `16`, value `0x0B5A` | Tells CPU1's boot ROM to boot from flash with a probe attached |
| 7 | `continue` core 2 | CPU2's ROM runs, then **halts itself** at `0x3FE44E` |
| 8 | wait about 1 s, check core 2 PC is `0x3FE44E` | The ROM's `ESTOP0`: it stops there only when a debugger is attached |
| 9 | `continue` core 2 **a second time** | CPU2 now idles in ROM, waiting for CPU1 |
| 10 | `continue` core 0 | CPU1 boots from flash, sets everything up and starts CPU2 |

**Or run `scripts/flash.js`**, which does all ten steps and prints the checks
below. It uses CCS's scripting engine, so it works when the IDE's debug tools
do not:

```
cd C:/ti/ccs2101/ccs/scripting
../ccs_base/cloudagent/node.exe launcher.mjs <repo>/.claude/skills/bts-c2000-program-and-start/scripts/flash.js
```

## Prove it worked. Do not skip this.

Wait 5 s, then check all four:

| Check | Good | Bad |
|---|---|---|
| core 0 `cpu2BootState` | `3` `eCpu2BootAcked` | `0` or `1`: CPU2 is still in ROM |
| core 2 `PC` | `0x09xxxx` or `0x01xxxx` | `0x3FExxx`: still in ROM, repeat step 9 |
| core 0 `vTimer0[0]`, read twice 10 s apart | up by about 10000 | about 600: CPU1 is starved, start again |
| core 2 `dbgSlaveAddr`, read twice | rising | not moving: the ESP32 cannot reach the unit |

Then read a register through the ESP32, for example `AT+InputVoltage?` on COM6.
"Running" from `getTargetState` proves nothing: a dead start also says Running.

## The watchdog and the probe

CPU1 restarts the unit when either core stops (since v0.5.0). While debugging:

- Halting CPU1 is safe: its watchdog stops counting while it is halted.
- Halting **CPU2 alone** restarts the unit after about 1 s. To step CPU2, first
  set `BTS_wdInhibit = 1` on core 0. A restart clears it.
- **After any restart while debugging, CPU2 waits at `0x3FE44E`** and the panel
  shows "WAITING FOR BTS". Do step 9 once more.
- **Finish every debug session with a power cycle, debug cable out.** Pulling the
  cable is not enough: the chip still believes a debugger is attached, and the
  unit would not come back after a fault. Proven both ways 2026-12-26. The
  board is also fed from the ESP32's USB, so unplug that as well.
- **Attaching the debugger resets the unit.** Stop the slots first.

`AT+SYSINFO?` on COM6 says why the unit last started.

## Never

- **Never run CPU1, then pause it and load CPU2.** This was the old procedure.
  CPU2 came up without its pins and spun in an interrupt, and CPU1 ran at a
  sixteenth of its proper task rate, while both cores reported "Running".
- **Never use `"System Reset"`.** On this setup it returns Success and resets
  nothing. Always confirm a reset by reading the PC.
- **Never use `restart`** after a build. It does not load the new image.
- **Never `continue` CPU2 only once.** It will be sitting at its `ESTOP0`.
- **Never judge a power-up with the probe attached.** With no boot word at
  `0xD00`, CPU1 parks in ROM. For a true cold-start test, end the session,
  unplug the probe and cycle the power.

## When it goes wrong

| Symptom | Cause | Do |
|---|---|---|
| Panel shows "WAITING FOR BTS" | CPU2 is not running its application | Checks above, then steps 5 to 10 |
| CPU2 PC stuck at `0x3FE44E` | Halted at the ROM's `ESTOP0` | `continue` core 2 once more |
| CPU1 fine, CPU2 idle at `0x3FE44F`, `cpu2BootState` = 2 | Firmware older than 2026-12-26 kept "already booted" across a warm reset | Flash current firmware |
| Both "Running", nothing works | Wrong order was used | Steps 5 to 10. No need to reprogram |
| Unit restarts again and again | `eResetCause` names the fault. `CPU2_LOST` while debugging is usually CPU2 halted | See above |

## Why globals need care here

The project links with `--ram_model`. Only a debugger load writes initial
values into globals. A boot from flash loads none, and a warm reset keeps the
previous run's values. Any variable whose starting value matters must be set
in `main()`, on both cores. `static uint16_t x = 1;` is not enough.
