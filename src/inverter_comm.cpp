#include "inverter_comm.h"
#include <HardwareSerial.h>
#include <Preferences.h>
#include "utils.h"

static SemaphoreHandle_t g_inv_mutex = NULL;
// Serializes raw access to Serial1 (TX+RX) between the background poll task and
// on-demand queries issued from the web handler. g_inv_mutex above only guards
// the parsed state, not the serial line itself.
static SemaphoreHandle_t g_inv_serial_mutex = NULL;

InverterState g_inverter_status = { 0 };
bool g_inverter_data_valid = false;
float g_temp_h = NAN;
float g_temp_l = NAN;
char g_inverter_mode_code = '\0';
char g_inverter_mode_name[32] = "Unknown";

// CRC-16/XMODEM implementation
static uint16_t crc16_xmodem(const uint8_t* data, size_t len) {
  uint16_t crc = 0x0000;
  for (size_t i = 0; i < len; ++i) {
    crc ^= ((uint16_t)data[i]) << 8;
    for (int b = 0; b < 8; ++b) {
      if (crc & 0x8000) crc = (crc << 1) ^ 0x1021;
      else crc <<= 1;
    }
  }
  return crc & 0xFFFF;
}

static void adjust_crc_bytes(uint8_t& hi, uint8_t& lo) {
  // Device increments reserved values 0x28 '(' , 0x0D CR, 0x0A LF
  const uint8_t RESERVED[] = { 0x28, 0x0D, 0x0A };
  for (uint8_t r : RESERVED) {
    if (hi == r) hi = (hi + 1) & 0xFF;
    if (lo == r) lo = (lo + 1) & 0xFF;
  }
}

// Build frame: payload ASCII + CRC(hi,lo adjusted) + CR
static void build_frame(const String& payload, uint8_t* out, size_t& out_len) {
  size_t plen = payload.length();
  memcpy(out, (const char*)payload.c_str(), plen);
  uint16_t crc = crc16_xmodem((const uint8_t*)payload.c_str(), plen);
  uint8_t hi = (crc >> 8) & 0xFF;
  uint8_t lo = crc & 0xFF;
  adjust_crc_bytes(hi, lo);
  out[plen + 0] = hi;
  out[plen + 1] = lo;
  out[plen + 2] = 0x0D; // CR
  out_len = plen + 3;
}

// Read from Serial1 until CR or timeout. Returns length in bytes stored in buf.
static size_t read_until_cr(HardwareSerial& s, uint8_t* buf, size_t max_len, unsigned long timeout_ms) {
  size_t idx = 0;
  unsigned long start = millis();
  while (idx < max_len) {
    if (s.available()) {
      int b = s.read();
      if (b < 0) break;
      buf[idx++] = (uint8_t)b;
      if ((uint8_t)b == 0x0D) break;
    } else {
      if (millis() - start >= timeout_ms) break;
      vTaskDelay(pdMS_TO_TICKS(2));
    }
  }
  return idx;
}

// Debug helper: one line with the payload (between '(' and CRC). Reduced from
// the former payload+hex+ascii triple to a single line per message.
static void debug_print_rx(const uint8_t* rx, size_t rx_len) {
  if (!rx || rx_len == 0) return;

  bool has_cr = (rx[rx_len - 1] == 0x0D);
  size_t body_len = has_cr ? (rx_len - 1) : rx_len;
  if (body_len >= 3 && rx[0] == 0x28) {
    size_t payload_len_with_paren = body_len - 2; // includes leading '('
    size_t payload_ascii_len = (payload_len_with_paren > 0) ? payload_len_with_paren - 1 : 0;
    if (payload_ascii_len > 0) {
      String payload_str((const char*)(rx + 1), payload_ascii_len);
      Serial.print("[INV] RX: ");
      Serial.println(payload_str);
    }
  }
}

