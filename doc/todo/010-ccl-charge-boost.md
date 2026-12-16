---
id: 010
title: Raise the inverter charge limit while the BMS allows it (CCL charge boost)
type: enhancement
status: in-progress
priority: medium
component: inverter
created: 2026-11-28
---

# Raise the inverter charge limit while the BMS allows it (CCL charge boost)

> **Status 2026-11-29** — Parts A and B are committed (`5d1be6c`, stack fix
> `d295070`) and running on the device since 2026-11-29 00:07 (firmware and
> `data/` web files). The
> boost runs in `shadow`: it logs what it would write and writes nothing.
>
> - ✅ Part A — write governor, SoC guard and `/inv_set` routed through it
> - ✅ Part B — boost state machine, settings page, `/status`, InfluxDB
> - ✅ Grafana dashboard (version 46, 2026-11-28): panel "Zápisy nastavení do
>   měniče (EEPROM)" with a line at 6 a day; boost active / boost fault /
>   inverter EEPROM fault added to the controller state timeline.
> - ⏳ Rollout step 1 (Part A alone, boost off): first boot clean, first
>   `QPIRI` and `QPIWS` read at 60 s (`eeprom_fault` false), phase `rest`,
>   counters 0, new fields arriving in InfluxDB. Still to watch: the counters
>   against the SoC guard's next writes.
> - ✅ Stack regression found on that first boot: the inverter task's headroom
>   at the first `QPIRI` fell from 3676 to 2708 B, because the compiler now
>   inlined `parse_qpigs_payload()` into the task frame. Fixed in `d295070`
>   (`noinline`, task frame 1408 → 288 B), flashed 2026-11-29 00:07: headroom
>   3824 B.
> - ⬜ Grafana alerts on `eeprom_writes_today` and `eeprom_fault`: Grafana has no
>   alert rules and no contact point yet, so there is nowhere to send them.
> - ⏳ Rollout step 2: `shadow` switched on 2026-11-29 00:09 (boost 40 A,
>   inverter at rest). Collect the "would write" lines over a few sunny days.
>   - 2026-11-29 (sunny): no raise, 0 writes. The night only took the battery
>     from 70 to 61 %, so the SoC ≤ 60 % condition never held. Charging sat at
>     the 20 A limit 09:18–10:03 (SoC 65 → 80 %), 15 min of it with CCL ≥ 40 A;
>     95 % was reached at 11:07 anyway.
>   - 2026-12-16, 18 days of shadow (`app.log` from 12-02, InfluxDB from 11-29):
>     two would-be raises, i.e. 4 writes, as the replay predicted (2 in 41
>     days). 11-30 … 12-07 the SoC never fell to 60 %, 12-08 … 12-10, 12-13 and
>     12-15 were overcast with no pinning, on 12-12 the pinning never held for
>     5 min.
>     - 12-14, as designed: raise 11:41 at SoC 44 %, CCL 50 A; lower 13:37 at
>       SoC 70 % (CCL 30 A). Of the 116 boosted minutes only 23 were pinned at
>       20 A, so at most ~0.4 kWh gained (20 A × 52 V × 23 min).
>     - 12-11, wasted: raise 14:59 at SoC 41 %, CCL 40 A, with five pinned
>       minutes just before sunset; from 15:05 the PV was gone (1 pinned minute
>       in the boost). Lowered 16:29 at SoC 40 %, when the battery cooled below
>       10 °C and CCL fell to 30 A. Two writes for nothing, and it breaks the
>       "overnight CCL only rises" assumption: CCL falls with temperature.
>   - The battery has been below 10 °C since 12-01 (8.7–9.3 °C at night since
>     12-08) and warms above 10 °C only while it charges. Below 10 °C the CCL
>     staircase sits about one step lower (see "Cold" below), so CCL ≥ 40 A
>     holds only at SoC < 40 %, and the 10 °C boundary makes CCL flip between
>     the two staircases during a charge.
>   - Write counter: the 2 writes of 11-29 23:19 and 11-30 12:25 are the manual
>     bulk changes 52.5 → 52.6 → 52.8 V; 12-15 adds 3 manual `PEJ`/`PEj` (013,
>     2 NAK, 1 ACK), total 5. The SoC guard has not written: it never armed
>     (lowest SoC 19 % on 12-12), so step 1 is still not checked against it.
> - ⬜ Rollout step 3
>
> Where the code differs from the text below is marked ✅/❌ at each item.

