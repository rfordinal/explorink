#pragma once

// I2C for the two power chips on the gauge bus: the BQ27220 fuel gauge (0x55)
// and the BQ25896 charger (0x6B) on the T5 S3 Pro, the CW2017 (0x63) on the
// X4 Pro. Shared by CMD:BATT, CMD:CHARGE and power.csv's gauge temperature
// (BoardTemps.cpp) rather than written twice, because CMD:CHARGE's whole safety
// story is that every write is a read-modify-write and the callers must not be
// able to drift into two different definitions of that.
//
// **Why this is not BatteryMonitor.** The SDK reads three of these registers
// and throws the rest away, and its repo is upstream's -- see CMD:BATT in
// main.cpp for the full reason. Same bus, same pins, same clock, so re-begin()
// reconfigures the bus to what it already is (Wire.cpp: an already-initialised
// bus returns early).
//
// Not in the simulator: env:simulator is a native build with no Wire.h and no
// gauge (platformio.ini, env:simulator). Include it under #ifndef SIMULATOR.
#ifndef SIMULATOR

#include <Wire.h>

#include <cstdint>

namespace powerbus {

TwoWire& wire();
void begin();
bool read8(uint8_t addr, uint8_t reg, uint8_t& out);
// Low byte first: a BQ27220 standard command is a command-code pair
// (SLUUBD4A Table 2-1, e.g. Voltage() at 0x08 and 0x09), read in one
// two-byte transfer.
bool read16(uint8_t addr, uint8_t reg, uint16_t& out);
bool write8(uint8_t addr, uint8_t reg, uint8_t value);

}  // namespace powerbus

#endif  // !SIMULATOR
