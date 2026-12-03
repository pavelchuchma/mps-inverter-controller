#include "battery_cells.h"
#include "influx.h"
#include "pylontech_can.h"
#include "utils.h"
#include <ctype.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

// --- triggers ---
// 51.8 V is 3.453 V/cell, where the spread starts to open. Float holds the
// pack at 51.2-51.4 V, below the close threshold, so the window does not stay
// open all afternoon. Must stay a few tenths below the inverter bulk voltage.
#define CELLS_TOP_ON_V 51.8f
#define CELLS_TOP_OFF_V 51.6f
#define CELLS_TOP_CLOSE_MS (5UL * 60UL * 1000UL)
#define CELLS_TOP_INTERVAL_MS (2UL * 60UL * 1000UL)
#define CELLS_TOP_MAX_PER_DAY 30
// Most days the counters are re-based within ~5 min of float; the read waits
// for that. On slow days the full read below catches the rest.
#define CELLS_FLOAT_DELAY_MS (15UL * 60UL * 1000UL)
// Float holds the pack at 51.1-51.4 V; at rest after a cloud it sits lower.
#define CELLS_FLOAT_MIN_V 51.0f
// The pack SoC is the lowest cell counter: 100 % means all were re-based. On
// float it can take an hour or more to get there.
#define CELLS_FULL_SOC 100
// Float and full reads wait for a quiet pack, retrying a failed or aborted
// read, and give up an hour after they became due.
#define CELLS_QUIET_A 3.0f
#define CELLS_PENDING_MAX_MS (60UL * 60UL * 1000UL)
#define CELLS_RETRY_MS (5UL * 60UL * 1000UL)
#define CELLS_LOW_SOC 25
#define CELLS_LOW_INTERVAL_MS (15UL * 60UL * 1000UL)
#define CELLS_LOW_MAX_PER_DAY 20
#define CELLS_ALARM_MAX_PER_DAY 10
// Below this the pack counts as neither charging nor discharging.
#define CELLS_IDLE_A 0.5f
#define CELLS_EVAL_INTERVAL_MS 1000

// --- console read ---
#define CELLS_READ_TIMEOUT_MS 5000
#define CELLS_ATTEMPTS 8
#define CELLS_ATTEMPT_GAP_MS 2000
#define CELLS_LINE_MAX 160
#define CELLS_MV_MIN 2500
#define CELLS_MV_MAX 3800
// No clean captured frame had a cell more than 30 mV from the frame median.
#define CELLS_MEDIAN_DEV_MV 60
// Two frames agree within these; BAL must match exactly. Voltages are compared
// after removing the shift common to all cells (the pack moving under charge
// current), the counters with room for one re-based 1 % step.
#define CELLS_AGREE_MV 3
#define CELLS_AGREE_SHIFT_MV 20
#define CELLS_AGREE_SOC 1
#define CELLS_AGREE_MAH 1100
// Failed reads logged with their details each day; the rest are only counted.
#define CELLS_FAIL_LOG_MAX 5

struct CellRow {
  uint8_t idx;
  uint16_t mv;
  int32_t ma;
  uint8_t soc;
  uint32_t mah;
  bool bal;
};

// Static rather than on the stack: only the telnet task uses them, and its
// stack is small.
static char g_line[CELLS_LINE_MAX];
static CellSnapshot g_prev, g_cur;

// A clean integer token: optional '-', then digits only, within [lo, hi].
static bool parse_long(const char* t, long lo, long hi, long* out) {
  const char* p = t;
  if (*p == '-') p++;
  if (!*p || strlen(p) > 9) return false;
  for (; *p; ++p) {
    if (!isdigit((unsigned char)*p)) return false;
  }
  long v = strtol(t, nullptr, 10);
  if (v < lo || v > hi) return false;
  *out = v;
  return true;
}

static bool is_word(const char* t) {
  if (!*t) return false;
  for (; *t; ++t) {
    if (!isalpha((unsigned char)*t)) return false;
  }
  return true;
}