// Send ASCII command and read response. Returns payload (inside '('.. ).
// On CRC mismatch the function prints the raw response and returns false.
static bool send_command_and_get_payload(const String& cmd, String& out_payload) {
  HardwareSerial& ser = Serial1;
  uint8_t tx[128];
  size_t tx_len = 0;
  build_frame(cmd, tx, tx_len);

  // Serialize the whole TX+RX exchange so background polling and on-demand
  // queries never interleave bytes on the shared Serial1 line.
  if (g_inv_serial_mutex) xSemaphoreTake(g_inv_serial_mutex, portMAX_DELAY);

  // Flush RX and TX buffers
  while (ser.available()) ser.read();
  ser.write(tx, tx_len);
  ser.flush();

  // Wait for response up to 1000ms
  uint8_t rx[512];
  size_t rx_len = read_until_cr(ser, rx, sizeof(rx), 1000);

  if (g_inv_serial_mutex) xSemaphoreGive(g_inv_serial_mutex);

  if (rx_len == 0) {
    Serial.printf("[INV] No response for cmd '%s'\n", cmd.c_str());
    return false;
  }

  // Print raw response immediately for debugging (before CRC check)
  debug_print_rx(rx, rx_len);

  // Response should end with CR
  if (rx[rx_len - 1] != 0x0D) {
    Serial.printf("[INV] Incomplete response for cmd '%s' (no CR)\n", cmd.c_str());
    return false;
  }

  // body without CR
  size_t body_len = rx_len - 1;
  if (body_len < 3) {
    Serial.printf("[INV] Response too short for cmd '%s'\n", cmd.c_str());
    return false; // at least '(' + CRC(2)
  }

  uint8_t recv_crc_hi = rx[body_len - 2];
  uint8_t recv_crc_lo = rx[body_len - 1];
  // payload includes leading '('
  size_t payload_len = body_len - 2;

  uint16_t calc = crc16_xmodem(rx, payload_len);
  uint8_t calc_hi = (calc >> 8) & 0xFF;
  uint8_t calc_lo = calc & 0xFF;
  adjust_crc_bytes(calc_hi, calc_lo);
  bool crc_ok = (recv_crc_hi == calc_hi) && (recv_crc_lo == calc_lo);

  if (!crc_ok) {
    Serial.printf("[INV] CRC MISMATCH for cmd '%s' - recv: %02X %02X calc: %02X %02X\n",
      cmd.c_str(), recv_crc_hi, recv_crc_lo, calc_hi, calc_lo);
    // Print raw response (single helper)
    debug_print_rx(rx, rx_len);
    return false; // do not process further when CRC fails
  }

  // Validate leading '('
  if (rx[0] != 0x28) return false; // '('

  out_payload = String((const char*)(rx + 1), payload_len - 1);
  return true;
}

// Last successfully read configuration. Guarded by g_inv_mutex like the status
// snapshot; ts_ms stays 0 until the first good QPIRI.
static InverterConfig g_inverter_config = {};

// Power saving sleep state, see INVERTER_SLEEP_MAX_V. The counter is touched
// only by the poll task; the flag is guarded by g_inv_mutex.
static bool g_inverter_asleep = false;
static uint8_t g_inverter_high_samples = 0;

// Return the number of space-separated tokens in `p`, allocating nothing.
static int token_count(const String& p) {
  int n = 0, len = p.length(), i = 0;
  while (i < len) {
    while (i < len && p.charAt(i) == ' ') i++;
    if (i >= len) break;
    n++;
    while (i < len && p.charAt(i) != ' ') i++;
  }
  return n;
}

// Copy token `idx` (0-based) into `out`. Returns false if there are fewer.
// One String is built per call, deliberately: the obvious version that splits
// the whole payload into an array cost 32 Strings of stack and panicked
// inverter_task three seconds into every boot (2026-09-13, a 24-reboot loop
// that needed a reflash over the serial agent to break). parse_qpigs_payload()
// below still does it that way and is left alone, but nothing new should.
static bool token_at(const String& p, int idx, String& out) {
  int len = p.length(), i = 0, n = 0;
  while (i < len) {
    while (i < len && p.charAt(i) == ' ') i++;
    if (i >= len) break;
    int start = i;
    while (i < len && p.charAt(i) != ' ') i++;
    if (n == idx) {
      out = p.substring(start, i);
      return true;
    }
    n++;
  }
  return false;
}

