#pragma once
#include <Arduino.h>

// Charge boost: raise the inverter's charge current limit (program 02, RS232
// MCHGC, QPIRI[14]) while the battery is low and the BMS allows more, and put
// it back once the BMS limit (CCL, CAN 0x351) drops below it.
//
// Built around the inverter's EEPROM: two values only, a raise needs a low SoC
// and the lowering comes at the CCL step near 70 %, and there is at most one
// raise a day - so a boost costs two writes however long it lasts. The current
// state is always read from the inverter, never remembered, and a value that is
// neither of the two is left alone. See doc/todo/010-ccl-charge-boost.md.

// What the inverter holds outside a boost.
#define CHARGE_BOOST_REST_A 20
// Boost value: default and the range offered on the settings page, in the 10 A
// steps the inverter accepts (QMCHGCR).
#define CHARGE_BOOST_DEFAULT_A 40
#define CHARGE_BOOST_MIN_A 30
#define CHARGE_BOOST_MAX_A 60
// Raise only at or below this BMS SoC [%].
#define CHARGE_BOOST_RAISE_SOC_PCT 60
// Battery current [A] that counts as pinned at the rest limit; 20 A on the
// inverter reads ~18.7 A on the BMS.
#define CHARGE_BOOST_PINNED_A 17.5f
// The raise conditions must hold this long without a break.
#define CHARGE_BOOST_RAISE_HOLD_MS 300000
// CCL below the boost value for this long ends the boost.
#define CHARGE_BOOST_LOWER_HOLD_MS 60000
// BMS data missing for this long ends the boost.
#define CHARGE_BOOST_BMS_STALE_MS 300000
// No raise this soon after boot.
#define CHARGE_BOOST_BOOT_HOLDOFF_MS 600000
// The inverter does not answer QPIRI right after a settings write.
#define CHARGE_BOOST_VERIFY_DELAY_MS 10000
// Pause before trying again when a QPIRI read or a write did not go through.
#define CHARGE_BOOST_RETRY_MS 30000

enum ChargeBoostMode : uint8_t {
  CHARGE_BOOST_OFF = 0,
  CHARGE_BOOST_SHADOW,  // decides and logs, writes nothing
  CHARGE_BOOST_ON
};

enum ChargeBoostPhase : uint8_t {
  CHARGE_BOOST_UNKNOWN = 0,  // no QPIRI read yet
  CHARGE_BOOST_REST,
  CHARGE_BOOST_BOOSTED,
  CHARGE_BOOST_FOREIGN       // the inverter holds some other value: hands off
};

struct ChargeBoostState {
  ChargeBoostMode mode;   // persisted in NVS
  uint8_t boost_a;        // persisted in NVS
  ChargeBoostPhase phase;
  bool fault;             // read-back failed twice; persisted, cleared by a mode change
  bool verify_pending;    // a write is waiting for its read-back
  uint32_t block_day;     // yyyymmdd of the last raise or lowering: no raise that day
};

// Read the settings from NVS. Call after inverter_comm_init() and
// pylontech_can_init(); decides nothing by itself.
void charge_boost_init();

// Evaluate once. Cheap while nothing changes; blocks up to ~2 s on the RS232
// when it reads back or writes.
void charge_boost_tick();

// Change the mode and clear a latched fault. Leaving "on" during a boost writes
// the rest value back once.
bool charge_boost_set_mode(ChargeBoostMode mode);

// Change the boost value. Refused during a boost: the value the inverter holds
// would no longer be recognised as ours.
bool charge_boost_set_boost_a(int amps);

void charge_boost_get(ChargeBoostState* out);