// One table row, tokenized in place:
//   idx volt curr tempr base volt.st curr.st temp.st SOC% coulomb mAH BAL
static bool parse_row(char* line, CellRow& r) {
  char* tok[13];
  int n = 0;
  char* save = nullptr;
  for (char* t = strtok_r(line, " ", &save); t; t = strtok_r(nullptr, " ", &save)) {
    if (n == 13) return false;
    tok[n++] = t;
  }
  if (n != 12) return false;

  long v;
  if (!parse_long(tok[0], 0, BATTERY_CELLS - 1, &v)) return false;
  r.idx = (uint8_t)v;
  if (!parse_long(tok[1], CELLS_MV_MIN, CELLS_MV_MAX, &v)) return false;
  r.mv = (uint16_t)v;
  if (!parse_long(tok[2], -300000, 300000, &v)) return false;
  r.ma = (int32_t)v;
  if (!parse_long(tok[3], -40000, 100000, &v)) return false;
  for (int i = 4; i < 8; ++i) {
    if (!is_word(tok[i])) return false;
  }
  size_t len = strlen(tok[8]);
  if (len < 2 || tok[8][len - 1] != '%') return false;
  tok[8][len - 1] = '\0';
  if (!parse_long(tok[8], 0, 100, &v)) return false;
  r.soc = (uint8_t)v;
  if (!parse_long(tok[9], 0, 200000, &v)) return false;
  r.mah = (uint32_t)v;
  if (strcmp(tok[10], "mAH") != 0) return false;
  if (strcmp(tok[11], "Y") == 0) {
    r.bal = true;
  } else if (strcmp(tok[11], "N") == 0) {
    r.bal = false;
  } else {
    return false;
  }
  return true;
}

static int32_t median15(int32_t* v) {
  for (int i = 1; i < BATTERY_CELLS; ++i) {
    int32_t x = v[i];
    int j = i - 1;
    while (j >= 0 && v[j] > x) {
      v[j + 1] = v[j];
      j--;
    }
    v[j + 1] = x;
  }
  return v[BATTERY_CELLS / 2];
}

static bool is_blank(const char* s) {
  for (; *s; ++s) {
    if (*s != ' ') return false;
  }
  return true;
}

// Send 'bat' once and collect one frame into `f`. Valid only with exactly 15
// valid rows, each index once, inside the table and no damaged line among
// them. A line holding any byte outside 0x20-0x7E is damaged as a whole.
static bool read_frame(Stream& s, CellSnapshot& f) {
  while (s.available()) s.read();
  s.print("bat\r");

  int32_t ma[BATTERY_CELLS];
  uint16_t seen = 0;
  int rows = 0;
  bool in_table = false;
  size_t len = 0;
  bool damaged = false;
  memset(&f, 0, sizeof(f));

  uint32_t start = millis();
  while (millis() - start < CELLS_READ_TIMEOUT_MS) {
    int b = s.read();
    if (b < 0) {
      vTaskDelay(pdMS_TO_TICKS(2));
      continue;
    }
    if (b == '\r') continue;
    if (b != '\n') {
      if (b < 0x20 || b > 0x7E) {
        damaged = true;
        b = '?'; // keeps the line a valid C string
      }
      if (len < CELLS_LINE_MAX - 1) {
        g_line[len++] = (char)b;
      } else {
        damaged = true;
      }
      continue;
    }

    g_line[len] = '\0';
    bool line_damaged = damaged;
    len = 0;
    damaged = false;
    if (is_blank(g_line)) continue;

    // Echo, '@' and the prompt come before the header and are skipped.
    if (!in_table) {
      if (strstr(g_line, "Battery")) in_table = true;
      continue;
    }
    // The 15th row closes the frame; the trailer does not need to be clean.
    CellRow r;
    if (line_damaged || !parse_row(g_line, r) || (seen & (1u << r.idx))) return false;
    seen |= 1u << r.idx;
    f.mv[r.idx] = r.mv;
    f.soc[r.idx] = r.soc;
    f.mah[r.idx] = r.mah;
    if (r.bal) f.bal_mask |= 1u << r.idx;
    ma[r.idx] = r.ma;
    if (++rows < BATTERY_CELLS) continue;

    int32_t mv[BATTERY_CELLS];
    for (int i = 0; i < BATTERY_CELLS; ++i) mv[i] = f.mv[i];
    int32_t med = median15(mv);
    for (int i = 0; i < BATTERY_CELLS; ++i) {
      if (abs((int32_t)f.mv[i] - med) > CELLS_MEDIAN_DEV_MV) return false;
    }
    // The current differs by a digit between rows of one response.
    f.current_ma = median15(ma);
    return true;
  }
  return false;
}