## Summary

The inverter charges with a fixed 20 A (program 02, `MCHGC`). In winter the sun
is up for a few hours and the battery starts the day nearly empty, so the 20 A
limit throws PV away exactly when it is scarce, while the BMS would accept
40–60 A (CCL, CAN `0x351`).

The ESP should raise the limit while the battery is low and the BMS allows it,
and put it back before the BMS wants less.

**The overriding constraint is the inverter's EEPROM.** Every `MCHGC` is a
settings write, the unit is a cheap one and nothing is known about its
endurance. The design below is built around write count first and charge yield
second: two writes per boost — one up, one down, however many days the battery
stays low in between — none otherwise, and hard limits that hold even when the
logic above them is wrong.

## Observed behavior

From `chajda-battery-can` / `chajda-inverter`, 2026-10-19 … 2026-11-28
(battery 10.8–17.2 °C throughout, no alarm or protection flag):

- **CCL is a staircase over SoC**, in 10 A steps:

  | SoC | CCL |
  | --- | --- |
  | < 30 % | 60 A |
  | 30–69 % | 40–60 A (mostly 50) |
  | 70–79 % | 30 A |
  | 80–89 % | 20 A |
  | 90–99 % | 10 A |
  | 100 % | 0 A, charge-enable flag cleared |

  It steps back up with hysteresis on discharge. It is not a pure function of
  SoC below 70 %, and it can dither: 59 flips between 40 and 50 A in 25 minutes
  on 2026-11-27 (SoC 46 %, 11.0 °C, battery idle).
- **CCL is advisory.** The inverter does not see it (the ESP is the only other
  node on the bus) and the battery does not enforce it: with CCL 10 A up to
  19 A flowed, 87 minutes over the month, with no BMS reaction. The BMS only
  disconnects on a protection (manual: > 90 A, > 54 V, cell high voltage,
  charging outside 0–50 °C).
- **The 0 A at full charge is the inverter's doing**: it reaches bulk 52.5 V,
  the current tapers, it drops to float 51.5 V below the battery voltage. With
  CCL 0 a trickle of 0.1–3 A still flows, so the charge FET stays closed.
- **Cost of the 20 A limit**: 561 minutes pinned at the limit since 2026-10-28,
  281 of them with CCL ≥ 30 A. On 2026-11-28 the battery sat at the limit for
  125 minutes with CCL 50–60 A; PV was held at ~1.1 kW where the array delivers
  2.5–3 kW at noon on a clear day, and the day ended at 80 % from 13 %.
- The 20 A setting reads ~18.7 A on the BMS.
- `QMCHGCR` offers 10–110 A in 10 A steps, the same grid as CCL.

`doc/battery_can_spec.md` ("Explicitly out of scope for now") parked this on
the assumption that the BMS protects itself with its FETs. For current it does
not, short of the 90 A protection.

## Why a fixed higher value is not the answer

A fixed 60 A is effectively "no limit" for this array (~3.2 kW peak). Above
70 % SoC it pushes several times what the BMS asks for until the inverter's
voltage ceiling tapers it, and it ignores the cold derating the datasheet
announces outside 10–40 °C cell temperature. A BMS protection trip on an
unattended off-grid system is a blackout until somebody drives there.

A fixed **30 A** is the zero-write baseline this item has to beat: within CCL
up to 80 % SoC, and above that the excess is in the range the current 20 A
setting has run at for a month (2× at 90–99 %). The boost adds 10–20 A over
that while SoC < 70 %, roughly 0.5–1 kWh on a day like 2026-11-28.

## Proposed fix

### Part A — one governor for every settings write

Today three paths write inverter settings, each on its own: the SoC guard
(`soc_guard.cpp`, `PSDV`), the settings page (`/inv_set`) and, with this item,
the boost. None of them is counted. The SoC guard rewrites on a mismatch "once
per config interval", which is unbounded: a setting the inverter keeps
reverting costs 288 writes a day.

Add `inverter_write_setting(cmd, source)` to `inverter_comm` and route all
three through it; nothing else may send a set command.

✅ 2026-11-28: done. `inverter_query_raw()` now refuses anything that is not a
`Q…` query, so the governor cannot be bypassed.

