---
id: 013
title: Inverter power saving mode (program 04) to cut the night-time draw
type: enhancement
status: in-progress
priority: medium
component: inverter, boiler, web
created: 2026-12-15
---

> **Status 2026-12-15:** switch on the settings page and the boiler change are
> flashed; power saving is on since 19:43 CET as a trial. Evaluation and the
> next steps below are open.

## Summary

With nothing but a few watts on the AC output the inverter takes about 45 W
from the battery all night. Program 04 "power saving" (QFLAG letter `J`) lets
it drop the output until a load appears. The trial is to find out how much that
saves and whether the boiler and the rest of the installation can live with it.

## Observed behavior

Times CET, sources `app.log` and InfluxDB (`chajda-battery-can`,
`chajda-inverter`, `chajda-boiler`).

- **Before.** Nights of 12-12 to 12-15, 23:00–05:00: the battery supplies a
  steady 53–54 W (1.1 A) while the AC output carries about 8 W / 22 VA.
- **After `PEj`** (2026-12-15 19:43:31): 9 W (0.2 A) from the battery within a
  few minutes. The inverter reports 11–17 V on the output and 1–3 W, and still
  answers QMOD with `B`, never `H`: the mode letter does not show the sleep.
- **The output is not switched off completely.** The low voltage is enough for
  the boiler input opto: `on` stays true while the inverter sleeps, so the ESP
  still sees whether the physical thermostat is closed.
- **Flag letters are lower case.** `PEJ` was answered with NAK twice, `PEj`
  with ACK. QFLAG reports the letters in lower case as well.
- **Waking on a load takes one to two seconds.** Three manual attempts with the
  10 s hold (see below) on 2026-12-15:

  | Time | Command | Input loss in `app.log` | Result |
  | --- | --- | --- | --- |
  | 21:32:26 | 500 W | 21:32:27 off, 21:32:28 on | 220 V, 514 W |
  | 21:33:45 | 500 W | none (shorter than the 200 ms debounce) | 220 V, 500 W |
  | 21:34:13 | 2000 W | none | 220 V, 2025 W |

  The same attempt with the old firmware (21:10:38) failed: relay A closed, the
  load pulled the low voltage down, the input read off after 200 ms and the
  force-off opened the relay before the inverter had detected the load.
- **Falling asleep** takes less than 10 s after the load is gone; the battery
  draw is back at 9 W within half a minute. The transition can show as a short
  input loss with the boiler off (21:34:26 off, 21:34:27 on).

## Implemented

- ✅ `data/settings.js`: row 04 is editable (`edit: { kind: "flag" }`), writes
  `PEj` / `PDj` through `/inv_set`; enabling adds a warning to the
  confirmation. The web side is generic for QFLAG rows, only row 04 uses it.
- ✅ `src/esp_webserver.cpp`: `/inv_set` accepts exactly `PEj` and `PDj`, no
  other flag letter. The writes count against the manual daily budget.
- ✅ `src/relay.cpp`: a missing boiler input forces the chain to OFF only after
  `BOILER_INPUT_OFF_DELAY_MS` (10 s). Until then the relays are held and
  neither regulation nor stepping runs; the other force-offs act at once. The
  reported input state keeps its 200 ms debounce, and every change is logged
  (`Boiler input on -> off`). The relay B verifier reads "verified" without
  voltage (`doc/heater_relay_control_spec.md`), so the hold cannot trip the
  sticky fault.

## Next steps

- ⬜ Run a few days with power saving on and compare the night-time battery
  draw and the morning SoC with the nights before. Expected: about 45 W less,
  0.7 kWh over a 16 h night.
- ⬜ Check the first automatic step-up on PV surplus with a sleeping inverter:
  that it wakes, and that `autoRegulate()` is not misled by the inverter data
  of a sleeping output (11–17 V, 1–3 W).
- ⬜ Collect the input losses after a step-up from `app.log` and shorten
  `BOILER_INPUT_OFF_DELAY_MS`; 3 s looks sufficient so far.
- ⬜ Overload: when the inverter cuts the output, the boiler now stays
  connected for the length of the delay instead of 200 ms. Find out how fast
  the overload restart (flag `U`) brings the output back, and keep the delay
  below that.
- ⬜ Loads on the AC output that are too small to wake the inverter stay
  unpowered (the 8 W seen at night, a fridge in summer at about 35 W). The
  detection threshold of this unit is not known; decide whether that is
  acceptable or measure it.
- ⬜ Confirm from `chajda-phone` that the phone keeps charging over several
  days with power saving on.
- ⬜ After the trial decide: keep it on, switch it by the ESP for the night
  only (`PEj` at dusk, `PDj` at dawn, two EEPROM writes a day), or drop it.
- ⬜ If it stays: set the expected value and note of row 04 accordingly (it
  shows a mismatch while on), and show the sleep on the web pages, derived
  from the output voltage since QMOD does not report it.
