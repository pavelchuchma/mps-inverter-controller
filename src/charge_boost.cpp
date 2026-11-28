#include "charge_boost.h"
#include <Preferences.h>
#include <math.h>
#include "inverter_comm.h"
#include "pylontech_can.h"
#include "influx.h"
#include "utils.h"

static const char* const NVS_NAMESPACE = "chgboost";
static const char* const NVS_KEY_MODE = "mode";
static const char* const NVS_KEY_AMPS = "amps";
static const char* const NVS_KEY_FAULT = "fault";
static const char* const NVS_KEY_DAY = "day";

static const char* const MODE_NAMES[] = {"off", "shadow", "on"};
static const char* const PHASE_NAMES[] = {"unknown", "rest", "boosted", "foreign value"};

// Touched from the main loop only (tick and the /cmd handler), plus read-only
// snapshots from the influx task.
static ChargeBoostState g = {};
// Shadow mode writes nothing, so its boost exists only here.
static bool shadow_boosted = false;
// Start of the current unbroken run of each condition, 0 = not running.
static uint32_t raise_since_ms = 0;
static uint32_t below_since_ms = 0;
static uint32_t stale_since_ms = 0;
// Last raise or lowering that did not go through, 0 = none.
static uint32_t last_attempt_ms = 0;
// Read-back of the last write.
static int verify_target_a = 0;
static uint32_t verify_write_ms = 0;
static bool verify_read_done = false;
static bool verify_retried = false;

// millis() as a timestamp that is never the 0 "not set" sentinel.
static uint32_t stamp(uint32_t now) {
  return now ? now : 1;
}

static bool amps_valid(int amps) {
  return amps >= CHARGE_BOOST_MIN_A && amps <= CHARGE_BOOST_MAX_A && amps % 10 == 0;
}

static void clear_trackers() {
  raise_since_ms = 0;
  below_since_ms = 0;
  stale_since_ms = 0;
  last_attempt_ms = 0;
}

static void store_u32(const char* key, uint32_t v) {
  Preferences prefs;
  if (prefs.begin(NVS_NAMESPACE, false)) {
    prefs.putUInt(key, v);
    prefs.end();
  } else {
    printWarning("Charge boost: NVS open failed, %s not persisted", key);
  }
}

static void store_u8(const char* key, uint8_t v) {
  Preferences prefs;
  if (prefs.begin(NVS_NAMESPACE, false)) {
    prefs.putUChar(key, v);
    prefs.end();
  } else {
    printWarning("Charge boost: NVS open failed, %s not persisted", key);
  }
}

// A raise or a lowering happened today: no raise until tomorrow.
static void block_today() {
  g.block_day = localDateKey();
  store_u32(NVS_KEY_DAY, g.block_day);
}

static void latch_fault(const char* why, int held_a) {
  printWarning("Charge boost: FAULT, %s; inverter holds %d A, check program 02. "
               "Off until a mode is chosen on the settings page", why, held_a);
  influx_log_event();
  g.fault = true;
  g.verify_pending = false;
  store_u8(NVS_KEY_FAULT, 1);
}

// Write the charge limit and arm the read-back. Returns false when nothing was
// sent. In shadow mode it only logs.
static bool write_limit(int amps, const char* why, bool retry) {
  char cmd[12];
  snprintf(cmd, sizeof(cmd), "MCHGC%03d", amps);
  if (g.mode == CHARGE_BOOST_SHADOW) {
    printInfo("Charge boost (shadow): would write %s, %s", cmd, why);
    shadow_boosted = amps != CHARGE_BOOST_REST_A;
    return true;
  }
  String resp;
  InverterWriteResult r = inverter_write_setting(cmd, INV_WRITE_BOOST, &resp);
  if (r == INV_WRITE_REFUSED) return false;
  if (r == INV_WRITE_ACK) {
    printInfo("Charge boost: %s, %s -> ACK", why, cmd);
  } else {
    printWarning("Charge boost: %s, %s -> %s", why, cmd,
                 r == INV_WRITE_NAK ? resp.c_str() : "NO_RESPONSE");
  }
  // Read back whatever the answer was: only QPIRI says what the inverter holds.
  verify_target_a = amps;
  verify_write_ms = stamp(millis());
  verify_read_done = false;
  verify_retried = retry;
  g.verify_pending = true;
  return true;
}

// Judge the last write on a QPIRI read taken after it. One retry, then a fault.
static void verify_tick(const InverterConfig& cfg, uint32_t now) {
  if (now - verify_write_ms < CHARGE_BOOST_VERIFY_DELAY_MS) return;
  if (!verify_read_done) {
    // Judged on the next tick. If this read fails, the 5-minute poll delivers.
    verify_read_done = true;
    inverter_refresh_config();
    return;
  }
  if ((int32_t)(cfg.ts_ms - verify_write_ms) <= 0) return;

  int got = (int)lroundf(cfg.max_charge_a);
  if (got == verify_target_a) {
    printInfo("Charge boost: %d A confirmed by QPIRI", got);
    g.verify_pending = false;
    return;
  }
  if (verify_retried) {
    latch_fault("the inverter did not take the value twice", got);
    return;
  }
  if (now - verify_write_ms < INVERTER_AUTO_WRITE_SPACING_MS) return;
  if (inverter_writes_left_today(INV_WRITE_BOOST) == 0) {
    latch_fault("the inverter did not take the value and the write budget is spent", got);
    return;
  }
  printWarning("Charge boost: inverter holds %d A, wanted %d A, writing once more", got,
               verify_target_a);
  write_limit(verify_target_a, "retry", true);
}

