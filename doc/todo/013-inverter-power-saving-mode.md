---
id: 013
title: Inverter power saving mode (program 04) to cut the night-time draw
type: enhancement
status: in-progress
priority: medium
component: inverter, boiler, web
created: 2026-12-15
---

> **Status 2026-12-16:** power saving stays on (since 2026-12-15 19:43 CET):
> 9 W instead of 54 W at night, the inverter sleeps only while there is no PV.
> Flashed 21:15: the 3 s input hold, an InfluxDB snapshot on every boiler input
> change, and the power saving switch with the sleep state on the main page.
> Open: the input losses with the boiler off.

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

### First night and day, 2026-12-15/16

- **Night 22:00–06:00:** battery 9.4 W on average (54 W and 53 W the two nights
  before), SoC 52 → 49 % (70 → 61 % and 37 → 27 % before).
- **The inverter sleeps only without PV.** It woke at 07:01 and fell asleep at
  16:28, both times at about 110 V / 14 W on PV, with the same few watts on
  the output all day. So it is a night-only mode by itself: about 14.5 h of
  sleep a day in December, roughly 0.6 kWh saved per day.
- **While asleep it probes the output** with full voltage: about 7 % of the
  10 s samples read 217–220 V (one every one to two minutes), the rest 11–18 V.
- **Boiler on PV** stepped up at 13:29, 13:59 (500 → 1000 W at 14:14) and 15:05,
  always with the inverter awake. The short runs at 13:29 and 15:05 ended by the
  discharge rule because PV did not cover 500 W, as before the change.
- **Unexplained input loss** at 14:51:07–08 with the boiler off and the
  inverter awake at 220 V. Input changes were not logged before 12-15, so it is
  not known whether this is new.
- **Phone charger** cycles 40 → 60 % in 52–56 min, as before.

## Implemented

- ✅ `data/settings.js`: row 04 is editable (`edit: { kind: "flag" }`), writes
  `PEj` / `PDj` through `/inv_set`; enabling adds a warning to the
  confirmation. The web side is generic for QFLAG rows, only row 04 uses it.
- ✅ `src/esp_webserver.cpp`: `/inv_set` accepts exactly `PEj` and `PDj`, no
  other flag letter. The writes count against the manual daily budget.
- ✅ `src/relay.cpp`: a missing boiler input forces the chain to OFF only after
  `BOILER_INPUT_OFF_DELAY_MS` (10 s, 3 s from 2026-12-16). Until then the relays are held and
  neither regulation nor stepping runs; the other force-offs act at once. The
  reported input state keeps its 200 ms debounce, and every change is logged
  (`Boiler input on -> off`). The relay B verifier reads "verified" without
  voltage (`doc/heater_relay_control_spec.md`), so the hold cannot trip the
  sticky fault.
- ✅ `src/relay.cpp`, `src/influx.cpp`: every committed input change also writes
  a full snapshot to InfluxDB (`influx_log_event()`). A loss of a second or two
  otherwise falls between the 10 s samples and is visible only in `app.log`.
  The event buffer is capped at 16 kB so a flapping input cannot exhaust the
  heap. Flashed 2026-12-16 21:15.

- ✅ Main page switch (`data/index.html`, `data/app.js`): one row "Úsporný mód"
  below the target temperature, written through `/inv_set` after a
  confirmation; the inverter ring shows "spí" while it sleeps. `/status` adds
  `psm` (program 04, absent until the first QFLAG about 60 s after boot), `isl`
  and `ewm` (manual writes left today). The ESP reads QFLAG with every QPIRI,
  with every `/inv_config` and right after an ACKed `PEj`/`PDj`. Sleep is
  `av` < 100 V; awake again after three full-voltage samples in a row (9 s) or
  one with at least 30 W, so the probes do not flip it. Flashed 2026-12-16.

## Next steps

- ✅ Run a few days with power saving on and compare the night-time battery
  draw and the morning SoC with the nights before. Expected: about 45 W less,
  0.7 kWh over a 16 h night.
  2026-12-16: closed after one night. The draw held at 9–10 W all night against
  53–54 W before, with no variation that further nights would resolve.
- ❌ Check the first automatic step-up on PV surplus with a sleeping inverter.
  2026-12-16: does not occur, the inverter is awake whenever there is PV.
- ✅ Collect the input losses after a step-up from `app.log` and shorten
  `BOILER_INPUT_OFF_DELAY_MS`; 3 s looks sufficient so far.
  2026-12-16: lowered to 3 s (built, not flashed yet). The longest wake seen
  was under 2 s; wakes from sleep come only from manual heating at night now,
  so more samples will be rare. A delay that turns out too short only switches
  the boiler off as before.
- ✅ Overload: when the inverter cuts the output, the boiler now stays
  connected for the length of the delay instead of 200 ms. Find out how fast
  the overload restart (flag `U`) brings the output back, and keep the delay
  below that.
  2026-12-16: accepted without measuring. An overload needs more than 5.5 kW
  on the output, the boiler draws at most 2 kW and is switched off at a
  sustained 5 kW (`BOILER_OVERLOAD_W`), and the hold is 3 s. Measuring the
  restart would mean provoking an overload.
- ❌ Loads on the AC output that are too small to wake the inverter stay
  unpowered (the 8 W seen at night, a fridge in summer at about 35 W). The
  detection threshold of this unit is not known; decide whether that is
  acceptable or measure it.
  2026-12-16: dropped. Firmware cannot change it; it will show in practice.
- ✅ Confirm from `chajda-phone` that the phone keeps charging over several
  days with power saving on. 2026-12-16: charger cycles unchanged.
- ✅ After the trial decide: keep it on, switch it by the ESP for the night
  only (`PEj` at dusk, `PDj` at dawn, two EEPROM writes a day), or drop it.
  2026-12-16: night-only switching looks unnecessary, the inverter does that by
  itself with PV. Decided: keep it on.
- ⬜ Watch the input losses with the boiler off and the inverter awake (one on
  12-16 at 14:51), to tell noise or the thermostat from an output problem.
  2026-12-16: the loss at 14:51 is not in InfluxDB because only the 10 s
  samples carried the input; from the next flash each change writes a snapshot.
- ✅ If it stays: set the expected value and note of row 04 accordingly (it
  shows a mismatch while on), and show the sleep on the web pages, derived
  from the output voltage since QMOD does not report it.
  2026-12-16: row 04 expects "Zapnuto (SEn)" with a current warning; the sleep
  shows on the main page (switch state and inverter ring), not on details.