// A clean number: digits with at most one dot, optionally signed. toFloat()
// turns anything else silently into 0.0, which would look like a real setting.
static bool qpiri_num_ok(const String& v) {
  if (v.length() == 0) return false;
  int i = (v[0] == '-' || v[0] == '+') ? 1 : 0;
  if (i >= (int)v.length()) return false;
  int dots = 0;
  for (; i < (int)v.length(); ++i) {
    if (v[i] == '.') {
      if (++dots > 1) return false;
    } else if (!isdigit((unsigned char)v[i])) {
      return false;
    }
  }
  return true;
}

// Parse QPIRI and keep the five tokens worth storing. Token indices are the
// model-dependent layout documented in data/settings.js; the payload this
// inverter returns is in doc/todo/_005-store-inverter-charge-config.md.
//
// Returns false on a payload that is short, non-numeric or physically
// implausible, leaving the previous values untouched: a corrupted token that
// slips through would be stored as a configuration change that never happened.
static bool parse_qpiri_payload(const String& p) {
  // Index 22 is the highest one read, so anything shorter is a truncated frame
  // or a different model - in which case indices 14 and 22 would quietly point
  // at some other field rather than fail.
  const int EXPECTED_TOKENS = 25;
  if (token_count(p) < EXPECTED_TOKENS) return false;

  // {destination, token index, low, high}
  struct Field { float* dst; int idx; float lo; float hi; };
  InverterConfig c = {};
  const Field fields[5] = {
    {&c.max_charge_a,  14,  0.0f, 100.0f},
    {&c.bulk_v,        10, 40.0f,  60.0f},
    {&c.float_v,       11, 40.0f,  60.0f},
    {&c.lvd_v,          9, 35.0f,  50.0f},
    {&c.redischarge_v, 22, 44.0f,  60.0f},
  };
  String tok;
  for (int i = 0; i < 5; ++i) {
    if (!token_at(p, fields[i].idx, tok)) return false;
    if (!qpiri_num_ok(tok)) return false;
    float v = tok.toFloat();
    if (v < fields[i].lo || v > fields[i].hi) return false;
    *fields[i].dst = v;
  }

  c.ts_ms = millis();
  // millis() is 0 only in the first millisecond after boot, long before any
  // serial exchange completes, but ts_ms == 0 is the "never read" sentinel so
  // it must never be produced by a successful read.
  if (c.ts_ms == 0) c.ts_ms = 1;

  bool changed;
  if (g_inv_mutex) xSemaphoreTake(g_inv_mutex, portMAX_DELAY);
  changed = g_inverter_config.ts_ms != 0
            && (c.max_charge_a != g_inverter_config.max_charge_a
                || c.bulk_v != g_inverter_config.bulk_v
                || c.float_v != g_inverter_config.float_v
                || c.lvd_v != g_inverter_config.lvd_v
                || c.redischarge_v != g_inverter_config.redischarge_v);
  InverterConfig prev = g_inverter_config;
  g_inverter_config = c;
  if (g_inv_mutex) xSemaphoreGive(g_inv_mutex);

  if (changed) {
    // Somebody changed a setting, on the front panel or through /inv_set.
    // Rare and worth a persistent line, unlike the read itself.
    printWarning("[INV] config changed: chg %.0f->%.0f A  bulk %.1f->%.1f V  "
                 "float %.1f->%.1f V  LVD %.1f->%.1f V  SBU %.1f->%.1f V",
                 prev.max_charge_a, c.max_charge_a, prev.bulk_v, c.bulk_v,
                 prev.float_v, c.float_v, prev.lvd_v, c.lvd_v,
                 prev.redischarge_v, c.redischarge_v);
  } else if (prev.ts_ms == 0) {
    // First read of this boot. The stack headroom rides along because this task
    // is where the parser runs and where the 2026-09-13 overflow happened -
    // a number in the log beats assuming there is room.
    printInfo("[INV] config: chg %.0f A  bulk %.1f V  float %.1f V  LVD %.1f V  "
              "SBU %.1f V  (task stack free %u B)",
              c.max_charge_a, c.bulk_v, c.float_v, c.lvd_v, c.redischarge_v,
              (unsigned)uxTaskGetStackHighWaterMark(NULL));
  }
  return true;
}