// How two valid frames differ.
struct FrameDiff {
  int32_t shift_mv; // median of the per-cell differences
  int32_t dev_mv; // largest per-cell difference beside the shift
  uint8_t dev_id;
  uint8_t soc_cells; // cells whose SoC differs
  uint8_t soc_max; // largest SoC difference
  uint32_t mah_max; // largest coulomb difference
  bool bal; // BAL masks differ
};

static void frame_diff(const CellSnapshot& a, const CellSnapshot& b, FrameDiff& d) {
  int32_t dv[BATTERY_CELLS], sorted[BATTERY_CELLS];
  for (int i = 0; i < BATTERY_CELLS; ++i) sorted[i] = dv[i] = (int32_t)b.mv[i] - a.mv[i];
  memset(&d, 0, sizeof(d));
  d.shift_mv = median15(sorted);
  d.bal = a.bal_mask != b.bal_mask;
  for (int i = 0; i < BATTERY_CELLS; ++i) {
    int32_t dev = abs(dv[i] - d.shift_mv);
    if (dev > d.dev_mv) { d.dev_mv = dev; d.dev_id = i; }
    int ds = abs((int)a.soc[i] - (int)b.soc[i]);
    if (ds) d.soc_cells++;
    if (ds > d.soc_max) d.soc_max = ds;
    uint32_t dm = (uint32_t)labs((long)a.mah[i] - (long)b.mah[i]);
    if (dm > d.mah_max) d.mah_max = dm;
  }
}

// Row validation catches inserted garbage, not a substituted digit; a second
// frame has to confirm the first.
static bool diff_agrees(const FrameDiff& d) {
  return !d.bal && abs(d.shift_mv) <= CELLS_AGREE_SHIFT_MV && d.dev_mv <= CELLS_AGREE_MV &&
         d.soc_max <= CELLS_AGREE_SOC && d.mah_max <= CELLS_AGREE_MAH;
}

static void derive(CellSnapshot& c) {
  c.pack_mv = 0;
  c.v_max_mv = c.v_min_mv = c.mv[0];
  c.max_id = c.min_id = 0;
  c.soc_min = c.soc_max = c.soc[0];
  c.soc_min_id = 0;
  c.mah_min = c.mah_max = c.mah[0];
  c.mah_min_id = 0;
  for (int i = 0; i < BATTERY_CELLS; ++i) {
    c.pack_mv += c.mv[i];
    if (c.mv[i] > c.v_max_mv) { c.v_max_mv = c.mv[i]; c.max_id = i; }
    if (c.mv[i] < c.v_min_mv) { c.v_min_mv = c.mv[i]; c.min_id = i; }
    if (c.soc[i] > c.soc_max) c.soc_max = c.soc[i];
    if (c.soc[i] < c.soc_min) { c.soc_min = c.soc[i]; c.soc_min_id = i; }
    if (c.mah[i] > c.mah_max) c.mah_max = c.mah[i];
    if (c.mah[i] < c.mah_min) { c.mah_min = c.mah[i]; c.mah_min_id = i; }
  }
  c.soc_lag_cnt = 0;
  for (int i = 0; i < BATTERY_CELLS; ++i) {
    if (c.soc[i] < c.soc_max) c.soc_lag_cnt++;
  }
}

enum ReadResult { READ_OK, READ_FAILED, READ_ABORTED };

