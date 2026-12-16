---
id: 012
title: Review findings in the charge boost, the write budget and the cell reader
type: task
status: open
priority: high
component: inverter, battery-console
created: 2026-12-02
---

> **Status 2026-12-03:** R5 fixed for `float` (011, item 5); the rest open.
>
> **Status 2026-12-02:** nothing decided or fixed yet; every finding is ⬜ open.
> The findings were read against the code at `02d1d8d`, not reproduced on the
> hardware. Markers: ✅ done · ⏳ in progress · ⬜ open · ❌ decided otherwise.

## Summary

Code review of `7ad086a..02d1d8d` (19 commits: configurable boiler SoC floor
009, CCL charge boost and write budget 010, per-cell reader 011). Six findings
change behaviour, three are minor. Each one is to be decided separately; this
file records the finding, the scenario and a proposed fix.

What is deployed matters for the order:

- The charge boost runs in `shadow` (010), so R1, R7 and R8 bite only once it
  is switched to `on`. Fix or decide them before that rollout step.
- The cell reader is not flashed (011). R3 and R5 should be settled before it
  is, otherwise the first real event is not recorded.
- R2, R4 and R6 concern the write budget, which the SoC guard already uses on
  the running firmware.

R1, R2 and R8 share one cause (the hand-back write done inside the HTTP
handler, once, under the automation spacing) and can be solved by one change:
move the hand-back into the tick, retry it there, exempt it from the spacing.

## Findings

### ⬜ R1 — Switching the boost off can leave the inverter at the boost current

`src/charge_boost.cpp:274`, `charge_boost_set_mode()`.

The hand-back write (`MCHGC020`) is sent only when `inverter_refresh_config()`
succeeds and QPIRI shows the boost value. When the read fails, nothing is
written and nothing is logged; the mode is still changed and persisted, and
the UI gets "Charge boost off".

Scenario: mode `on`, inverter at 40 A. The user selects off; the QPIRI read
times out or fails CRC. The inverter keeps 40 A with nobody left to lower it
when CCL drops.

Proposed fix: at least a warning when the read fails; better an error to the
UI, or a fallback to the cached QPIRI value. See the shared fix above.

### ⬜ R2 — Switching the SoC guard off while armed can leave the cut-off at 48 V

`src/soc_guard.cpp:75`, with `write_lvd()` at `src/soc_guard.cpp:29` and the
spacing check at `src/inverter_comm.cpp:652`.

The hand-back goes out as `INV_WRITE_SOC_GUARD`, so it is refused within
`INVERTER_AUTO_WRITE_SPACING_MS` (60 s) of any other settings write. That
refusal is not logged ("passes by itself"), `write_lvd()` returns `false`
without a line, and the tick does not retry because the guard is now off. The
comment in `write_lvd()` says the write budget logs a refusal itself, which
does not hold for the spacing.

The boost hand-back (`src/charge_boost.cpp:278`, `INV_WRITE_BOOST`) has the
same problem; there the refusal reaches `app.log` as "not confirmed" while the
UI reports success.

Scenario: the guard arms at 15 % (`PSDV48.0`). Within a minute the user
switches the guard off, or does so right after saving a setting through
`/inv_set`. Program 29 stays at 48 V until somebody edits it by hand.

Proposed fix: send switch-off hand-backs exempt from the spacing (as
`INV_WRITE_MANUAL` or with a flag) and report a refusal to the caller and UI.

### ⬜ R3 — The cell reader rejects the frames it exists to capture

`src/battery_cells.cpp:205`, `CELLS_MEDIAN_DEV_MV` at `:41`.

`read_frame()` drops any frame with a cell more than 60 mV from the frame
median. The limit comes from clean frames of a balanced pack (no cell beyond
30 mV, lifetime max diff 26 mV), but the `alarm` and `low` reads fire exactly
when one cell runs away or sags.

Scenario: cell over-voltage alarm, one cell at 3.62 V, the rest near 3.45 V.
All 8 attempts fail the median test, the log says "0 of 8 frames valid", and
no `chajda-battery-cells` point exists for the event.

Proposed fix: drop the median test, or widen it to a physical plausibility
bound. Noise is already covered by the two-frame agreement and the
2500–3800 mV range.

### ⬜ R4 — Protective writes are blocked while the clock is not set

`src/inverter_comm.cpp:648`.

Every automation source is refused with "clock not set" while
`localDateKey()` is 0. That covers lowering the boost to the rest value and
arming the SoC guard at 15 %. Before `5d1be6c` the guard wrote `PSDV` without
consulting the clock.

Scenario: cold boot during a boost with the uplink down, NTP never syncs. CCL
drops below the boost value and `MCHGC020` is refused every 30 s; likewise the
guard cannot raise the cut-off.

**Open question:** was "no clock, no automatic write" meant for these two
directions as well? If not, let lowering and arming through without a date
(counted against an undated bucket).

### ⏳ R5 — The daily `float` read is lost when the current is 3 A or more

2026-12-03: fixed for `float` with the new `full` read (011, item 5): both stay
due until a read succeeds, retried every 5 min, given up after 1 h. `alarm`
is still spent before the read.

`src/battery_cells.cpp:400`, `pick_reason()`.

`float_due` is cleared before `CELLS_FLOAT_MAX_A` is tested and never set
again. The same one-shot consumption applies when the read fails or a telnet
client aborts it (the `alarm` and `float` triggers are spent before the read).

Scenario: 15 minutes after the top window closes the boiler runs on PV surplus
and the battery buffers 4–7 A. The day has no float snapshot of the re-based
per-cell SoC counters.

Proposed fix: keep `float_due` set and retry for a bounded period until the
current is low and a read succeeds.

### ⬜ R6 — One wrong future date locks the write budget for good

`src/inverter_comm.cpp:614`, `write_stats_roll()`.

The roll only moves forward and the day is persisted in NVS. A single write
made while the clock shows a future date stores that day; after the clock is
corrected the counts never reset.

Scenario: a faulty SNTP answer sets the year to 2036 for a moment and a
settings write happens. Counts then accumulate against that day; once the
caps are reached every write is refused as "daily limit reached" until NVS is
erased.

Proposed fix: also roll when the stored day is implausibly far ahead of
today, e.g. more than one day.

### ⬜ R7 — The read-back retry can log a warning every second (minor)

`src/charge_boost.cpp:140`, `verify_tick()`.

"writing once more" is printed before `write_limit()`. When that write is
refused (spacing after another source's write, or the counter store failing)
the state does not change and the 1 s tick prints it again: about 50 lines
for one spacing window, without end on a persistent NVS failure.

Proposed fix: log only when the retry was sent, or rate-limit the line.

### ⬜ R8 — `set_charge_boost_mode` blocks the main loop (minor)

`src/esp_webserver.cpp:348`.

`charge_boost_set_mode()` does a synchronous QPIRI read and then a settings
write, each up to 1 s plus the wait for the serial mutex. `CLAUDE.md` asks for
short, non-blocking HTTP handlers.

Proposed fix: set a flag in the handler and let `charge_boost_tick()` do the
read and the hand-back. See the shared fix above.

### ⬜ R9 — Comment left where a constant used to be (minor)

`src/relay.cpp:57`.

"The battery SoC floor is configurable (boilerMinSoc, see
setBoilerMinSoc())" sits where `BOILER_RAISE_MIN_SOC` was. `CLAUDE.md`: no
comment at the place code was moved from. The variable's own comment already
documents it.

Proposed fix: delete the sentence.
