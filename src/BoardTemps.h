#pragma once

#include <cstdint>

// The two temperatures power.csv logs (T-2147), each in tenths of a degree C,
// tempreading::kNone when this board has no such source or the read failed.
//
// **Two sources, because neither is the air.** The Prague ride failed at
// about -5 C and no row on the card could say so (parent docs/TODO.md,
// BUG-040). Neither source below is an ambient thermometer, and they err in
// different directions, so both are logged and named rather than one picked:
//
// - gauge: the fuel gauge's own reading. On a BQ27220 (T5 S3 Pro, X3) that is
//   Temperature(), which is the gauge's internal die sensor unless Operation
//   Config A [TEMPS] selects a thermistor (SLUUBD4A Table 2-5, 4.1.2; default
//   0x0484 has TEMPS clear, and so does LilyGo's 0x0C8C). What a given board's
//   gauge holds is still read, not assumed: CMD:BATT prints Temperature()
//   beside InternalTemperature(), and equal means the gauge's own die. On
//   the X4 Pro's CW2017 it is TEMP (0x06), which reads a battery NTC on the
//   TS pin [open: docs/power-management.md, "Temperature in power.csv"]. The
//   X4 has no gauge and logs none.
// - die: the ESP32's on-chip sensor. Every board has one. It sits inside the
//   chip doing the work, so under load it reads above the board around it.
//
// Not in the simulator: both read hardware, and the simulator has no gauge and
// no Wire.h. There both return kNone and the columns stay empty.
namespace boardtemps {

int16_t gaugeDeciC();
int16_t dieDeciC();

}  // namespace boardtemps
