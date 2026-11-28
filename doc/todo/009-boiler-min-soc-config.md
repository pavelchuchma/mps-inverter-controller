---
id: 009
title: Configurable battery SoC floor for automatic boiler heating
type: enhancement
status: done
priority: medium
component: boiler
created: 2026-11-28
resolved: 2026-11-28
---

## Summary

Automatic regulation keeps the boiler OFF while the battery SoC (CAN 0x355) is
below a floor, and tolerates the larger discharge limit (7 A instead of 2 A) only
above a second threshold. Both were compile-time constants (70 % and 75 %). The
floor is now set from the settings page and persisted; the higher threshold is
derived from it.

## Proposed fix

- `relay.cpp`: runtime `boilerMinSoc` replaces `BOILER_RAISE_MIN_SOC`. NVS
  namespace `boiler`, key `minsoc` (UChar), clamped to the default on a corrupt
  value at boot, like the target temperature (008).
- The 7 A limit applies at `SoC > boilerMinSoc + BOILER_DISCHARGE_HIGH_SOC_OFFSET`
  (5 points). With the default 70 % the behaviour is unchanged (2 A up to 75 %,
  7 A from 76 %).
- Range 40–90 %, default 70 %. The UI offers steps of 10; the firmware accepts
  any value in range. 90 keeps the derived threshold at 95, so the 7 A band
  still exists. 40 leaves a wide margin above the SoC guard (15 %, see 007).
- A change takes effect on the next `autoRegulate()` tick without resetting any
  timer: raising the floor above the current SoC turns the boiler OFF
  ("battery SOC low"); lowering it lets the step-up paths run on their normal
  cadence. Manual mode ignores the floor (006).
- Interfaces: command `set_boiler_min_soc` (audit-logged), `bms` in
  `/status?full=1`, `min_soc` field in the `chajda-boiler` InfluxDB line, a row
  of buttons in the Boiler section of `settings.html`.

## Resolution

Implemented as proposed (firmware + `data/` web files).
