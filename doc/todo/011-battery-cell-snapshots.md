---
id: 011
title: Record per-cell voltages at the moments they diverge
type: enhancement
status: in-progress
priority: medium
component: battery-console
created: 2026-12-01
---

## Summary

The CAN link carries pack values only. Per-cell voltages, per-cell SoC counters
and the balancing flag exist only on the console (`bat`), and nobody reads them
unless a person opens the telnet bridge at the right minute. Cell imbalance
develops over weeks and is visible for a few minutes a day, so it goes unseen.

Wanted: the firmware reads `bat` itself at the few moments when the cells
differ, stores the result in InfluxDB (`chajda-battery-cells`) and writes one
summary line per charge into `app.log`. A handful of reads a day, not a
polling link.

## Observed behavior

Console captures over the telnet bridge on 2026-11-30 and 2026-12-01 (`pwr` +
`bat` every 2 min, 08:30–14:30; not in the repo).

**Cells are indistinguishable except on the upper knee.** At rest and on the
plateau all 15 cells sit within 1–3 mV. The spread opens only above about
3.45 V/cell and keeps growing as the charge current tapers:

| Moment | Pack (BMS) | Current | Max cell | Min cell | Spread |
|---|---|---|---|---|---|
| 11-29 23:09, rest | 49.74 V | −1.2 A | 3316 mV | 3315 mV | 1 mV |
| 11-30 11:30 | 51.86 V | 11.3 A | 3462 mV (#12) | 3454 mV (#2) | 8 mV |
| 11-30 11:38, top | 52.22 V | 3.9 A | 3485 mV (#0) | 3475 mV (#10) | 10 mV |
| 12-01 10:44 | 51.80 V | 11.6 A | 3458 mV (#12) | 3451 mV (#2) | 7 mV |
| 12-01 10:52, top | 52.51 V | 3.5 A | 3505 mV (#0) | 3491 mV (#11) | 14 mV |

**Pack SoC is the lowest per-cell counter, and the counters are re-based after
the inverter drops to float.** Cells 10 and 11 trail the rest on the knee by
6–11 mV, and their counters end lower:

| Day | Bulk setting | Float at | Counters afterwards | Settled by |
|---|---|---|---|---|
| 11-30 | 52.6 V | 11:40 | 13 cells 100 %, cells 10/11 96 % → pack 96 % | 11:50 |
| 12-01 | 52.8 V | 10:53 | 13 cells 100 %, cells 10/11 99 % → pack 99 % | 10:58 |

`BAL` was `N` on every cell in every read. Console `stat` on 12-01: SOH 100,
27 cycles, lifetime `Max Charge Volt Diff` 26 mV.

**The console link is noisy.** Of 338 `bat` responses, 240 (71 %) were clean;
the rest had at least one damaged row (stray bytes such as `\x00`, `` ` ``,
`!`, duplicated or dropped fragments) — 2.1–2.8 % of all rows. No clean frame
had a cell more than 30 mV from the frame median. The pack current printed on
each row can differ by 1 mA between rows of one response, so it is not a
strict equality check.

The window above 51.8 V lasted 9–11 minutes on both days.

**12-02, first day of the reader on the device: 100 % came an hour after
float.** The pack crossed 51.8 V at 11:02:55 and the inverter dropped to float
at 52.01 V at 11:03:37, so the `top` window lasted about 45 s and held one
read (8 mV spread at 51.87 V). That read needed all 8 attempts on a voltage
that was rising by 4 mV in 10 s. The `float` read at 11:23 found the counters
only partly re-based:

| Time | Pack SoC (CAN) | Counters (console) |
|---|---|---|
| 11:23 | 90 % | SoC 90–95 %, 89.8–95.0 Ah, lowest #2, 13 cells below the max |
| 11:50 | 93 % | — |
| 12:22 | 96 % | — |
| 12:24 | 100 % | — (no read) |

So the counters do not always settle within 5 min of float: on 12-02 they
crept up on float at < 1 A for 80 minutes and the pack reached 100 % only
then. A read at a fixed delay after the window misses that; a read on the
SoC reaching 100 % does not.

**12-03: the reads on the upper part of the knee failed.** Window 11:42–11:48,
float at 52.51 V. Stored: `top` at 51.83 V (7 attempts) and 51.94 V, `float`
at 12:10 (SoC 99–100 %, #10 #11 lagging, as on 12-01). The read at 11:45
(pack 52.37–52.42 V) failed with 3 of 8 frames valid and none agreeing, and
the one at ~11:47 (52.47 V) failed too (`2 cell reads failed on 2026-12-03`
at midnight), so the part of the knee
with the largest spread is missing. The pack SoC was rising 91 → 92 % then.

That night (23:45, at rest) 20 `bat` over telnet, checked with the firmware
rules: 14 valid (70 %), and every pair of valid frames agreed — voltages
within 1 mV, SoC equal, coulomb within 11 mAh. The link damages whole frames
but does not leave substituted digits in valid ones, so the disagreement on
the knee was in the values themselves. Candidates:

- Counters re-based during the read: on the knee they move cell by cell
  (the 11:43:37 point has 3 cells at 91 % and 12 at 90 %), and a 1 % step is
  ~1 Ah, while consensus demanded equal SoC and coulomb within 100 mAh.
- Cell voltages moving under charge current by more than 3 mV between
  frames. The pack rise alone is too slow for it: 52.39 → 52.42 V in 33 s is
  2 mV per cell over the whole sequence. Both 12-02 and 12-03 first reads
  needed 7–8 attempts with all counters equal, where a quiet pack needs ~3.

The old failure warning did not say which of these it was; it does now
(item 6).

## Expected behavior

### When to read

All triggers come from the CAN snapshot (`pylontech_can_get()`), and none fires
while `pylontech_can_valid()` is false.

| Reason | Trigger | Cadence | What it shows |
|---|---|---|---|
| `top` | pack ≥ 51.8 V and charging; the window closes after 5 min below 51.6 V | every 2 min while the trigger holds, at most 30 reads a day | spread on the knee, which cells lead and trail |
| `float` | 15 min after a `top` window closes, once the pack sits on float (\|current\| < 3 A, ≥ 51.0 V) | once per window, retried for up to 1 h | which counters reached 100 % |
| `full` | pack SoC reaches 100 % from below, \|current\| < 3 A | once a day, retried for up to 1 h | the counters right after the last ones were re-based |
| `low` | SoC ≤ 25 % and discharging | every 15 min, at most 20 reads a day | a cell with less capacity falls first |
| `alarm` | `protection` or `alarm` changes to a new non-zero value | once per change, at most 10 reads a day | the cells at the moment the BMS complained |

The `top` window only decides when the summary line is written and when the
`float` read is due; reads inside it need the trigger itself. Otherwise the
2–3 reads while the window closes would be taken on float and stored as `top`.
The `float` read waits until the pack sits on float: a window also closes when
a cloud and a load pull the pack down, and the counters are not re-based then.
It and the `full` read stay due until a read succeeds (a failed or aborted one
is retried after 5 min) and are given up, with one `app.log` line, an hour
after they became due. The pack SoC is the lowest per-cell counter, so 100 %
means every counter was re-based; a boot at 100 % does not count, the rise was
not seen.

51.8 V is 3.453 V/cell, where the spread starts to open; float holds the pack at
51.2–51.4 V on the BMS, so the window does not stay open all afternoon. Every
`top` read is stored, not just the peak: the spread depends on how high the
voltage got that day, and days are comparable only at the same pack voltage.

No reads at rest or on the plateau — there is nothing to see there.

### What is stored

InfluxDB measurement `chajda-battery-cells`, one point per successful read,
timestamped at the read, queued for the next flush the way
`influx_log_event()` queues its snapshots:

| Key | Kind | Meaning |
|---|---|---|
| `reason` | tag | `top`, `float`, `low`, `alarm` |
| `c00_mv` … `c14_mv` | int | cell voltages |
| `v_max_mv`, `v_min_mv`, `spread_mv` | int | extremes and their difference |
| `max_id`, `min_id` | int | cell index of each extreme |
| `pack_v` | float | sum of the cells |
| `current_a` | float | pack current from the console |
| `soc_min`, `soc_max`, `soc_min_id` | int | per-cell SoC counters |
| `soc_lag_cnt` | int | cells below `soc_max` |
| `mah_min`, `mah_max`, `mah_min_id` | int | per-cell coulomb counters (`Coulomb` column, mAh) |
| `bal_mask` | int | bit *n* set while cell *n* balances |

`reason` would be the first tag in this bucket; it is a tag so that Grafana can
filter `top` from `float` without pivoting, and it has five values.

`app.log`, one line per event, nothing per read:

```
[CELLS] at top: 52.51 V 3.5 A, max 3505 mV (#0), min 3491 mV (#11), spread 14 mV, bal 0x0
[CELLS] after float: SoC 99-100 %, counters 98.7-99.8 Ah, lagging #10 #11
[CELLS] at full SoC: SoC 100-100 %, counters 99.9-100.0 Ah, lagging none
[CELLS] at low SoC 21 % (03:42): min 3098 mV (#7), spread 41 mV
[CELLS] on alarm 0x0004/0x0000: max 3642 mV (#3), min 3570 mV (#9), spread 72 mV
```

The `top` line is written when the window closes and reports the read with the
highest pack voltage. The `low` line is written when SoC rises above 25 % again
and reports the last read of the episode with its time. The first five failed
reads of a day log a warning each, with how the last pair of valid frames
differed; a day with more failures logs the total once after midnight
(`7 cell reads failed on 2026-12-01`).

```
[CELLS] top read failed: 3 of 8 frames valid, none agreed; last pair: shift +2 mV, #5 off by 6 mV, SoC differs on 1 cells (max 1 %), coulomb up to 1012 mAh, BAL same
```

### Reading the console

- **One owner of the UART.** `battery_telnet.cpp` owns `Serial2`; the reader is
  called from the idle branch of `telnet_task` (the 100 ms wait for a client),
  so no lock is needed. No reads happen during a telnet session, and a client
  that connects during a read sequence is served after the current attempt —
  the sequence is abandoned. A `float` or `full` read abandoned this way is
  retried after 5 min; a `top`, `low` or `alarm` read is not.
- **One attempt:** discard pending input, send `bat\r`, read lines until
  `Command completed` or 5 s. Do not rely on the echoed command. A row is valid
  with 12 tokens, index 0–14, voltage 2500–3800 mV, SoC `0`–`100` followed by
  `%`, `mAH` in place and `BAL` being `Y` or `N`. A frame is valid with exactly
  15 valid rows, each index once, and every cell within 60 mV of the frame
  median.
- **Consensus:** a read succeeds when two valid frames from the same sequence
  agree; the later one is stored. Voltages: the median of the per-cell
  differences is the common shift (the whole pack moving under charge current),
  at most 20 mV, and every cell within 3 mV of it. SoC within 1 % and coulomb
  within 1100 mAh per cell, room for one re-based step; `BAL` equal. (Until
  2026-12-03: 3 mV absolute, equal SoC, coulomb within 100 mAh; see item 6.) A substituted digit
  in `82%` passes row validation just like one in the voltage, and `soc_min` is
  what the `float` read is for. Up to 8 attempts,
  2 s apart. Row validation catches inserted garbage but not a substituted
  digit, and a wrong last digit is the size of the effect being measured. With
  the row rules above, 192 of 298 captured responses (64 %) are valid frames;
  at that rate two of eight succeed 99.6 % of the time.
- A line holding any byte outside 0x20–0x7E is damaged as a whole. Parsed as a
  C string, a stray `\x00` would otherwise cut the row short silently.
- The response is about 1.9 kB. Parse line by line into a fixed
  `uint16_t[15]` and a ≤ 160-byte line buffer, both static — the telnet task
  stack is small (see the plan below).

## Proposed fix

1. `battery_cells.cpp` / `.h`: the trigger state machine, the `bat` parser and
   the consensus loop, working on a `Stream&`; thresholds as named constants.
   The line reader of the retired poller is in git history (removed in
   `9d62003`) and can be reused.
2. `battery_telnet.cpp`: call the reader from the idle branch of `telnet_task`.
3. `influx.cpp`: a function that appends a `chajda-battery-cells` line to
   `pendingEvents` under `eventMutex`.
4. Grafana (`grafana/`): a panel with `spread_mv` for `reason = top` against
   `pack_v`, and the `float` counters.
5. Docs: move the per-cell part of `pylontech_comm_spec.md` out of "retired",
   and add the measurement to `battery_can_data_spec.md`.

Verification on the device:

- A `top` window produces 4–6 points; the values match a manual `bat` over
  telnet taken right after the window.
- The `float` point shows the counters after they settle.
- On a day the pack SoC reaches 100 %, one `full` point with the counters at
  100 %.
- A telnet session opened in the window suppresses the reads and still works;
  reads resume in the next window.
- `uxTaskGetStackHighWaterMark` of `battery_telnet` after a full read sequence
  stays above 1 kB; raise the stack otherwise (see the regression in 010).
- With the console cable unplugged or silent: no points, one warning a day, no
  effect on CAN, boiler or inverter tasks.

Open questions:

- Whether the last snapshot should also appear on the details page
  (`/status?full=1`). Not needed for the trend; left out for now.
- The `top` thresholds were measured with bulk at 52.6–52.8 V. If the bulk
  voltage changes, 51.8 V has to stay below it by a few tenths.

## Implementation plan

Status 2026-12-04: item 6 done (consensus tolerant of a common shift and of
re-based counters, failure details in the log), flashed 2026-12-04 00:09,
booted clean. Waiting for the next knee to show whether the `top` reads above
52.3 V now succeed, and if not, why.

Status 2026-12-03: commits 1, 2, 4 and 5 done; item 5 (ee0dc09) flashed
2026-12-03 10:19, booted clean, CAN link up at SoC 86 %. The reader ran on the device
from 2026-12-01 22:17; the first day (12-02) gave one `top` and one `float`
point and missed the 100 % at 12:24 (see Observed behavior), which led to
item 5. Open: Grafana panel (3) and the device checks under Proposed fix.

Status 2026-12-01: commits 1, 2 and 4 done; flashed 2026-12-01 22:17, booted
clean, no read yet (night, SoC 91 %). Open: Grafana panel (waits for the first
points) and the device checks under Proposed fix.

The parser rules above were checked on the two console captures: 4910 rows
pass; the rejected ones are inserted bytes (`0`, `$`, non-printable), token
count changes and one bit flip (`s335`). No valid frame held a single-cell
outlier against its neighbours two minutes apart.

1. ✅ **Preparation** — no behaviour change.
   2026-12-01: done in c107f39; builds (flash 88.1 %), not flashed yet.
   - `Serial2.setRxBufferSize(2048)` before `begin()`. The default 256 B lasts
     ~22 ms at 115200 Bd against a 1.9 kB response; the telnet bridge gains
     too, as part of the "dropped fragments" may be overruns on the ESP side.
   - `battery_telnet` stack 4096 → 6144. `printLog()` alone keeps ~850 B of
     buffers on the stack, plus `vsnprintf` with `%f` and LittleFS.
   - Delete `drain_and_log_serial2()` from `inverter_comm.cpp`: a second,
     commented-out reader of `Serial2`.
2. ✅ **Reader** — `battery_cells.h/.cpp`, `influx_log_cells()`, the call from
   `telnet_task`.
   2026-12-01: done in 2af2a2e; flash 88.4 %. Host-tested by compiling
   `battery_cells.cpp` against stubs (not in the repo):
   - Frame validity on both captures matches the Python prototype block by
     block (101/158, 106/179); the one difference is a row with `108000` as
     its temperature, which the firmware rejects by range.
   - Replaying 11-30 and 12-01 from the CSV with captured responses: the top
     window opens at 51.8 V, 5 reads per window, the `float` read 15 min after
     close gives 96-100 % / 99-100 % with #10 #11 lagging, as seen by hand.
     Captured frames 2 min apart never agree on the knee, so these runs say
     nothing about `top` consensus; that needs the device.
   - Synthetic `low` (reads every 15 min, one line when SoC recovers),
     `alarm` (one read per new word) and abort (no point, no warning).
   - The `low` line is written when SoC rises above 25 % and reports the last
     read; the first successful read after boot logs the stack headroom.
   - Public entry `battery_cells_poll(Stream&, bool (*abort)())`; it evaluates
     the triggers once a second from the CAN snapshot.
   - `abort` is `g_telnet_server.hasClient()`, checked before each attempt and
     during the 2 s pauses. In core 2.0.x `hasClient()` accepts the socket and
     keeps it for the next `available()`, so no client is lost.
   - The row parser is a plain function on one line, free of Arduino types.
   - Frames and the line buffer are static: one task uses them.
   - `influx_log_cells(const CellSnapshot&, const char* reason, time_t ts)` in
     `influx.cpp` with the existing appenders; no read without NTP time.
   - Daily caps keyed by `localDateKey()`. The first failed read of a day logs
     a warning right away; a day with more failures logs the total once at the
     date change.
   - Stack high-water mark printed to Serial after each read sequence.
3. ⬜ **Grafana** — `spread_mv` for `reason = top` against `pack_v`, and the
   `float` counters, through `grafana/chajda.json`.
4. ✅ **Docs** — `pylontech_comm_spec.md` (the `bat` frame, out of "retired"),
   `battery_can_data_spec.md` (the measurement), `battery_telnet.h` (the bridge
   is no longer the only user of the UART).
   2026-12-01: `battery_telnet.h` already fixed in the reader commit. Also
   `battery_can_spec.md`, `rj45_cable_wiring.md` and `grafana/README.md`,
   which still said the console served only the telnet bridge.
5. ✅ **`full` read and `float` retry** — after the 12-02 data.
   2026-12-03: new reason `full` when the CAN SoC reaches 100 % from below,
   once a day. `float` and `full` stay due until a read succeeds, retried
   every 5 min, given up after 1 h with a log line; `float` also needs
   ≥ 51.0 V so that a window closed by a load is not read as float. This
   also settles R5 of 012 for `float`. Host replay of the CAN data of 11-30,
   12-01 and 12-02 with a stubbed console: `top` and `float` as before,
   `full` only on 12-02 at 12:23:50; reads failing until 11:40 move `float`
   to 11:43:59, failing until 13:30 give up both after 60 min.
   Done in ee0dc09; flashed 2026-12-03 10:19. Not yet seen on the device:
   the first day the pack reaches 100 % should give one `full` point.
6. ✅ **Consensus on the knee and failure details** — after the 12-03 data.
   2026-12-04: voltages compared after removing the common shift (median of
   the per-cell differences, ≤ 20 mV; each cell within 3 mV of it), SoC within
   1 %, coulomb within 1100 mAh. One rule for every reason: at rest the shift is
   0 and nothing changes. A failed read logs the last valid pair's shift, the
   worst cell, SoC and coulomb differences and BAL, for the first five
   failures of a day instead of the first one. Host test with a stubbed
   console on the 12-01 CAN data: a 4 mV common shift per frame plus a 1 %
   step on one cell passes in 2 attempts (failed before); ±4 mV on one cell
   fails with `#5 off by 8 mV`; frames 7 of 8 invalid give `1 of 8 frames
   valid`.
   Done in 9470832; flashed 2026-12-04 00:09, booted clean (CAN link up,
   SoC 83 %).
