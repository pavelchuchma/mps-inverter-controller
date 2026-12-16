#pragma once
#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include "config.h"

// Polling interval (ms) between QMOD+QPIGS cycles
#define INVERTER_POLL_INTERVAL_MS 3000

// Consecutive failed poll cycles tolerated before inverter data is marked
// invalid. Occasional single dropouts are acceptable and must not invalidate.
#define INVERTER_FAIL_INVALIDATE_THRESHOLD 3

// QPIRI (configuration) read interval. These values change only when somebody
// writes them - from the settings page or the inverter's front panel - so this
// is about how fast a change should surface, not about resolution. Against that,
// every read is another RS232 exchange on the shared 15 m cable that
// doc/rj45_cable_wiring.md names first whenever CAN error counters climb: at
// 5 minutes it adds ~288 exchanges a day to the ~28 800 QMOD+QPIGS pairs the
// 3 s poll already sends, about 1 %.
#define INVERTER_CONFIG_INTERVAL_MS 300000

// How long after boot the first QPIRI waits. Nothing needs it sooner - it is a
// 5-minute series - and holding it back keeps boot itself free of the newest,
// least-proven code path, so a fault there cannot cost remote access.
#define INVERTER_CONFIG_FIRST_DELAY_MS 60000

// Power saving sleep (program 04), derived from the AC output voltage because
// QMOD keeps reporting 'B'. A sleeping inverter holds 11-18 V on the output and
// probes with full voltage every minute or two, so a full-voltage sample counts
// as awake only when it carries a load or follows INVERTER_WAKE_SAMPLES - 1
// others in a row.
#define INVERTER_SLEEP_MAX_V 100
#define INVERTER_WAKE_SAMPLES 3
#define INVERTER_WAKE_LOAD_W 30

// Parsed status structure (subset of QPIGS fields)
struct InverterState {
  float grid_voltage;           // BBB.B  Grid voltage [V]
  float grid_frequency;         // CC.C   Grid frequency [Hz]
  float ac_out_voltage;         // DDD.D  AC output voltage [V]
  float ac_out_frequency;       // EE.E   AC output frequency [Hz]
  int   ac_apparent_va;         // FFFF   AC output apparent power [VA]
  int   ac_active_w;            // GGGG   AC output active power [W]
  int   load_percent;           // HHH    Output load percent [%] (max of W% or VA%)
  float bus_voltage;            // III    BUS voltage [V]
  float batt_voltage;           // JJ.JJ  Battery voltage [V]
  float batt_charge_current;    // KKK    Battery charging current [A]
  // OOO (battery capacity %), EEEE (PV input current for battery) and WW.WW
  // (battery voltage from SCC) are not kept: this unit reports a
  // voltage-derived guess for the first and a constant 0 for the other two
  // (never non-zero since 2026-06). The BMS SoC over CAN / console is the real
  // one, and PV power comes from MMMMM below.
  float heatsink_temp;          // TTTT   Inverter heat sink temperature [°C] (or NTC A/D)
  float pv_input_voltage;       // UUU.U  PV input voltage [V]
  float batt_discharge_current; // PPPPP  Battery discharge current [A]
  uint8_t device_status_bits;   // b7..b0 Device status bits (b7 SBU, b6 config changed, b5 SCC fw, b4 load status, b3 reserved, b2 charging status, b1 SCC charging, b0 AC charging)
  int   batt_fan_offset_10mv;   // QQ     Battery voltage offset for fans on (10mV units)
  int   eeprom_version;         // VV     EEPROM version
  int   pv_charging_power;      // MMMMM  PV charging power [W]
  uint8_t additional_status_bits;// b10..b8 Additional status bits (b10 charging to float flag, b9 Switch On, b8 reserved)
  uint32_t ts_ms;               // timestamp (millis) when these values were last updated
};

// Global variables (updated by background task)
extern InverterState g_inverter_status;
// Global validity flag for inverter data (demo mode always true)
extern bool g_inverter_data_valid;
extern float g_temp_h;
extern float g_temp_l;
extern char g_inverter_mode_code; // single-letter mode code from QMOD
extern char g_inverter_mode_name[32];

// Initialize inverter communication and start background polling task
void inverter_comm_init(int rx_pin, int tx_pin);

// Access functions that copy protected data (thread-safe)
bool inverter_get_status(InverterState* out);
// Thread-safe read of the inverter data validity flag.
bool inverter_data_valid();
// Thread-safe read of the latest battery discharge current [A].
float inverter_batt_discharge_current();
bool inverter_get_mode(char* out_code, char* out_name, size_t name_cap);

