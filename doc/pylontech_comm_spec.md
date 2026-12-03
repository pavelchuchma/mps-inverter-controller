# Pylontech Battery Console – Specification

> **Status: the `pwr` polling link described here was removed from the
> firmware.** Pack telemetry now comes from the CAN link
> ([`battery_can_spec.md`](battery_can_spec.md)). The console UART serves the
> telnet bridge (`src/battery_telnet.cpp`, port 23), where the `pwr` command
> and its frame format are still what the operator sees, and the per-cell
> reader, which is live: see [Per-cell reader (`bat`)](#per-cell-reader-bat).
> `src/pylontech_comm.cpp` / `include/pylontech_comm.h` and the
> `chajda-battery` InfluxDB measurement live on in git history. Everything from
> [Overview](#overview) to [Parsing notes](#parsing-notes) is the `pwr`
> specification as it was while that link ran.

## Overview

The controller reads telemetry from a **Pylontech US5000** battery over its
**console (debug) port** using the text-based `pwr` console command rather than
the binary RS-485 BMS protocol. Communication runs in a dedicated FreeRTOS
background task on the ESP32.

The console link shares a long RJ45 cable with two other links and is not
error-free (see [Link reliability](#link-reliability)), so the reader is built
around the assumption that individual bytes get corrupted. Three independent
layers — end sentinel, per-field validation, and consensus voting — keep bad
data from ever reaching the rest of the firmware.

Source files:
- `include/pylontech_comm.h` — public API, `PylontechState`, timing/protocol constants
- `src/pylontech_comm.cpp` — UART setup, polling task, parser, consensus logic
- `src/main.cpp` — calls `pylontech_comm_init()` during setup

## Wiring

The battery console port connects to the ESP32 via **UART2 (`Serial2`)**.

| Signal | ESP32 pin | Notes |
|---|---|---|
| Battery TX → ESP32 RX | GPIO 39 (`SVN`) | Input-only pin — sufficient for RX |
| ESP32 TX → Battery RX | GPIO 32 | Used to send the `pwr` command |
| GND | GND | Common ground required |

Pins are defined in `include/config.h` (`BATTERY_RX_PIN`, `BATTERY_TX_PIN`)
and passed to `pylontech_comm_init(rx_pin, tx_pin)`.

The battery's `Console` connector carries true RS232 levels, not logic levels,
so a MAX3232 sits between it and the ESP32. Connector pinout and the shared
RJ45 link cable: [`rj45_cable_wiring.md`](rj45_cable_wiring.md).

## Serial parameters

| Parameter | Value | Constant |
|---|---|---|
| Baud rate | 115200 | `PYLONTECH_BAUD` |
| Framing | 8N1 | `SERIAL_8N1` |
| Command | `pwr 1\r` | `PYLONTECH_CMD` (CR-terminated) |

Only pack 1 is polled. `pwr` without an index would list every pack, which the
parser does not handle — see [Known gaps](#known-gaps).

## Polling cycle

A background task (`pylontech_task`, pinned to core 1, 4 KB stack, priority 1)
repeats the following loop:

1. Read `pwr` **back-to-back, with no delay between attempts**, until
   `PYLONTECH_CONSENSUS_COUNT` consecutive frames agree or
   `PYLONTECH_MAX_ATTEMPTS` is exhausted.
2. On consensus: publish the accepted state under the mutex, set
   `g_pylontech_data_valid = true`, reset the consecutive-failure counter.
3. On no consensus: log one `printWarning` line and increment the
   consecutive-failure counter; invalidate the data only once it reaches
   `PYLONTECH_FAIL_INVALIDATE_THRESHOLD`.
4. Print a status snapshot to Serial.
5. Sleep `PYLONTECH_POLL_INTERVAL_MS` before the next cycle.

### Layer 1 — frame collection

`pylontech_collect_response()` flushes TX, discards stale RX bytes, sends the
command, then accumulates bytes until it sees an **end-of-response sentinel**:
either the string `Command completed successfully` or a trailing `$$` prompt.

It deliberately does **not** stop on an idle gap. The console can pause
mid-frame, and an early stop would hand the parser a truncated response, which
would then publish zero-defaulted fields. A window expiry without the sentinel
returns failure, so the caller keeps the last good values instead.

`PYLONTECH_READ_WINDOW_MS` (300 ms) only bounds reads that never see the
sentinel — a successful read returns the instant the sentinel arrives, so a
larger window would not slow the common path. 300 ms is roughly 2× the worst
observed frame time and bounds the dead-line case to
`MAX_ATTEMPTS × 300 ms = 3 s`, comfortably inside one 5 s poll interval.

### Layer 2 — field validation

`parse_pwr_payload()` walks the response line by line, splits each on `:`, and
takes the first whitespace-separated token of the right-hand side as the value.

Every numeric field must be a **clean integer token** (`is_int_token()`:
optional `-` then digits only). This matters because `String::toInt()` silently
turns a corrupted token such as `mV` into `0`. Where a zero or garbage value is
physically impossible, the value must additionally fall inside a plausible
range:

| Field | Token check | Range check |
|---|---|---|
| `Voltage` | yes | 40000 … 60000 mV |
| `Max Voltage` | yes | 45000 … 60000 mV |
| `Temperature` | yes | −30000 … 80000 mC |
| `Coulomb` (SoC) | yes | 0 … 100 % |
| `Current` | yes | none (signed, wide) |
| `Total Coulomb` | yes | none |
| `Charge Times` | yes | none |
| `Bat/Power Events`, `System Fault/Alarm` | **none** — `strtoul()` | none |
| `Basic Status` | **none** — copied as string | none |
| `CFetState`, `DFetState`, `Heater Status` | **none** — compared to `ON` | none |

A single bad field rejects the **whole frame**. A frame is also rejected if it
carries no `Voltage` or no `Coulomb` line at all, which is what a corrupted
*label* looks like. Rejections go to Serial only, not to the persistent app log:
with consensus re-reads a stray bad frame is expected and self-healing, and
logging it would flood the log. Only a whole failed cycle is persisted.

The `Protect ENA` line and the `*. Status: Normal` lines are intentionally
ignored.

### Layer 3 — consensus voting

Validation cannot catch a corrupted byte that lands inside a plausible value
(`49806` → `49306` is still a valid pack voltage), and the fields marked *none*
above are not validated at all. Consensus covers that gap: a value is accepted
only once **`PYLONTECH_CONSENSUS_COUNT` consecutive frames agree**, on the
assumption that random corruption will not reproduce identically that many times
in a row. A failed read or a mismatch resets the streak.

`states_match()` compares the analog fields that legitimately jitter between
back-to-back reads within a tolerance, and **everything else exactly** — SoC,
`Basic Status`, counters, and all four event bitmasks — so that a corrupted byte
anywhere in them breaks the consensus:

| Field | Comparison |
|---|---|
| `voltage`, `max_voltage` | ± `PYLONTECH_VOLTAGE_TOL` (0.02 V) |
| `current` | ± `PYLONTECH_CURRENT_TOL` (0.5 A) |
| `temperature` | ± `PYLONTECH_TEMP_TOL` (0.2 °C) |
| everything else | exact |

### Layer 4 — dropout tolerance

A cycle that exhausts all attempts without consensus does **not** invalidate the
data. `g_pylontech_data_valid` is cleared only after
`PYLONTECH_FAIL_INVALIDATE_THRESHOLD` consecutive failed cycles, so an occasional
single dropout does not ripple into the consumers (LCD, `/status`, InfluxDB).

### Constants

| Constant | Value | Meaning |
|---|---|---|
| `PYLONTECH_POLL_INTERVAL_MS` | 5000 ms | Delay between poll cycles |
| `PYLONTECH_READ_WINDOW_MS` | 300 ms | Max wait for the end sentinel of one read |
| `PYLONTECH_CONSENSUS_COUNT` | 3 | Consecutive matching frames required |
| `PYLONTECH_MAX_ATTEMPTS` | 10 | Reads per cycle before giving up |
| `PYLONTECH_VOLTAGE_TOL` | 0.02 V | Match tolerance, pack and max voltage |
| `PYLONTECH_CURRENT_TOL` | 0.5 A | Match tolerance, current |
| `PYLONTECH_TEMP_TOL` | 0.2 °C | Match tolerance, temperature |
| `PYLONTECH_FAIL_INVALIDATE_THRESHOLD` | 3 | Failed cycles before data goes invalid |

## Public API

```c
// Parsed battery status, values in natural units (V / A / °C / % / mAH).
struct PylontechState {
  bool     cfet_on, dfet_on, heater_on;
  int      pack_index;
  float    voltage, current, temperature, max_voltage;
  int      soc, total_capacity_mah, charge_times;
  char     basic_status[12];
  uint32_t bat_events, power_events, system_fault, system_alarm;
  uint32_t ts_ms;              // millis() when these values were last updated
};

// Initialize the battery console UART (Serial2) and start the polling task.
void pylontech_comm_init(int rx_pin, int tx_pin);

// Thread-safe snapshot copy of the latest battery status.
bool pylontech_get_status(PylontechState* out);

// Thread-safe read of the battery data validity flag.
bool pylontech_data_valid();
```

`current` is signed: **positive = charging, negative = discharging**. Both
accessors take an internal mutex; the raw globals `g_pylontech_status` and
`g_pylontech_data_valid` are exported for convenience but are not synchronized.

Called once from `setup()` in `main.cpp`:

```c
pylontech_comm_init(BATTERY_RX_PIN, BATTERY_TX_PIN);
```

## Consumers

Battery SoC, voltage and current come from this link, **not** from the inverter,
and each consumer honours the validity flag independently:

| Consumer | Uses | Behaviour when invalid |
|---|---|---|
| `src/main.cpp` — LCD | `ROW_SOC`, `ROW_BATT_POWER` (`voltage × current`) | shows `--` |
| `src/influx.cpp` | `chajda-battery` measurement, all parsed fields | writes nothing → gap in Grafana instead of zeros |
| `src/esp_webserver.cpp` | JSON keys `bv`, `bc`, `bs`, `bm`, `bav` | `bav: false` for the web UI |

Boiler auto-regulation (`src/relay.cpp`) no longer reads this link; it runs on
the CAN link (`doc/battery_can_spec.md`).

## Link reliability

The console link runs 115200 baud at RS232 levels down a long RJ45 cable shared
with the inverter RS232 link and the battery CAN pair
([`rj45_cable_wiring.md`](rj45_cable_wiring.md)). It sees roughly **one
corrupted byte per 10 kB**, which is the reason the whole validate-and-vote
scheme exists.

Baseline measured over a 3.5-minute serial capture with the battery in a steady
state (49.80 V, −1.13 A, 20.3 °C, 96 % throughout):

| Metric | Value |
|---|---|
| Poll cycles | 42 |
| `pwr` reads issued | 157 (minimum possible: 126) |
| Cycles resolved in the minimum 3 reads | 31 / 42 (74 %) |
| Cycles needing retries | 11 / 42, worst case 8 reads |
| Frames rejected by the parser | 5 (3 corrupted values, 2 corrupted labels) |
| Cycles that failed entirely | **0** |
| Reads that hit the 300 ms window | **0** |
| Response time | 108–135 ms typical, 2 outliers at ~280 ms |
| Frame size | 926 B; 10 reads came in at 931–932 B — extra echo/prompt bytes on the first read after the idle gap, not corruption |

Useful as a comparison point: a marked rise in retries per cycle, or any
`no consensus` / `no response` line, points at the cable or the connectors
rather than at the firmware.

### Log lines

| Line | Level | Meaning |
|---|---|---|
| `[BAT] response: N bytes in T ms` | Serial | One complete frame received |
| `[BAT] rejected frame: bad field "L" value "V"` | Serial | Validation caught a corrupted field |
| `[BAT] failed to parse pwr response` | Serial | Frame rejected (bad field, or missing Voltage/SoC) |
| `[BAT] no response from battery console (waited T ms)` | Serial | Read window expired without a sentinel |
| `[BAT] no consensus after N attempts (M bad frames)` | app log | Whole cycle failed |

## `pwr` response format

Example raw response to `pwr 1` (one pack), with the per-line serial timestamps
stripped:

```
 CFetState:ON
 DFetState:ON
 ----------------------------
 Power  1

 Voltage         : 49280       mV
 Current         : 0           mA
 Temperature     : 16600       mC
 Coulomb         : 58          %
 Total Coulomb   : 100000      mAH
 Max Voltage     : 54000       mV
 Charge Times    : 0
 Basic Status    : Idle
 Volt Status     : Normal
 Current Status  : Normal
 Tmpr. Status    : Normal
 Coul. Status    : Normal
 Soh. Status     : Normal
 Heater Status   : OFF
 Protect ENA     : BOV BHV BLV BUV POV PHV PLV PUV CBOT CBHT CBLT CBUT DBOT DBHT DBLT DBUT POT PHT COC COC2 COCA DOCA DOC DOC2 SC LCOUL
 Bat Events      : 0x0
 Power Events    : 0x0
 System Fault    : 0x0
 System Alarm    : 0x0
 ----------------------------
Command completed successfully
$$
```

### Field reference

| Field | Example | Unit | Meaning | Parsed into |
|---|---|---|---|---|
| `CFetState` | `ON` | — | Charge FET state | `cfet_on` |
| `DFetState` | `ON` | — | Discharge FET state | `dfet_on` |
| `Power` | `1` | — | Pack index this block describes | `pack_index` |
| `Voltage` | `49280` | mV | Pack voltage (≈ 49.28 V) | `voltage` (V) |
| `Current` | `0` | mA | Pack current; + charge / − discharge | `current` (A) |
| `Temperature` | `16600` | mC | Temperature in milli-°C | `temperature` (°C) |
| `Coulomb` | `58` | % | State of Charge | `soc` |
| `Total Coulomb` | `100000` | mAH | Total/rated capacity | `total_capacity_mah` |
| `Max Voltage` | `54000` | mV | Max charge voltage | `max_voltage` (V) |
| `Charge Times` | `0` | — | Cumulative charge cycle count | `charge_times` |
| `Basic Status` | `Idle` | — | Idle / Charge / Dischg | `basic_status` |
| `Volt Status` | `Normal` | — | Voltage status | *ignored* |
| `Current Status` | `Normal` | — | Current status | *ignored* |
| `Tmpr. Status` | `Normal` | — | Temperature status | *ignored* |
| `Coul. Status` | `Normal` | — | Coulomb/SoC status | *ignored* |
| `Soh. Status` | `Normal` | — | State of Health status | *ignored* |
| `Heater Status` | `OFF` | — | Internal heater state | `heater_on` |
| `Protect ENA` | `BOV …` | — | Enabled protection flags | *ignored* |
| `Bat Events` | `0x0` | hex | Battery event bitmask | `bat_events` |
| `Power Events` | `0x0` | hex | Power event bitmask | `power_events` |
| `System Fault` | `0x0` | hex | System fault bitmask | `system_fault` |
| `System Alarm` | `0x0` | hex | System alarm bitmask | `system_alarm` |

### Parsing notes

- The command echo (`pwr 1`) is echoed back before the data block.
- The `Power N` pack header has **no colon**, so it is special-cased.
- Field lines follow `<label> : <value> <unit>` with variable whitespace —
  split on `:` and then on whitespace rather than on fixed columns.
- Each pack is delimited by a `----------------------------` rule.
- The response terminates with `Command completed successfully` followed by the
  `$$` console prompt; either is accepted as the end sentinel.
- All numeric values are integers in milli-units (mV / mA / mC / mAH) except
  `Coulomb` (% SoC) and `Charge Times` (count).
- `Basic Status` reports `Dischg`, not `Discharge`, while discharging.

## Per-cell reader (`bat`)

`src/battery_cells.cpp` reads `bat` at the few moments the cells differ and
stores each read as a `chajda-battery-cells` point. The CAN link carries pack
values only. Background and measurements:
[`todo/011-battery-cell-snapshots.md`](todo/011-battery-cell-snapshots.md).

### Response format

Response to a bare `bat` on this single-pack system (one row per cell, columns
separated by runs of spaces):

```
bat
@
Battery  Volt     Curr     Tempr    Base State   Volt. State  Curr. State  Temp. State  SOC          Coulomb      BAL
0        3337     1371     10200    Charge       Normal       Normal       Normal       82%         81372 mAH      N
1        3337     1371     10200    Charge       Normal       Normal       Normal       82%         81375 mAH      N
...
14       3337     1371     10000    Charge       Normal       Normal       Normal       82%         81356 mAH      N
Command completed successfully
$$
```

| Column | Unit | Notes |
|---|---|---|
| `Battery` | — | cell index 0-14 |
| `Volt` | mV | cell voltage, integer mV |
| `Curr` | mA | pack current, repeated on every row; may differ by 1 mA between rows |
| `Tempr` | m°C | shared by groups of cells |
| `Base State` … `Temp. State` | — | words: `Charge`, `Dischg`, `Idle`, `Normal`, … |
| `SOC` | % | per-cell SoC counter; the pack SoC is the lowest of them |
| `Coulomb` | mAh | per-cell coulomb counter, followed by the token `mAH` |
| `BAL` | — | `Y` while the cell balances, else `N` |

### When it reads

| Reason | Trigger (CAN snapshot) | Cadence |
|---|---|---|
| `top` | pack ≥ 51.8 V and charging | every 2 min, at most 30 a day |
| `float` | 15 min after the top window closes (5 min below 51.6 V), once \|current\| < 3 A and pack ≥ 51.0 V | once per window |
| `full` | SoC reaches 100 % from below (not at boot), \|current\| < 3 A | once a day |
| `low` | SoC ≤ 25 % and discharging | every 15 min, at most 20 a day |
| `alarm` | `protection` or `alarm` changes to a non-zero value | once per change, at most 10 a day |

Nothing fires while the CAN link is invalid or before NTP has set the clock.
`float` and `full` stay due until a read succeeds: a failed or aborted read is
retried after 5 min, and the read is given up an hour after it became due.
The pack SoC is the lowest per-cell counter and can reach 100 % an hour after
float, so `full` catches the counters that `float` saw still lagging.

### Validation and consensus

- **Line.** Any byte outside 0x20-0x7E damages the whole line.
- **Row.** Exactly 12 tokens; index 0-14, voltage 2500-3800 mV, current and
  temperature clean integers in range, four state words, `N%` with N 0-100,
  coulomb a clean integer, `mAH`, `Y`/`N`.
- **Frame.** Lines before the header are skipped (echo, `@`, prompt). After it,
  every non-blank line up to the 15th row must be a valid row with a new index,
  and all 15 cells must be within 60 mV of the frame median. The trailer is
  not checked.
- **Consensus.** Up to 8 attempts, 2 s apart, each with a 5 s timeout, until
  two valid frames agree. Voltages after removing the common shift (median of
  the per-cell differences, at most 20 mV): every cell within 3 mV of it. SoC
  within 1 % and coulomb within 1100 mAh per cell, so that a counter re-based
  between the frames on the knee does not fail the read; `BAL` equal. A
  substituted digit passes row validation, which is why one frame is never
  enough. At rest on 2026-12-03, 20 reads gave 14 valid frames and every
  valid pair agreed within 1 mV: the link damages frames, it does not leave
  wrong digits in valid ones.

On the captures from 2026-11-30 and 2026-12-01, 207 of 337 responses (61 %)
were valid frames; the rejected rows had inserted bytes, changed token counts
or a single bit flip. A good read takes ~2.5 s; a silent console holds the
reader for 54 s.

### Sharing the UART with the telnet bridge

The reader runs in the telnet task's idle loop, so Serial2 has one owner and no
lock. A client that connects during a read waits for the current attempt, then
gets the console; the abandoned read is retried only for `float` and `full`. The UART RX buffer is
2 kB because a `bat` response is ~1.9 kB.

### Log lines

| Line | Where | Meaning |
|---|---|---|
| `[CELLS] <reason> read ok/failed/aborted: …, stack free N B` | Serial | every read sequence |
| `[CELLS] first read since boot ok (…, task stack free N B)` | app log | stack headroom, once per boot |
| `[CELLS] at top: …` / `after float: …` / `at full SoC: …` / `at low SoC …` | app log | one per event |
| `[CELLS] float/full read given up: …` | app log | no quiet pack or no good read within the hour |
| `[CELLS] on alarm …` | app log (WARN) | one per alarm read |
| `[CELLS] <reason> read failed: …; last pair: shift …, #n off by …, SoC differs …, coulomb …, BAL …` / `N cell reads failed on <date>` | app log (WARN) | first five failures of a day / daily total |

## Console command reference (`help`)

Output of the `help` command on the US5000 console port. These are the
commands available in **user mode**; `login` switches to admin mode (unlocking
commands marked with `!`).

```
bat      Battery data show - bat [pwr][index]
data     History data load - data [event/history/pov/puv/plv/bov/buv/inputov/coc/coca/doc/doca/sc/use][item]
datalist Show recorded data - datalist [event/history/pov/puv/plv/bov/buv/inputov/coc/coca/doc/doca/sc/use][item/bat][batnun][volt/curr/temp/coul][item]
disp     Display Info at regular intervals - disp [(pwrs pwrNo)/val]/[(bats batNo)/volt/curr/temp]
getpwr   Get power Info - getpwr
help     Help [cmd]
info     Device infomation - info
log      Log information show - log
login   !Login Admin mode - login [password]
logout   user mode  - logout
pwr      Power data show - pwr [index]
shut     Shut down - shut
stat     Statistic data show - stat
time     Time - time [year] [month] [day] [hour] [minute] [second]
cmudtesttime Device Test Time - cmudtesttime [year] [month] [day] [hour] [minute] [second]
trst     Test Soft Reset - trst
topen    open wire show
```

Commands of interest for telemetry:

| Command | Purpose |
|---|---|
| `pwr` | Power data per pack (polled by the retired link) |
| `bat` | Per-cell data — `bat [pwr][index]`; read by the per-cell reader |
| `getpwr` | Aggregated power info |
| `info` | Device information (model, firmware, serial) |
| `stat` | Statistics |

## Known gaps

- **Multi-pack output is not handled.** The command is hardcoded to `pwr 1`;
  a bare `pwr` would emit one block per pack and the parser would let later
  blocks overwrite earlier ones.
- **Event bitmasks are parsed but not acted on.** `bat_events`, `power_events`,
  `system_fault` and `system_alarm` are forwarded to InfluxDB, but nothing
  decodes them or raises an alert.
- **Some fields bypass validation entirely** (see the table in
  [Layer 2](#layer-2--field-validation)): the four event bitmasks go through
  `strtoul()`, and `Basic Status` is copied verbatim. Consensus is the only
  thing standing between a corrupted byte there and InfluxDB, so lowering
  `PYLONTECH_CONSENSUS_COUNT` would open a real hole.
- **Per-cell temperatures are not stored.** The per-cell reader parses the
  `Tempr` column for validation only; the pack temperature comes from CAN.