// Up to CELLS_ATTEMPTS frames, CELLS_ATTEMPT_GAP_MS apart, until two valid
// ones agree; the later one goes to `out`. `diff` holds the last compared pair,
// set once two frames were valid.
static ReadResult read_cells(Stream& s, bool (*abort)(), CellSnapshot& out,
                             int* attempts, int* valid, FrameDiff* diff) {
  bool have_prev = false;
  *attempts = 0;
  *valid = 0;
  for (int a = 0; a < CELLS_ATTEMPTS; ++a) {
    if (a > 0) {
      for (uint32_t t = 0; t < CELLS_ATTEMPT_GAP_MS; t += 100) {
        if (abort()) return READ_ABORTED;
        vTaskDelay(pdMS_TO_TICKS(100));
      }
    }
    if (abort()) return READ_ABORTED;
    (*attempts)++;
    if (!read_frame(s, g_cur)) continue;
    (*valid)++;
    if (have_prev) {
      frame_diff(g_prev, g_cur, *diff);
      if (diff_agrees(*diff)) {
        out = g_cur;
        derive(out);
        return READ_OK;
      }
    }
    g_prev = g_cur;
    have_prev = true;
  }
  return READ_FAILED;
}

// --- trigger state ---
// A read that stays due until it succeeds or its hour runs out.
struct PendingRead {
  bool due;
  uint32_t since_ms; // earliest start, and the start of the hour
  uint32_t next_ms; // next try, CELLS_RETRY_MS after a failed one
};

static void pending_arm(PendingRead& p, uint32_t at) {
  p.due = true;
  p.since_ms = at;
  p.next_ms = at;
}

// True when the read is to run now; `ready` is the reason's pack condition.
static bool pending_fire(PendingRead& p, const char* reason, bool ready, uint32_t now) {
  if (!p.due || (int32_t)(now - p.next_ms) < 0) return false;
  if (now - p.since_ms >= CELLS_PENDING_MAX_MS) {
    p.due = false;
    printInfo("[CELLS] %s read given up: no quiet pack or no good read within %lu min",
              reason, CELLS_PENDING_MAX_MS / 60000UL);
    return false;
  }
  if (!ready) return false;
  p.next_ms = now + CELLS_RETRY_MS;
  return true;
}

// Only the telnet task touches it.
static struct {
  uint32_t last_eval_ms;
  uint32_t day;
  uint8_t top_reads, low_reads, alarm_reads;
  uint16_t failures;

  bool top_open;
  bool top_below; // under CELLS_TOP_OFF_V since top_below_ms
  uint32_t top_below_ms;
  bool top_read_done; // a top read was attempted at last_top_ms
  uint32_t last_top_ms;
  bool top_best_valid; // read with the highest pack voltage this window
  CellSnapshot top_best;

  PendingRead float_read;
  PendingRead full_read;
  bool soc_seen; // last_soc holds a CAN value from this boot
  int last_soc;
  uint32_t full_day; // day the full read was armed

  bool low_read_done;
  uint32_t last_low_ms;
  bool low_last_valid; // latest low read, logged when SoC recovers
  CellSnapshot low_last;
  int low_last_soc;
  time_t low_last_ts;

  uint32_t protection, alarm; // last seen words, 0/0 at boot
  bool logged_stack;
} g;

static void log_top_summary() {
  const CellSnapshot& c = g.top_best;
  printInfo("[CELLS] at top: %.2f V %.1f A, max %u mV (#%u), min %u mV (#%u), "
            "spread %u mV, bal 0x%X",
            c.pack_mv / 1000.0f, c.current_ma / 1000.0f, c.v_max_mv, c.max_id,
            c.v_min_mv, c.min_id, (unsigned)(c.v_max_mv - c.v_min_mv), c.bal_mask);
}

static void log_counter_summary(const char* when, const CellSnapshot& c) {
  char lag[64] = "";
  size_t n = 0;
  for (int i = 0; i < BATTERY_CELLS && n < sizeof(lag) - 5; ++i) {
    if (c.soc[i] < c.soc_max) n += snprintf(lag + n, sizeof(lag) - n, " #%d", i);
  }
  printInfo("[CELLS] %s: SoC %u-%u %%, counters %.1f-%.1f Ah, lagging%s", when,
            c.soc_min, c.soc_max, c.mah_min / 1000.0f, c.mah_max / 1000.0f,
            c.soc_lag_cnt ? lag : " none");
}