// Inverter configuration, read from QPIRI. Separate from InverterState on
// purpose: this is what the inverter is *allowed* to do (the counterpart of the
// BMS limits arriving over CAN), it changes only when somebody writes it, and it
// is sampled every INVERTER_CONFIG_INTERVAL_MS instead of every poll cycle.
//
// Only the five tokens worth storing are parsed here. The full 25-token mapping
// stays in data/settings.js, which owns it so the layout can be corrected by
// re-uploading web files without reflashing - the token order is model-dependent.
struct InverterConfig {
  float max_charge_a;    // QPIRI[14] total charge current limit (solar + grid)
  float bulk_v;          // QPIRI[10] bulk / absorb voltage
  float float_v;         // QPIRI[11] float voltage
  float lvd_v;           // QPIRI[9]  low DC cutoff
  float redischarge_v;   // QPIRI[22] SBU return: load goes back on the battery
                         //           above this voltage
  uint32_t ts_ms;        // millis() of the last successful read, 0 = never read
};

// Thread-safe snapshot of the last successfully read configuration. Returns
// false while nothing has been read yet (ts_ms == 0), in which case `out` holds
// zeros and must not be published anywhere.
//
// Deliberately NOT tied to g_inverter_data_valid: a paused or briefly dead link
// does not make the configuration untrue, so the last known values stay
// available to the UI. Storage has the stricter rule - influx.cpp writes a point
// only when ts_ms advances, so an outage leaves a gap rather than a run of
// values nobody actually read.
bool inverter_get_config(InverterConfig* out);

// Send a query (a command starting with 'Q', e.g. "QPIRI", "QFLAG") synchronously
// and return the response payload (contents inside '(' .. , without frame/CRC).
// Blocks up to ~1s and is serialized against the background poll task. Returns
// false on timeout/CRC mismatch, and for anything that is not a query: settings
// go through inverter_write_setting(). Intended for on-demand reads, not
// periodic polling.
bool inverter_query_raw(const char* cmd, String& out_payload);

// Read QPIRI now and update the snapshot behind inverter_get_config(). Blocks
// up to ~1 s. For callers that must not act on a five-minute-old value.
bool inverter_refresh_config();

// QPIWS a17 "EEPROM fault", read with every QPIRI: 1 set, 0 clear, -1 not read
// yet.
int inverter_eeprom_fault();

// QFLAG program 04 "power saving" (letter j): 1 on, 0 off, -1 not read yet.
// Read with every QPIRI and refreshed by every QFLAG sent through
// inverter_query_raw().
int inverter_power_saving();

// True while the inverter sleeps in power saving mode, see INVERTER_SLEEP_MAX_V.
bool inverter_asleep();

// --- Settings writes ---
// Every command that changes a setting lands in the inverter's EEPROM, whose
// endurance is unknown. inverter_write_setting() is the only way to send one:
// it counts each command sent and caps what each source may write per day. The
// counters live in NVS, so a reboot does not refill the budget.
// See doc/todo/010-ccl-charge-boost.md.
enum InverterWriteSource : uint8_t {
  INV_WRITE_MANUAL = 0,  // settings page
  INV_WRITE_SOC_GUARD,
  INV_WRITE_BOOST,
  INV_WRITE_SOURCE_COUNT
};

enum InverterWriteResult : uint8_t {
  INV_WRITE_ACK = 0,
  INV_WRITE_NAK,          // sent, answered with anything but ACK
  INV_WRITE_NO_RESPONSE,  // sent, no valid answer
  INV_WRITE_REFUSED       // not sent: daily cap, spacing, clock not set, NVS
};

#define INVERTER_WRITES_PER_DAY_MANUAL 30
#define INVERTER_WRITES_PER_DAY_SOC_GUARD 4
#define INVERTER_WRITES_PER_DAY_BOOST 4
// Gap after any settings write before automation may send the next one.
#define INVERTER_AUTO_WRITE_SPACING_MS 60000

struct InverterWriteStats {
  uint32_t total;  // commands sent since the counter exists
  uint32_t day;    // yyyymmdd the per-source counts belong to, 0 = none yet
  uint16_t today[INV_WRITE_SOURCE_COUNT];
  uint32_t last_write_ms;  // millis() of the last command sent, 0 = none this boot
};

// Send one settings command. A command that was sent counts whether or not it
// was ACKed. Automation (every source but the settings page) is also refused
// while the clock is not set and within INVERTER_AUTO_WRITE_SPACING_MS of the
// previous write. `resp` receives the raw answer of a command that was sent.
// Call from the main loop only.
InverterWriteResult inverter_write_setting(const char* cmd, InverterWriteSource source,
                                           String* resp = nullptr);

// Commands `source` may still send today.
int inverter_writes_left_today(InverterWriteSource source);

void inverter_get_write_stats(InverterWriteStats* out);