// Parse QMOD payload (first char is code)
static void parse_qmod_payload(const String& p) {
  char code = p.length() ? p.charAt(0) : '\0';
  const char* names[] = { "Power On","Standby","Line","Battery","Fault","Power saving","Unknown" };
  const char map[] = { 'P','S','L','B','F','H','?' };
  const char* name = "Unknown";
  for (size_t i = 0; i < sizeof(map); ++i) {
    if (map[i] == code) { name = names[i]; break; }
  }

  if (g_inv_mutex) xSemaphoreTake(g_inv_mutex, portMAX_DELAY);
  g_inverter_mode_code = code;
  strncpy(g_inverter_mode_name, name, sizeof(g_inverter_mode_name) - 1);
  g_inverter_mode_name[sizeof(g_inverter_mode_name) - 1] = '\0';
  if (g_inv_mutex) xSemaphoreGive(g_inv_mutex);
}

// Parse QPIGS payload tokens and update g_inverter_status.
// Returns true on a complete, stored set; false on a partial/garbled payload
// (in which case the last good values are left untouched).
// Not inlined: toks[] is ~1 kB and would otherwise sit in inverter_task's frame
// for good, under every other call the task makes.
__attribute__((noinline)) static bool parse_qpigs_payload(const String& p) {
  // Tokens separated by a single space
  const int MAX_TOK = 64;
  String toks[MAX_TOK];
  int tcount = 0;
  int start = 0;
  for (int i = 0; i <= (int)p.length() && tcount < MAX_TOK; ++i) {
    if (i == (int)p.length() || p.charAt(i) == ' ') {
      if (i - start > 0) {
        toks[tcount++] = p.substring(start, i);
      }
      start = i + 1;
    }
  }

  // Expect a complete set of items (indexes 0..20 => 21 tokens)
  const int EXPECTED_TOKENS = 21;
  if (tcount < EXPECTED_TOKENS) return false;  // keep last good values

  InverterState s = { 0 };
  {
    // Full set received -> fill values
    s.ts_ms = millis();

    s.grid_voltage = toks[0].toFloat();
    s.grid_frequency = toks[1].toFloat();
    s.ac_out_voltage = toks[2].toFloat();
    s.ac_out_frequency = toks[3].toFloat();
    s.ac_apparent_va = toks[4].toInt();
    s.ac_active_w = toks[5].toInt();
    s.load_percent = toks[6].toInt();
    s.bus_voltage = toks[7].toFloat();
    s.batt_voltage = toks[8].toFloat();
    s.batt_charge_current = toks[9].toFloat();
    // toks[10] (battery capacity %), toks[12] (PV input current) and toks[14]
    // (battery voltage from SCC) are skipped on purpose, see InverterState.
    s.heatsink_temp = toks[11].toFloat();
    s.pv_input_voltage = toks[13].toFloat();
    s.batt_discharge_current = toks[15].toFloat();
    s.device_status_bits = (uint8_t)(toks[16].toInt() & 0xFF);
    s.batt_fan_offset_10mv = toks[17].toInt();
    s.eeprom_version = toks[18].toInt();
    s.pv_charging_power = toks[19].toInt();
    s.additional_status_bits = (uint8_t)(toks[20].toInt() & 0xFF);
  }

  bool low = s.ac_out_voltage < INVERTER_SLEEP_MAX_V;
  if (low) g_inverter_high_samples = 0;
  else if (g_inverter_high_samples < INVERTER_WAKE_SAMPLES) g_inverter_high_samples++;
  bool awake = !low && (g_inverter_high_samples >= INVERTER_WAKE_SAMPLES
                        || s.ac_active_w >= INVERTER_WAKE_LOAD_W);

  if (g_inv_mutex) xSemaphoreTake(g_inv_mutex, portMAX_DELAY);
  g_inverter_status = s;
  if (low) g_inverter_asleep = true;
  else if (awake) g_inverter_asleep = false;
  if (g_inv_mutex) xSemaphoreGive(g_inv_mutex);
  return true;
}

// QPIWS a17 "EEPROM fault": 1 set, 0 clear, -1 not read yet.
static int8_t g_inverter_eeprom_fault = -1;

