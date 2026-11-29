---
id: 001
title: React to the BMS "request full charge" flag (0x35C bit 3)
type: enhancement
status: done
priority: medium
component: battery-can
created: 2026-08-30
resolved: 2026-11-29
---

# React to the BMS "request full charge" flag (0x35C bit 3)

> **Status 2026-11-29 — closed as done.** Accepted without the live test and
> the alert below; reopen if the behaviour misbehaves once the flag appears.
>
> - ✅ Control: the flag forces the boiler OFF in Auto until the BMS clears it
>   (`relay.cpp`), shown on the main page (`bblk`). Flashed and deployed
>   2026-11-29 22:42, not committed yet.
> - ❌ Test of the `fullchg` path — not exercised; closed without it. The first
>   real assertion of the flag (expected ~2026-12-15) is the test.
> - ❌ Grafana alert — not added; Grafana has no contact point configured at all.
> - ⚠️ The "Why not now" premise no longer holds: SoC has not reached 97 % since
>   **2026-11-15 17:44**, so the flag is expected around **2026-12-15** unless a
>   sunny day intervenes. Priority raised from low to medium.
>
> See [Done when](#done-when) for what closes this item.

## Summary

The Pylontech BMS can ask to be fully charged. Per the vendor specification
(`CAN-Bus-protocol-PYLON-low-voltage-V1.2-20180408.pdf`, table 5, see
[`../battery_can_spec.md`](../battery_can_spec.md)):

> **Request full charge:** Reason: when battery is not full charged for long
> time, the accumulative error of SOC calculation will be too high and may not
> able to be charged or discharged as expected capacity.
> Logic: if SOC never higher than 97 % in 30 days, will set this flag to 1. And
> when the SOC is ≥ 97 %, the flag will be 0.
> How to: we suggest inverter to charge the battery by grid when this flag is 1.

This is the only signal in the whole system that points *against* dumping PV
surplus into the boiler. Every other input — CCL, charge current, PV voltage —
is about finding surplus to burn. This one says *stop burning it and let the
battery fill*, and nothing else can say so: the console link does not carry the
flag, and SoC alone cannot distinguish "96 % today" from "never above 97 % for a
month".

The vendor's own remedy is grid charging, which this installation does not have.
Withholding the boiler dump load is the only lever available here.

## Why not now

The flag should never be set in the current operating regime:

- The battery reaches 100 % SoC essentially **every day**, which clears the flag
  (the clear condition is SoC ≥ 97 %).
- The boiler actually runs about **1 h/day** — the dump load is nowhere near
  large enough or long enough to hold SoC below 97 % for 30 consecutive days.
- Overall cottage consumption is minimal.

So the 30-day condition is not reachable today. This is parked, not dropped.

> **Status 2026-11-29 — premise expired.** The seasonal trigger below has
> arrived. Daily SoC maxima (`chajda-battery-can`, `soc`, local days):
>
> - 2026-10-25 … 10-31: 100 % every day.
> - 2026-11-01 … 11-15: 100 % on 6 of 15 days (11-04 … 11-07, 11-14, 11-15),
>   80–95 % on the rest.
> - 2026-11-16 … 11-29: **never ≥ 97 %** — 89, 78, 82, 81, 73, 89, 94, 94, 82,
>   82, 72, 50, 80, 96 % (11-29 until 22:48).
>
> Last sample ≥ 97 %: 2026-11-15 17:44 (16:44 UTC). Thirty days from there is
> **2026-12-15**; any day reaching 97 % before that restarts the count.
> `full_chg_req` has never been `true` since the field was introduced.
>
> Consequence to keep in mind: once set, the flag holds the boiler off until a
> day brings SoC to 97 %, which in mid-winter can take weeks.

**What would change that**, and should reopen it:

- A long overcast spell or a deep-winter stretch where SoC does not reach 97 %
  for weeks. This is the realistic trigger — it is seasonal, not hypothetical.
- Boiler regulation becoming more aggressive (e.g. once CCL feeds
  `autoRegulate()`), to the point where it routinely caps SoC below 97 %.
- Cottage consumption growing.

**Detection before action.** ❌ Overtaken — the control code went in first
(2026-11-29) and the alert is still missing (see [Done when](#done-when)). The flag is stored as `full_chg_req` in the
`chajda-battery-can` measurement from the moment the CAN storage work lands (see
[`../battery_can_data_spec.md`](../battery_can_data_spec.md), commit 2). That
turns "we assume it never sets" into something observed rather than believed. A
Grafana alert on `full_chg_req == true` is the cheap way to be told when this
assumption expires — worth adding with the other panels, well before any control
code.

## Expected behavior

While the BMS asserts the flag, the controller should stop competing with the
battery for PV surplus, and resume once the BMS clears it at SoC ≥ 97 %.

No extra hysteresis is needed on our side: the BMS sets at "30 days without
97 %" and clears at "≥ 97 %", which is already a wide, well-damped band.

## Proposed fix

> **Status 2026-11-29:** ❌ decided otherwise — the flag forces OFF instead of
> only blocking step-ups; see [Resolution](#resolution).

In `autoRegulate()` (`relay.cpp`), gate the two step-up paths — charge surplus
and throttled surplus — on the flag being clear. Open question whether asserting
the flag should also force the boiler down a step or straight to OFF, or merely
freeze it where it is; blocking step-ups is the minimal version and probably
enough, since the discharge rule already backs the boiler off when the panels
cannot carry it.

Constraints carried over from the CAN design:

- **Fail-open.** If `!pylontech_can_valid()`, behave exactly as today. The flag
  is an additional restriction, never a requirement — a CAN dropout must not
  turn into a boiler outage.
- Log the transition through `printInfo()` and let `influx_log_event()` capture
  the surrounding state, so the day the flag first appears is legible afterwards.

Depends on the CAN parse + store work (commits 1 and 2 of the implementation
plan in [`../battery_can_data_spec.md`](../battery_can_data_spec.md)) — the flag
has to be decoded and stored before anything can react to it.

## Resolution

**2026-11-29 — implemented and deployed** (firmware + `data/` flashed 22:42). Decided against the minimal
"block step-ups" variant: battery life outweighs hot water, so the flag forces
the boiler **OFF** and keeps it off until the BMS clears the flag at
SoC ≥ 97 %. Freezing the stage would only have delayed the same outcome by one
night (the discharge rule steps the boiler down every evening anyway).

- `autoRegulate()` (`relay.cpp`) gained a band next to the SoC floor: below
  the discharge/overload rules, above both step-up paths. Target reason
  `BMS full charge request` in the app log, `influx_log_event()` via
  `setBoilerTarget()`.
- Fail-open: the flag counts only while the 0x35C group (`requests_ts_ms`) is
  younger than `BOILER_BATT_MAX_AGE_MS`; a stale or never-seen group behaves
  as today. A wider CAN outage already stops `autoRegulate()` via
  `batteryDataFresh()`.
- Manual mode is not affected — like the SoC floor, the flag gates only
  automatic regulation; a manual target is an explicit operator decision.
- The flag transition itself was already logged (`[CAN] request flags …`,
  `pylontech_can.cpp`) and stored as `full_chg_req`.

- Web UI: the bare `/status` carries `bblk` — why Auto holds the boiler off
  (`"fullchg"`, `"soc"` for the SoC floor, `""` otherwise; from
  `getBoilerAutoBlock()`), plus `bms` moved up from `?full=1`. The main page
  shows it in the target-temperature section instead of "žádá teplo":
  "blokováno – baterie žádá plné nabití" / "blokováno – nízké nabití baterie".
  The SoC floor block was invisible on the page before, too.

Deployment check 2026-11-29 22:43: clean boot, `/status` carries
`"bblk":"","bms":80` (SoC 85 %, flag clear), inverter task stack free 3828 B
(unchanged from the previous build). The `fullchg` path itself cannot be
exercised on demand — it will first show the day the BMS sets the flag.

## Done when

- ✅ Control implemented and deployed (see above).
- ❌ **The `fullchg` path is exercised once** without waiting for the BMS.
  _2026-11-29: dropped when closing — the first real flag will show it._
  Proposed: a temporary, self-expiring `/cmd` that simulates the flag inside
  `relay.cpp` only, so InfluxDB keeps no fake `full_chg_req = true`. Check the
  page state and, in daylight with the boiler heating, the target going OFF with
  reason `BMS full charge request`. Remove the command afterwards (as with
  [`_003`](_003-remove-debug-cmds-serial-links-can-bus-reset.md)).
- ❌ **Grafana alert on `full_chg_req == true`.**
  _2026-11-29: dropped when closing — no notification channel exists._ Checked 2026-11-29: no alert
  rules, no contact points, the notification policy points at `"empty"`. The
  notification channel has to be chosen first; the query is the one already in
  the "BMS flagy / ochrany / CAN link" panel.
- ✅ Commit the change (together with closing this item).
