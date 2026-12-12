#include <gtest/gtest.h>

#include <limits>
#include <string>

#include "TempReading.h"

namespace {

std::string fmt(int16_t deciC) {
  char buf[8];
  tempreading::formatDeciC(deciC, buf, sizeof(buf));
  return buf;
}

}  // namespace

// The case the column exists for. -4 / 10 is 0 in C++, so a naive "%d.%d"
// prints a below-freezing tenth as above it.
TEST(TempReading, FormatsBelowFreezingWithItsSign) {
  EXPECT_EQ(fmt(-53), "-5.3");
  EXPECT_EQ(fmt(-4), "-0.4");
  EXPECT_EQ(fmt(-400), "-40.0");
}

TEST(TempReading, FormatsZeroAndAbove) {
  EXPECT_EQ(fmt(0), "0.0");
  EXPECT_EQ(fmt(4), "0.4");
  EXPECT_EQ(fmt(243), "24.3");
}

// Empty, never "0.0": 0.0 C is a real winter reading.
TEST(TempReading, NoReadingIsAnEmptyField) { EXPECT_EQ(fmt(tempreading::kNone), ""); }

// SLUUBD4A 2.5: 0.1 K units. 2731 is 0 C to within the register's half step.
TEST(TempReading, Bq27220KelvinTenths) {
  EXPECT_EQ(tempreading::bq27220DeciKToDeciC(2731), 0);
  EXPECT_EQ(tempreading::bq27220DeciKToDeciC(2981), 250);  // 298.1 K
  EXPECT_EQ(tempreading::bq27220DeciKToDeciC(2681), -50);  // 268.1 K, the Prague ride
}

// The two words a bus error or a missing gauge produce.
TEST(TempReading, Bq27220FailedReadsAreNoReading) {
  EXPECT_EQ(tempreading::bq27220DeciKToDeciC(0x0000), tempreading::kNone);
  EXPECT_EQ(tempreading::bq27220DeciKToDeciC(0xFFFF), tempreading::kNone);
}

TEST(TempReading, Cw2017HalfDegreeSteps) {
  EXPECT_EQ(tempreading::cw2017RawToDeciC(0), -400);
  EXPECT_EQ(tempreading::cw2017RawToDeciC(70), -50);
  EXPECT_EQ(tempreading::cw2017RawToDeciC(80), 0);
  EXPECT_EQ(tempreading::cw2017RawToDeciC(255), 875);
}

TEST(TempReading, DieFloatRoundsHalfAwayFromZero) {
  EXPECT_EQ(tempreading::celsiusToDeciC(21.04f), 210);
  EXPECT_EQ(tempreading::celsiusToDeciC(21.06f), 211);
  EXPECT_EQ(tempreading::celsiusToDeciC(-5.26f), -53);
  EXPECT_EQ(tempreading::celsiusToDeciC(-0.04f), 0);
}

TEST(TempReading, DieNanAndOutOfRangeAreNoReading) {
  EXPECT_EQ(tempreading::celsiusToDeciC(std::numeric_limits<float>::quiet_NaN()), tempreading::kNone);
  EXPECT_EQ(tempreading::celsiusToDeciC(-273.0f), tempreading::kNone);
  EXPECT_EQ(tempreading::celsiusToDeciC(500.0f), tempreading::kNone);
}

// Every value the plausibility window lets through fits the 8-byte buffers
// PowerLog and CMD:BATT format into.
TEST(TempReading, WidestPlausibleValueFitsEightBytes) {
  EXPECT_EQ(fmt(tempreading::kMinPlausibleDeciC), "-50.0");
  EXPECT_EQ(fmt(tempreading::kMaxPlausibleDeciC), "130.0");
}