// QPIWS is a string of '0'/'1' flags; only a17 is kept.
static void parse_qpiws_payload(const String& p) {
  const unsigned EEPROM_FAULT_BIT = 17;
  if (p.length() <= EEPROM_FAULT_BIT) return;
  char c = p.charAt(EEPROM_FAULT_BIT);
  if (c != '0' && c != '1') return;
  int8_t fault = c == '1';
  if (g_inv_mutex) xSemaphoreTake(g_inv_mutex, portMAX_DELAY);
  int8_t prev = g_inverter_eeprom_fault;
  g_inverter_eeprom_fault = fault;
  if (g_inv_mutex) xSemaphoreGive(g_inv_mutex);
  if (fault && prev != 1) printWarning("[INV] QPIWS reports an EEPROM fault");
}

// QFLAG program 04 "power saving" (letter j): 1 on, 0 off, -1 not read yet.
static int8_t g_inverter_power_saving = -1;

// QFLAG lists enabled letters after 'E' and disabled ones after 'D', e.g.
// "EakxyzDbjuv"; only j is kept.
static void parse_qflag_payload(const String& p) {
  char section = 0;
  int8_t on = -1;
  for (unsigned i = 0; i < p.length(); ++i) {
    char c = p.charAt(i);
    if (c == 'E' || c == 'D') section = c;
    else if (c == 'j' && section) on = section == 'E';
  }
  if (on < 0) return;
  if (g_inv_mutex) xSemaphoreTake(g_inv_mutex, portMAX_DELAY);
  g_inverter_power_saving = on;
  if (g_inv_mutex) xSemaphoreGive(g_inv_mutex);
}

// Print full status and mode to Serial (thread-safe snapshot)
static void print_status_and_mode_snapshot() {
  InverterState s;
  char mode_code = '\0';
  char mode_name[32] = { 0 };
  bool valid;

  if (g_inv_mutex) xSemaphoreTake(g_inv_mutex, portMAX_DELAY);
  s = g_inverter_status;
  mode_code = g_inverter_mode_code;
  strncpy(mode_name, g_inverter_mode_name, sizeof(mode_name) - 1);
  valid = g_inverter_data_valid;
  if (g_inv_mutex) xSemaphoreGive(g_inv_mutex);

  // One-line snapshot, reduced from the former multi-line block.
  if (!valid) {
    Serial.println("[INV] no data");
  } else {
    Serial.printf("[INV] mode=%c(%s) ACout=%.1fV/%.2fHz VA=%d W=%d load=%d%% "
                  "BUS=%.1fV batt=%.2fV chg=%.2fA heatsink=%.1fC "
                  "PV=%.1fV/%dW dischg=%.2fA dev=0x%02X add=0x%02X\n",
                  mode_code ? mode_code : '?', mode_name,
                  s.ac_out_voltage, s.ac_out_frequency,
                  s.ac_apparent_va, s.ac_active_w, s.load_percent,
                  s.bus_voltage, s.batt_voltage, s.batt_charge_current,
                  s.heatsink_temp, s.pv_input_voltage, s.pv_charging_power,
                  s.batt_discharge_current, s.device_status_bits, s.additional_status_bits);
  }
}