// Written when SoC recovers, so the line carries the time of the read itself.
static void log_low_summary() {
  const CellSnapshot& c = g.low_last;
  struct tm t;
  localtime_r(&g.low_last_ts, &t);
  char hm[8];
  strftime(hm, sizeof(hm), "%H:%M", &t);
  printInfo("[CELLS] at low SoC %d %% (%s): min %u mV (#%u), spread %u mV",
            g.low_last_soc, hm, c.v_min_mv, c.min_id, (unsigned)(c.v_max_mv - c.v_min_mv));
}

static void log_alarm_summary(const CellSnapshot& c, uint32_t prot, uint32_t alarm) {
  printWarning("[CELLS] on alarm 0x%04X/0x%04X: max %u mV (#%u), min %u mV (#%u), "
               "spread %u mV",
               (unsigned)prot, (unsigned)alarm, c.v_max_mv, c.max_id, c.v_min_mv,
               c.min_id, (unsigned)(c.v_max_mv - c.v_min_mv));
}

static void roll_day() {
  uint32_t today = localDateKey();
  if (today == 0 || today == g.day) return;
  if (g.day != 0 && g.failures > CELLS_FAIL_LOG_MAX) {
    printWarning("[CELLS] %u cell reads failed on %04lu-%02lu-%02lu", g.failures,
                 (unsigned long)(g.day / 10000), (unsigned long)(g.day / 100 % 100),
                 (unsigned long)(g.day % 100));
  }
  g.day = today;
  g.top_reads = g.low_reads = g.alarm_reads = 0;
  g.failures = 0;
}

// Top window bookkeeping; runs on every evaluation, whatever fires.
static void track_top_window(const PylontechCanState& c, uint32_t now) {
  bool top = c.voltage_v >= CELLS_TOP_ON_V && c.current_a > CELLS_IDLE_A;
  if (top) {
    if (!g.top_open) {
      g.top_open = true;
      g.top_best_valid = false;
      g.float_read.due = false;
    }
    g.top_below = false;
    return;
  }
  if (!g.top_open) return;
  if (c.voltage_v >= CELLS_TOP_OFF_V) {
    g.top_below = false;
    return;
  }
  if (!g.top_below) {
    g.top_below = true;
    g.top_below_ms = now;
    return;
  }
  if (now - g.top_below_ms < CELLS_TOP_CLOSE_MS) return;
  g.top_open = false;
  if (g.top_best_valid) log_top_summary();
  pending_arm(g.float_read, now + CELLS_FLOAT_DELAY_MS);
}

// Arms the full read when the pack SoC first reaches 100 % in a day. A boot
// at 100 % does not count: the rise was not seen.
static void track_full(const PylontechCanState& c, uint32_t now) {
  if (c.soc >= CELLS_FULL_SOC && g.soc_seen && g.last_soc < CELLS_FULL_SOC &&
      g.full_day != g.day) {
    g.full_day = g.day;
    pending_arm(g.full_read, now);
  }
  g.soc_seen = true;
  g.last_soc = c.soc;
}

// Picks the read due now, if any; higher priority first.
static const char* pick_reason(const PylontechCanState& c, uint32_t now) {
  if (c.protection != g.protection || c.alarm != g.alarm) {
    g.protection = c.protection;
    g.alarm = c.alarm;
    if ((c.protection || c.alarm) && g.alarm_reads < CELLS_ALARM_MAX_PER_DAY) {
      g.alarm_reads++;
      return "alarm";
    }
  }
  bool quiet = fabsf(c.current_a) < CELLS_QUIET_A;
  if (pending_fire(g.float_read, "float", quiet && c.voltage_v >= CELLS_FLOAT_MIN_V, now)) {
    return "float";
  }
  if (pending_fire(g.full_read, "full", quiet, now)) return "full";
  if (g.top_open && c.voltage_v >= CELLS_TOP_ON_V && c.current_a > CELLS_IDLE_A &&
      g.top_reads < CELLS_TOP_MAX_PER_DAY &&
      (!g.top_read_done || now - g.last_top_ms >= CELLS_TOP_INTERVAL_MS)) {
    g.top_reads++;
    g.top_read_done = true;
    g.last_top_ms = now;
    return "top";
  }
  if (c.soc <= CELLS_LOW_SOC && c.current_a < -CELLS_IDLE_A &&
      g.low_reads < CELLS_LOW_MAX_PER_DAY &&
      (!g.low_read_done || now - g.last_low_ms >= CELLS_LOW_INTERVAL_MS)) {
    g.low_reads++;
    g.low_read_done = true;
    g.last_low_ms = now;
    return "low";
  }
  return nullptr;
}