// The phase is whatever the inverter holds right now.
static ChargeBoostPhase derive_phase(const InverterConfig& cfg) {
  int a = (int)lroundf(cfg.max_charge_a);
  if (a == CHARGE_BOOST_REST_A) {
    return (g.mode == CHARGE_BOOST_SHADOW && shadow_boosted) ? CHARGE_BOOST_BOOSTED
                                                             : CHARGE_BOOST_REST;
  }
  if (g.mode == CHARGE_BOOST_ON && a == g.boost_a) return CHARGE_BOOST_BOOSTED;
  return CHARGE_BOOST_FOREIGN;
}

// All five frame groups recent: the limits, SoC and current through
// pylontech_can_valid(), the alarm and request flags checked here.
static bool bms_fresh(const PylontechCanState& can, uint32_t now) {
  if (!pylontech_can_valid()) return false;
  return can.alarms_ts_ms != 0 && (int32_t)(now - can.alarms_ts_ms) <= CAN_STALE_MS
         && can.requests_ts_ms != 0 && (int32_t)(now - can.requests_ts_ms) <= CAN_STALE_MS;
}

static bool bms_allows_charge(const PylontechCanState& can) {
  return can_charge_enabled(can.request_flags) && can.protection == 0 && can.alarm == 0;
}

// True when the inverter, read just now, holds `amps`. Shadow mode has nothing
// to read. A failed read holds the caller off for CHARGE_BOOST_RETRY_MS.
static bool inverter_holds(int amps, uint32_t now) {
  if (g.mode == CHARGE_BOOST_SHADOW) return true;
  if (last_attempt_ms != 0 && now - last_attempt_ms < CHARGE_BOOST_RETRY_MS) return false;
  last_attempt_ms = stamp(now);
  InverterConfig cfg = {};
  if (!inverter_refresh_config() || !inverter_get_config(&cfg)) return false;
  return (int)lroundf(cfg.max_charge_a) == amps;
}

static void lower_limit(const char* why, const PylontechCanState& can, uint32_t now) {
  if (!inverter_holds(g.boost_a, now)) return;
  influx_log_event();
  char msg[64];
  snprintf(msg, sizeof(msg), "lower (%s) at SoC %d %%, CCL %.0f A", why, can.soc, can.ccl_a);
  if (!write_limit(CHARGE_BOOST_REST_A, msg, false)) return;
  block_today();
  clear_trackers();
}

static void raise_limit(const PylontechCanState& can, uint32_t now) {
  // The way back must be paid for before going up.
  if (g.mode == CHARGE_BOOST_ON && inverter_writes_left_today(INV_WRITE_BOOST) < 2) return;
  if (!inverter_holds(CHARGE_BOOST_REST_A, now)) return;
  influx_log_event();
  char msg[64];
  snprintf(msg, sizeof(msg), "raise at SoC %d %%, CCL %.0f A, %.1f A", can.soc, can.ccl_a,
           can.current_a);
  if (!write_limit(g.boost_a, msg, false)) return;
  block_today();
  clear_trackers();
}

static void tick_boosted(const PylontechCanState& can, uint32_t now) {
  const char* why = nullptr;
  if (!bms_fresh(can, now)) {
    if (stale_since_ms == 0) stale_since_ms = stamp(now);
    if (now - stale_since_ms >= CHARGE_BOOST_BMS_STALE_MS) why = "BMS data stale";
  } else {
    stale_since_ms = 0;
    if (!bms_allows_charge(can)) {
      why = "BMS flag";
    } else if (can.ccl_a < g.boost_a) {
      if (below_since_ms == 0) below_since_ms = stamp(now);
      if (now - below_since_ms >= CHARGE_BOOST_LOWER_HOLD_MS) why = "CCL below boost";
    } else {
      below_since_ms = 0;
    }
  }
  if (why) lower_limit(why, can, now);
}

static void tick_rest(const PylontechCanState& can, uint32_t now) {
  bool want = bms_fresh(can, now)
              && bms_allows_charge(can)
              && can.ccl_a >= g.boost_a
              && can.soc <= CHARGE_BOOST_RAISE_SOC_PCT
              && can.current_a >= CHARGE_BOOST_PINNED_A;
  if (!want) {
    raise_since_ms = 0;
    return;
  }
  if (raise_since_ms == 0) raise_since_ms = stamp(now);
  if (now - raise_since_ms < CHARGE_BOOST_RAISE_HOLD_MS) return;
  if (now < CHARGE_BOOST_BOOT_HOLDOFF_MS) return;
  uint32_t today = localDateKey();
  if (today == 0 || today == g.block_day) return;
  if (inverter_eeprom_fault() == 1) return;
  raise_limit(can, now);
}

