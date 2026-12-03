#pragma once
#include <Arduino.h>

// Per-cell snapshots from the battery console ('bat'), taken only at the few
// moments the cells differ: on the upper knee of a charge, after the inverter
// drops to float, when the pack SoC first reaches 100 % in a day, at low SoC
// and when the BMS raises an alarm. The CAN link
// carries pack values only. See doc/todo/011-battery-cell-snapshots.md.
//
// The reader runs in the battery_telnet task, which owns Serial2, so it needs
// no lock: no reads happen during a telnet session, and a client that connects
// during a read is served after the current attempt.
//
// Each successful read is stored as one chajda-battery-cells point; app.log
// gets one summary line per event, not per read.

#define BATTERY_CELLS 15

// One agreed 'bat' frame. The fields below the raw ones are derived from them
// by the reader.
struct CellSnapshot {
  uint16_t mv[BATTERY_CELLS];
  uint8_t soc[BATTERY_CELLS]; // per-cell SoC counter, %
  uint32_t mah[BATTERY_CELLS]; // per-cell coulomb counter
  uint16_t bal_mask; // bit n set while cell n balances
  int32_t current_ma; // pack current printed on the rows, + charge

  uint32_t pack_mv; // sum of the cells
  uint16_t v_max_mv, v_min_mv;
  uint8_t max_id, min_id;
  uint8_t soc_min, soc_max, soc_min_id;
  uint8_t soc_lag_cnt; // cells below soc_max
  uint32_t mah_min, mah_max;
  uint8_t mah_min_id;
};

// Evaluate the triggers against the CAN snapshot and, when one fires, read
// 'bat' from `console`. Call from the telnet task's idle loop; it returns at
// once unless a read is due. `abort` returns true while a telnet client is
// waiting, and abandons the read sequence after the current attempt.
void battery_cells_poll(Stream& console, bool (*abort)());