// Background task that queries QMOD and QPIGS periodically
static void inverter_task(void* arg) {
  (void)arg;
  uint8_t consec_fails = 0;
  // Due immediately on the first pass, then every INVERTER_CONFIG_INTERVAL_MS.
  // Reading it at boot means /settings.html and the stored series have a value
  // from the start rather than after the first interval.
  unsigned long last_config_ms = 0;
  for (;;) {
    // Query inverter
    // QMOD
    String payload;
    bool ok = true;
    if (send_command_and_get_payload("QMOD", payload)) {
      parse_qmod_payload(payload);
    } else {
      ok = false;
    }

    // QPIGS
    payload = String();
    if (send_command_and_get_payload("QPIGS", payload)) {
      if (!parse_qpigs_payload(payload)) ok = false;
    } else {
      ok = false;
    }

    // QPIRI, every 5 minutes. In this task rather than a task of its own:
    // send_command_and_get_payload() serializes on g_inv_serial_mutex anyway, so
    // a second caller would only add contention on the one shared UART. A failed
    // read is not counted towards consec_fails - the configuration is not what
    // g_inverter_data_valid speaks for, and it retries on the next interval.
    //
    // The first read waits INVERTER_CONFIG_FIRST_DELAY_MS rather than running on
    // the first pass. If anything in here ever panics again, the device is
    // already on the network and serving /app.log by then, so it can be
    // diagnosed and reflashed remotely - a crash three seconds into boot leaves
    // a loop that only the serial agent can break (2026-09-13).
    if (millis() >= INVERTER_CONFIG_FIRST_DELAY_MS
        && (last_config_ms == 0
            || millis() - last_config_ms >= INVERTER_CONFIG_INTERVAL_MS)) {
      last_config_ms = millis();
      payload = String();
      if (send_command_and_get_payload("QPIRI", payload)) {
        if (!parse_qpiri_payload(payload)) {
          printWarning("[INV] QPIRI rejected: \"%s\"", payload.c_str());
        }
      }
      payload = String();
      if (send_command_and_get_payload("QPIWS", payload)) parse_qpiws_payload(payload);
      payload = String();
      if (send_command_and_get_payload("QFLAG", payload)) parse_qflag_payload(payload);
    }

    if (ok) {
      consec_fails = 0;
      if (g_inv_mutex) xSemaphoreTake(g_inv_mutex, portMAX_DELAY);
      g_inverter_data_valid = true;
      if (g_inv_mutex) xSemaphoreGive(g_inv_mutex);
    } else {
      // Tolerate occasional dropouts: invalidate only after N consecutive fails.
      if (consec_fails < INVERTER_FAIL_INVALIDATE_THRESHOLD) consec_fails++;
      if (consec_fails >= INVERTER_FAIL_INVALIDATE_THRESHOLD) {
        if (g_inv_mutex) xSemaphoreTake(g_inv_mutex, portMAX_DELAY);
        g_inverter_data_valid = false;
        if (g_inv_mutex) xSemaphoreGive(g_inv_mutex);
      }
    }

    // Print snapshot after each poll cycle
    print_status_and_mode_snapshot();

    vTaskDelay(pdMS_TO_TICKS(INVERTER_POLL_INTERVAL_MS));
  }
}

static void write_stats_load();

void inverter_comm_init(int rx_pin, int tx_pin) {
  if (!g_inv_mutex) {
    g_inv_mutex = xSemaphoreCreateMutex();
  }
  if (!g_inv_serial_mutex) {
    g_inv_serial_mutex = xSemaphoreCreateMutex();
  }
  // Initialize Serial1 for RS232 via MAX3232 at 2400 8N1
  Serial1.begin(2400, SERIAL_8N1, rx_pin, tx_pin);

  write_stats_load();

  // Create background task
  xTaskCreatePinnedToCore(
    inverter_task,
    // 6144, not 4096: parse_qpigs_payload() alone puts String toks[64] (~1 kB)
    // on this stack, which left too little headroom to add anything - the QPIRI
    // parser overflowed it on 2026-09-13 and panicked every boot. The parser no
    // longer allocates per token, but the margin stays; 2 kB of RAM is cheap
    // against a reboot loop on hardware that is 200 km away.
    "inverter_task",
    6144,
    NULL,
    1,
    NULL,
    1);
}

bool inverter_get_status(InverterState* out) {
  if (!out) return false;
  if (g_inv_mutex) xSemaphoreTake(g_inv_mutex, portMAX_DELAY);
  *out = g_inverter_status;
  if (g_inv_mutex) xSemaphoreGive(g_inv_mutex);
  return true;
}

bool inverter_data_valid() {
  bool v;
  if (g_inv_mutex) xSemaphoreTake(g_inv_mutex, portMAX_DELAY);
  v = g_inverter_data_valid;
  if (g_inv_mutex) xSemaphoreGive(g_inv_mutex);
  return v;
}

float inverter_batt_discharge_current() {
  float v;
  if (g_inv_mutex) xSemaphoreTake(g_inv_mutex, portMAX_DELAY);
  v = g_inverter_status.batt_discharge_current;
  if (g_inv_mutex) xSemaphoreGive(g_inv_mutex);
  return v;
}