- **Counts every command that was sent**, ACK or not — whether a NAK touched
  the EEPROM is unknown, so it counts. Lifetime total and per-day count
  (keyed by date) live in NVS; one NVS write per inverter write is nothing for
  the wear-levelled ESP flash.
- **Daily caps for automation**: boost 4, SoC guard 4. Manual writes from the
  settings page are counted and capped much higher (a person, not a loop).
  A refused write is logged once per day, not per attempt.
  ✅ Manual cap is 30 a day. The log line repeats once after a reboot.
- **The budget survives a reboot.** The ESP restarts every night and can
  restart in a loop; a RAM counter would hand a looping firmware a fresh
  budget each time. No valid wall-clock time means no automatic write.
- **Minimum spacing** between automatic writes (60 s). The inverter also needs
  a moment after a write before it answers `QPIRI` again (seen in 007).
- **Telemetry**: `eeprom_writes_total` and `eeprom_writes_today` in
  `chajda-inverter-config`, plus a Grafana alert above ~6 a day. Also store
  the `QPIWS` "EEPROM fault" warning bit and alert on it.
  ✅ Fields are written (`eeprom_fault` too; `QPIWS` is polled with `QPIRI`,
  every 5 minutes), and every write logs one `[INV] setting write …` line with
  the counts. ✅ Dashboard panel with a threshold line at 6. ⬜ The Grafana
  alerts are not set up: no contact point exists.

### Part B — the boost: two states, at most one raise a day

Two values only: **rest** (20 A, what the inverter holds today) and **boost**
(default 40 A — the lowest CCL seen below 70 % SoC, so the dither between 40
and 50 A cannot end a boost). No intermediate steps: 30 A in the 70–79 % band
would gain about ten minutes of sun for one more write.

```
REST ──raise──▶ BOOST ──lower──▶ REST (no raise again today)
```

**Raise** (`MCHGC040`) when all of this has held for 5 minutes without a break:

- CCL ≥ boost, charge enabled, no alarm or protection, CAN data fresh;
- SoC ≤ 60 % — enough room below the 70 % step to be worth two writes;
- battery current pinned at the rest limit (≥ 17.5 A) — the sun is there and
  the limit is what holds it back;
- `QPIRI` (read fresh, just before the write) shows the rest value;
- at least two writes left in today's budget, so the way back is always paid
  for; not within 10 minutes of boot; no raise yet today.

**Lower** (`MCHGC020`) on the first of:

- CCL < boost for 60 s (the 70 % step, or a cold derating);
- charge-enable cleared, or any alarm or protection — at once;
- CAN data stale for 5 minutes.

**No return at dusk.** A day that ends below 70 % starts the next one no
fuller, so lowering in the evening only buys a second raise in the morning —
two writes a day through an overcast spell instead of two for the whole spell.
Overnight SoC only falls and CCL only rises, so the boost value stays within
CCL; the 70 % step lowers it whenever it comes, on whatever day.

The price: an ESP that dies during a boost leaves the inverter at the boost
value until somebody gets there. A dusk return would only have covered the
nights, not a failure at noon. Above 70 % that is 1.3–4× CCL until the
inverter's 52.5 V ceiling tapers it — worse than today's 20 A, well short of a
fixed 60 A. Accepted.

After lowering, no second raise until the next day. A raise needs SoC ≤ 60 %
and the lowering comes at 70 %, so a second cycle needs the battery to give
back a tenth of its capacity first; the one-raise-a-day rule and the budget
sit on top of that.

✅ 2026-11-28: implemented as `src/charge_boost.cpp`. Details that go beyond
the text above:

- The day of the last raise *or* lowering is stored in NVS; no raise on that
  day. Choosing a mode on the settings page clears it.
- The phase (rest / boosted / foreign value) is derived from `QPIRI` on every
  tick and never stored, so there is no remembered state to drift.
- A raise is also held back while the inverter reports an EEPROM fault.
- A failed `QPIRI` read or a refused write is retried after 30 s, not on the
  next tick.

Further rules:

- **Never fight a foreign value.** At boot the state comes from `QPIRI`: rest
  value → REST, boost value → BOOST (supervise, write nothing), anything else
  → passive until it reads the rest value again. A value set by hand on the
  settings page is left alone.
- **Never write a value the inverter already holds**, and only values from the
  `QMCHGCR` list.