void battery_cells_poll(Stream& console, bool (*abort)()) {
  uint32_t now = millis();
  if (now - g.last_eval_ms < CELLS_EVAL_INTERVAL_MS) return;
  g.last_eval_ms = now;

  roll_day();
  // No triggers without a trusted CAN snapshot or a wall-clock timestamp.
  if (g.day == 0 || !pylontech_can_valid()) return;
  PylontechCanState c;
  if (!pylontech_can_get(&c)) return;

  if (g.low_last_valid && c.soc > CELLS_LOW_SOC) {
    log_low_summary();
    g.low_last_valid = false;
  }
  track_top_window(c, now);
  track_full(c, now);
  const char* reason = pick_reason(c, now);
  if (!reason) return;

  static CellSnapshot snap;
  int attempts, valid;
  FrameDiff diff;
  uint32_t t0 = millis();
  ReadResult res = read_cells(console, abort, snap, &attempts, &valid, &diff);
  uint32_t dt = millis() - t0;
  unsigned stack_free = (unsigned)uxTaskGetStackHighWaterMark(NULL);
  g.last_eval_ms = millis();
  Serial.printf("[CELLS] %s read %s: %d attempts, %d valid, %u ms, stack free %u B\n",
                reason, res == READ_OK ? "ok" : res == READ_ABORTED ? "aborted" : "failed",
                attempts, valid, (unsigned)dt, stack_free);

  if (res == READ_ABORTED) return;
  if (res == READ_FAILED) {
    if (++g.failures > CELLS_FAIL_LOG_MAX) return;
    const char* more = g.failures == CELLS_FAIL_LOG_MAX ? "; further failures today are only counted" : "";
    if (valid < 2) {
      printWarning("[CELLS] %s read failed: %d of %d frames valid%s", reason, valid, attempts, more);
    } else {
      printWarning("[CELLS] %s read failed: %d of %d frames valid, none agreed; last pair: "
                   "shift %+ld mV, #%u off by %ld mV, SoC differs on %u cells (max %u %%), "
                   "coulomb up to %lu mAh, BAL %s%s",
                   reason, valid, attempts, (long)diff.shift_mv, diff.dev_id, (long)diff.dev_mv,
                   diff.soc_cells, diff.soc_max, (unsigned long)diff.mah_max,
                   diff.bal ? "differs" : "same", more);
    }
    return;
  }

  influx_log_cells(snap, reason, time(nullptr));
  if (!g.logged_stack) {
    g.logged_stack = true;
    printInfo("[CELLS] first read since boot ok (%s, %d attempts, task stack free %u B)",
              reason, attempts, stack_free);
  }

  if (strcmp(reason, "top") == 0) {
    if (!g.top_best_valid || snap.pack_mv > g.top_best.pack_mv) {
      g.top_best = snap;
      g.top_best_valid = true;
    }
  } else if (strcmp(reason, "float") == 0) {
    g.float_read.due = false;
    log_counter_summary("after float", snap);
  } else if (strcmp(reason, "full") == 0) {
    g.full_read.due = false;
    log_counter_summary("at full SoC", snap);
  } else if (strcmp(reason, "low") == 0) {
    g.low_last = snap;
    g.low_last_soc = c.soc;
    g.low_last_ts = time(nullptr);
    g.low_last_valid = true;
  } else {
    log_alarm_summary(snap, c.protection, c.alarm);
  }
}