bool inverter_get_config(InverterConfig* out) {
  if (!out) return false;
  if (g_inv_mutex) xSemaphoreTake(g_inv_mutex, portMAX_DELAY);
  *out = g_inverter_config;
  if (g_inv_mutex) xSemaphoreGive(g_inv_mutex);
  return out->ts_ms != 0;
}

bool inverter_query_raw(const char* cmd, String& out_payload) {
  // Queries only: a settings command has to go through inverter_write_setting().
  if (!cmd || cmd[0] != 'Q') return false;
  // Synchronous, on-demand query (e.g. QPIRI/QFLAG from the web handler).
  // Blocks up to ~1s while serialized against the background poll task.
  if (!send_command_and_get_payload(String(cmd), out_payload)) return false;
  if (strcmp(cmd, "QFLAG") == 0) parse_qflag_payload(out_payload);
  return true;
}

bool inverter_refresh_config() {
  String payload;
  return send_command_and_get_payload("QPIRI", payload) && parse_qpiri_payload(payload);
}

int inverter_eeprom_fault() {
  int v;
  if (g_inv_mutex) xSemaphoreTake(g_inv_mutex, portMAX_DELAY);
  v = g_inverter_eeprom_fault;
  if (g_inv_mutex) xSemaphoreGive(g_inv_mutex);
  return v;
}

int inverter_power_saving() {
  int v;
  if (g_inv_mutex) xSemaphoreTake(g_inv_mutex, portMAX_DELAY);
  v = g_inverter_power_saving;
  if (g_inv_mutex) xSemaphoreGive(g_inv_mutex);
  return v;
}

bool inverter_asleep() {
  bool v;
  if (g_inv_mutex) xSemaphoreTake(g_inv_mutex, portMAX_DELAY);
  v = g_inverter_asleep;
  if (g_inv_mutex) xSemaphoreGive(g_inv_mutex);
  return v;
}

// --------- Settings writes ---------
static const char* const WR_NVS_NAMESPACE = "invwrite";
static const char* const WR_NVS_TOTAL = "total";
static const char* const WR_NVS_DAY = "day";
static const char* const WR_NVS_COUNT[INV_WRITE_SOURCE_COUNT] = {
  "n_manual", "n_guard", "n_boost"
};
static const char* const WR_SOURCE_NAME[INV_WRITE_SOURCE_COUNT] = {
  "settings page", "SoC guard", "charge boost"
};
static const uint16_t WR_DAILY_CAP[INV_WRITE_SOURCE_COUNT] = {
  INVERTER_WRITES_PER_DAY_MANUAL, INVERTER_WRITES_PER_DAY_SOC_GUARD,
  INVERTER_WRITES_PER_DAY_BOOST
};

// Written by the main loop only; g_inv_mutex guards the copies other tasks take.
static InverterWriteStats g_wr = {};
// Day a refusal was last logged per source, so a caller that keeps asking does
// not fill the log.
static uint32_t g_wr_refusal_logged[INV_WRITE_SOURCE_COUNT] = {};

static void write_stats_load() {
  // Read-only begin() fails until the first write creates the namespace; the
  // getters then return the defaults.
  Preferences prefs;
  prefs.begin(WR_NVS_NAMESPACE, true);
  g_wr.total = prefs.getUInt(WR_NVS_TOTAL, 0);
  g_wr.day = prefs.getUInt(WR_NVS_DAY, 0);
  for (int i = 0; i < INV_WRITE_SOURCE_COUNT; ++i) {
    g_wr.today[i] = prefs.getUShort(WR_NVS_COUNT[i], 0);
  }
  prefs.end();
}

static bool write_stats_store(const InverterWriteStats& w) {
  Preferences prefs;
  if (!prefs.begin(WR_NVS_NAMESPACE, false)) return false;
  bool ok = prefs.putUInt(WR_NVS_TOTAL, w.total) != 0;
  ok = prefs.putUInt(WR_NVS_DAY, w.day) != 0 && ok;
  for (int i = 0; i < INV_WRITE_SOURCE_COUNT; ++i) {
    ok = prefs.putUShort(WR_NVS_COUNT[i], w.today[i]) != 0 && ok;
  }
  prefs.end();
  return ok;
}