- **Verify by a fresh `QPIRI`** a few seconds after the write. On a mismatch:
  one retry, then latch a fault that switches the boost off. The latch is
  stored in NVS and cleared only from the settings page — a nightly reboot
  must not re-arm it.
- **Low current never lowers.** The boiler taking the surplus, or a cloud,
  changes nothing; that keeps the boost from interacting with `autoRegulate()`.
  With the default boiler floor of 70 % the two do not overlap at all.
- **Switch on the settings page**, off by default, persisted: `off` / `shadow`
  / `on`, and the boost value (30–60 A). `shadow` runs the whole state machine
  and logs "would write" without writing.
- `influx_log_event()` on every transition; state and the last write result in
  `/status`.
  ✅ State is in `/status?full=1` (`chbm`, `chba`, `chbp`, `chbf`, `chbv`,
  `ewt`, `ewd`, `eef`) and in the new `chajda-charge-boost` measurement.
  ❌ The last write result is not in `/status`; it is in `app.log`, and a
  failed read-back shows as the fault latch.

### Expected write count

Replayed on the 41 recorded days (`SoC ≤ 60 %`, pinned for 5 min): a raise on
2 days (11-21, 11-28), i.e. **4 writes**. Loosening to `SoC ≤ 69 %` gives 6
days, 12 writes. Mirroring every CCL step would have been 218 writes, 59 of
them on the dither day.

A boost that spans several days still costs two. Summer adds nothing: the
battery does not go below ~77 % overnight. A year is
on the order of a few dozen writes. The hard ceiling from Part A is 4 a day,
reachable only with a bug, and the alert fires long before that matters.

### Rollout

1. Part A alone, boost off. Check the counters against the SoC guard's writes.
2. Boost in `shadow` for two weeks or a few sunny days; compare the "would
   write" lines with the replay above.
3. `on`. Watch the first boost end to end: raise, the 70 % step, verify reads.

### Verification so far

Host build of the real sources against a fake inverter and BMS (not kept in
the repo), 2026-11-28:

- `charge_boost.cpp`, 20 scenarios: raise and lowering, a boost held over
  three nights, CCL dither, a current dip, each raise condition alone, a
  foreign value, a hand edit between read and write, an inverter that ignores
  the write (two writes, then the fault latch), stale BMS data, shadow mode
  (no write, no read), a spent budget, the boot hold-off, switching off during
  a boost, a dead `QPIRI`, and a reboot during a boost.
- The governor section of `inverter_comm.cpp`: caps per source, spacing, a NAK
  and a dead link both counted, counts surviving a reboot, no clock, a clock
  jumping back, the next day.

Not verified: anything on the real inverter — that `MCHGC040` is accepted, how
long it takes to show in `QPIRI`, and the `QPIWS` poll in the inverter task.

✅ 2026-11-29: the `QPIWS` poll works on the device (a17 read as clear). The
other two wait for the first real boost.

## Open questions

- **Cold.** CCL below 10 °C has not been observed yet (the battery is at
  11–13 °C now). The design trusts CCL and adds no temperature rule of its
  own; revisit once January data exists.
  2026-12-16: observed from 12-01 on (InfluxDB, 11-29 … 12-16, 1-min means).
  CCL by SoC band, battery < 10 °C vs ≥ 10 °C:

  | SoC | < 10 °C | ≥ 10 °C |
  | --- | --- | --- |
  | 10–29 % | 50 A | 60 A |
  | 30–39 % | 40 A | 40–50 A |
  | 40–59 % | 30 A | 40–50 A |
  | 60–79 % | 20 A | 20–50 A |
  | 80–99 % | 10 A | 10–20 A |

  Trusting CCL still holds (the boost lowers when CCL drops), but a boost value
  of 40 A only fits SoC 20–39 % in the cold, and 50 A only < 30 %.
- **Boost value 40 or 50 A.** 50 A takes more of a clear noon but ends on the
  40/50 dither or a mild derating. Decide from shadow-mode data.
- **Does `MCHGC` with an unchanged value, or a NAK, write the EEPROM?** Cannot
  be found out remotely. The design assumes yes for both.
- Whether the 90–99 % band should go down to 10 A to match CCL. It costs two
  writes on every day the battery fills (most of the year) for an excess that
  has caused nothing so far. Proposed: no.

## Resolution

_Not resolved yet._