void charge_boost_init() {
  // Read-only begin() fails while the namespace does not exist yet; the getters
  // then return the defaults, i.e. off.
  Preferences prefs;
  prefs.begin(NVS_NAMESPACE, true);
  uint8_t mode = prefs.getUChar(NVS_KEY_MODE, CHARGE_BOOST_OFF);
  uint8_t amps = prefs.getUChar(NVS_KEY_AMPS, CHARGE_BOOST_DEFAULT_A);
  g.fault = prefs.getUChar(NVS_KEY_FAULT, 0) != 0;
  g.block_day = prefs.getUInt(NVS_KEY_DAY, 0);
  prefs.end();
  g.mode = mode <= CHARGE_BOOST_ON ? (ChargeBoostMode)mode : CHARGE_BOOST_OFF;
  g.boost_a = amps_valid(amps) ? amps : CHARGE_BOOST_DEFAULT_A;
  if (g.mode != CHARGE_BOOST_OFF) {
    printInfo("Charge boost: %s, boost %u A%s (restored from NVS)", MODE_NAMES[g.mode],
              (unsigned)g.boost_a, g.fault ? ", FAULT latched" : "");
  }
}

void charge_boost_get(ChargeBoostState* out) {
  if (out) *out = g;
}

bool charge_boost_set_mode(ChargeBoostMode mode) {
  if (mode > CHARGE_BOOST_ON) return false;
  if (mode == g.mode && !g.fault) return true;
  printInfo("Charge boost: %s -> %s (Web UI)%s", MODE_NAMES[g.mode], MODE_NAMES[mode],
            g.fault ? ", fault cleared" : "");
  influx_log_event();

  // Leaving "on" during a boost: hand the inverter back its rest value once, so
  // it is not left at the boost value with nobody to lower it. Judged on a
  // fresh read. A refused or failed write is logged and not retried.
  if (g.mode == CHARGE_BOOST_ON && mode != CHARGE_BOOST_ON) {
    InverterConfig cfg = {};
    if (inverter_refresh_config() && inverter_get_config(&cfg)
        && (int)lroundf(cfg.max_charge_a) == g.boost_a) {
      char cmd[12];
      snprintf(cmd, sizeof(cmd), "MCHGC%03d", CHARGE_BOOST_REST_A);
      InverterWriteResult r = inverter_write_setting(cmd, INV_WRITE_BOOST);
      if (r == INV_WRITE_ACK) {
        printInfo("Charge boost: switched off during a boost, %s -> ACK", cmd);
      } else {
        printWarning("Charge boost: switched off during a boost, %s not confirmed, "
                     "check program 02", cmd);
      }
    }
  }

  g.mode = mode;
  g.fault = false;
  g.verify_pending = false;
  g.block_day = 0;
  // Re-derived from the inverter on the next tick.
  g.phase = CHARGE_BOOST_UNKNOWN;
  shadow_boosted = false;
  clear_trackers();

  Preferences prefs;
  if (prefs.begin(NVS_NAMESPACE, false)) {
    prefs.putUChar(NVS_KEY_MODE, mode);
    prefs.putUChar(NVS_KEY_FAULT, 0);
    prefs.putUInt(NVS_KEY_DAY, 0);
    prefs.end();
  } else {
    printWarning("Charge boost: NVS open failed, mode not persisted");
  }
  return true;
}

bool charge_boost_set_boost_a(int amps) {
  if (!amps_valid(amps)) return false;
  if (amps == g.boost_a) return true;
  if (g.phase == CHARGE_BOOST_BOOSTED || g.verify_pending) return false;
  printInfo("Charge boost: boost value %u -> %d A (Web UI)", (unsigned)g.boost_a, amps);
  influx_log_event();
  g.boost_a = (uint8_t)amps;
  clear_trackers();
  store_u8(NVS_KEY_AMPS, g.boost_a);
  return true;
}

void charge_boost_tick() {
  // Nothing before the first QPIRI: never act on a limit that was not read.
  InverterConfig cfg = {};
  if (!inverter_get_config(&cfg)) return;

  uint32_t now = millis();
  if (g.verify_pending) {
    if (g.mode == CHARGE_BOOST_ON && !g.fault) verify_tick(cfg, now);
    return;
  }

  ChargeBoostPhase phase = derive_phase(cfg);
  if (phase != g.phase) {
    if (g.mode != CHARGE_BOOST_OFF) {
      printInfo("Charge boost: inverter at %.0f A -> %s (%s)", cfg.max_charge_a,
                PHASE_NAMES[phase], MODE_NAMES[g.mode]);
    }
    g.phase = phase;
    clear_trackers();
  }
  if (g.mode == CHARGE_BOOST_OFF || g.fault) return;

  PylontechCanState can = {};
  pylontech_can_get(&can);
  if (phase == CHARGE_BOOST_BOOSTED) tick_boosted(can, now);
  else if (phase == CHARGE_BOOST_REST) tick_rest(can, now);
}