// Start a new day's counts. Forward only: a clock that jumps back must not hand
// out a second budget for the same day.
static void write_stats_roll(InverterWriteStats& w, uint32_t today) {
  if (today == 0 || today <= w.day) return;
  w.day = today;
  for (uint16_t& n : w.today) n = 0;
}

void inverter_get_write_stats(InverterWriteStats* out) {
  if (!out) return;
  if (g_inv_mutex) xSemaphoreTake(g_inv_mutex, portMAX_DELAY);
  *out = g_wr;
  if (g_inv_mutex) xSemaphoreGive(g_inv_mutex);
  write_stats_roll(*out, localDateKey());
}

int inverter_writes_left_today(InverterWriteSource source) {
  if (source >= INV_WRITE_SOURCE_COUNT) return 0;
  uint32_t today = localDateKey();
  if (source != INV_WRITE_MANUAL && today == 0) return 0;
  InverterWriteStats w;
  inverter_get_write_stats(&w);
  int left = (int)WR_DAILY_CAP[source] - (int)w.today[source];
  return left > 0 ? left : 0;
}

InverterWriteResult inverter_write_setting(const char* cmd, InverterWriteSource source,
                                           String* resp) {
  if (!cmd || source >= INV_WRITE_SOURCE_COUNT) return INV_WRITE_REFUSED;
  bool automatic = source != INV_WRITE_MANUAL;
  uint32_t today = localDateKey();
  uint32_t now = millis();

  InverterWriteStats w = g_wr;
  write_stats_roll(w, today);
  uint16_t used = w.today[source];
  const char* refusal = nullptr;
  if (automatic && today == 0) {
    refusal = "clock not set";
  } else if (w.today[source] >= WR_DAILY_CAP[source]) {
    refusal = "daily limit reached";
  } else if (automatic && w.last_write_ms != 0
             && now - w.last_write_ms < INVERTER_AUTO_WRITE_SPACING_MS) {
    return INV_WRITE_REFUSED;  // passes by itself, not worth a log line
  }

  if (!refusal) {
    // Counted and stored before the command goes out: a crash in between must
    // not lose the count.
    w.total++;
    w.today[source]++;
    w.last_write_ms = now ? now : 1;
    if (!write_stats_store(w)) {
      if (automatic) {
        refusal = "write counter not stored";
      } else {
        printWarning("[INV] write counter not stored (NVS), %s sent anyway", cmd);
      }
    }
  }
  if (refusal) {
    uint32_t key = today ? today : 1;
    if (g_wr_refusal_logged[source] != key) {
      g_wr_refusal_logged[source] = key;
      printWarning("[INV] %s refused for %s: %s (%u sent today)", cmd,
                   WR_SOURCE_NAME[source], refusal, (unsigned)used);
    }
    return INV_WRITE_REFUSED;
  }
  if (g_inv_mutex) xSemaphoreTake(g_inv_mutex, portMAX_DELAY);
  g_wr = w;
  if (g_inv_mutex) xSemaphoreGive(g_inv_mutex);

  String answer;
  bool sent = send_command_and_get_payload(String(cmd), answer);
  bool ack = sent && answer == "ACK";
  printInfo("[INV] setting write %s by %s -> %s (%u today for it, %u total)", cmd,
            WR_SOURCE_NAME[source], sent ? answer.c_str() : "NO_RESPONSE",
            (unsigned)w.today[source], (unsigned)w.total);
  if (resp) *resp = sent ? answer : String();
  if (!sent) return INV_WRITE_NO_RESPONSE;
  return ack ? INV_WRITE_ACK : INV_WRITE_NAK;
}

bool inverter_get_mode(char* out_code, char* out_name, size_t name_cap) {
  if (out_code) {
    if (g_inv_mutex) xSemaphoreTake(g_inv_mutex, portMAX_DELAY);
    *out_code = g_inverter_mode_code;
    if (g_inv_mutex) xSemaphoreGive(g_inv_mutex);
  }
  if (out_name && name_cap > 0) {
    if (g_inv_mutex) xSemaphoreTake(g_inv_mutex, portMAX_DELAY);
    strncpy(out_name, g_inverter_mode_name, name_cap - 1);
    out_name[name_cap - 1] = '\0';
    if (g_inv_mutex) xSemaphoreGive(g_inv_mutex);
  }
  return true;
}
