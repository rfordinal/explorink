#include <gtest/gtest.h>

#include "LowVoltageLadder.h"

using lowvolt::Ladder;
using lowvolt::Rung;

namespace {

// Feeds the same sample n times and returns the rung after the last one.
Rung feedN(Ladder& l, uint16_t mv, int n, bool ext = false) {
  Rung r = l.rung();
  for (int i = 0; i < n; ++i) r = l.feed(mv, ext);
  return r;
}

}  // namespace

TEST(LowVoltageLadder, HealthyCellStaysOk) {
  Ladder l;
  EXPECT_EQ(feedN(l, 3900, 100), Rung::Ok);
}

TEST(LowVoltageLadder, RungNeedsTheWholeSustainWindow) {
  Ladder l;
  EXPECT_EQ(feedN(l, 3400, lowvolt::kSustainSamples - 1), Rung::Ok);
  EXPECT_EQ(l.feed(3400, false), Rung::Warn);
}

TEST(LowVoltageLadder, OneSampleAboveRestartsTheCount) {
  // A refresh sag is a dip, not a level: it must never add up to a rung.
  Ladder l;
  for (int i = 0; i < 20; ++i) {
    feedN(l, 3100, lowvolt::kSustainSamples - 1);
    EXPECT_EQ(l.feed(3800, false), Rung::Ok);
  }
}

TEST(LowVoltageLadder, ThresholdIsStrictlyBelow) {
  Ladder l;
  EXPECT_EQ(feedN(l, lowvolt::kWarnMv, 50), Rung::Ok);
  EXPECT_EQ(feedN(l, lowvolt::kWarnMv - 1, lowvolt::kSustainSamples), Rung::Warn);
}

TEST(LowVoltageLadder, ClimbsInOrderOnASlowDischarge) {
  Ladder l;
  EXPECT_EQ(feedN(l, 3420, lowvolt::kSustainSamples), Rung::Warn);
  EXPECT_EQ(feedN(l, 3300, lowvolt::kSustainSamples), Rung::Shed);
  EXPECT_EQ(feedN(l, 3150, lowvolt::kSustainSamples), Rung::Cut);
}

TEST(LowVoltageLadder, AlreadyBelowEverythingGoesStraightToCut) {
  // A board that boots on battery at a voltage below the cut (the boot guard
  // missed it, or the load sagged it) must not warn first and cut a minute
  // later.
  Ladder l;
  EXPECT_EQ(feedN(l, 3000, lowvolt::kSustainSamples - 1), Rung::Ok);
  EXPECT_EQ(l.feed(3000, false), Rung::Cut);
}

TEST(LowVoltageLadder, VoltageRecoveryDoesNotRelease) {
  Ladder l;
  feedN(l, 3300, lowvolt::kSustainSamples);
  ASSERT_EQ(l.rung(), Rung::Shed);
  EXPECT_EQ(feedN(l, 3700, 100), Rung::Shed);
}

TEST(LowVoltageLadder, ExternalPowerReleasesAndStopsCounting) {
  Ladder l;
  feedN(l, 3300, lowvolt::kSustainSamples);
  ASSERT_EQ(l.rung(), Rung::Shed);
  EXPECT_EQ(l.feed(3100, true), Rung::Ok);
  // Even a low reading counts for nothing while powered.
  EXPECT_EQ(feedN(l, 3100, 50, /*ext=*/true), Rung::Ok);
  EXPECT_EQ(l.below(Rung::Cut), 0);
  // And the count starts from zero once the input goes away.
  EXPECT_EQ(feedN(l, 3100, lowvolt::kSustainSamples - 1), Rung::Ok);
  EXPECT_EQ(l.feed(3100, false), Rung::Cut);
}

TEST(LowVoltageLadder, FailedReadNeitherCountsNorResets) {
  Ladder l;
  feedN(l, 3100, lowvolt::kSustainSamples - 1);
  EXPECT_EQ(feedN(l, 0, 50), Rung::Ok);
  EXPECT_EQ(l.below(Rung::Cut), lowvolt::kSustainSamples - 1);
  EXPECT_EQ(l.feed(3100, false), Rung::Cut);
}

TEST(LowVoltageLadder, ImplausibleHighReadIgnored) {
  Ladder l;
  feedN(l, 3100, lowvolt::kSustainSamples - 1);
  l.feed(65535, false);
  EXPECT_EQ(l.feed(3100, false), Rung::Cut);
}

TEST(LowVoltageLadder, BoardAsRealEmptyCellIsPlausible) {
  // 2505 mV is what board A actually logged before hardware ended it.
  EXPECT_TRUE(lowvolt::plausible(2505));
  Ladder l;
  EXPECT_EQ(feedN(l, 2505, lowvolt::kSustainSamples), Rung::Cut);
}

TEST(LowVoltageLadder, CounterSaturates) {
  Ladder l;
  feedN(l, 3400, 1000);
  EXPECT_EQ(l.below(Rung::Warn), 255);
  EXPECT_EQ(l.rung(), Rung::Warn);
}

TEST(LowVoltageLadder, ThresholdsAreOrdered) {
  static_assert(lowvolt::kWarnMv > lowvolt::kShedMv);
  static_assert(lowvolt::kShedMv > lowvolt::kCutMv);
  static_assert(lowvolt::kBootClearMv > lowvolt::kCutMv, "boot must clear above the cut, or a rebound boot-loops");
  // Board A's discharges ended at 2.5 to 2.6 V; the cut must sit clear of that.
  static_assert(lowvolt::kCutMv >= 2600 + 500);
  SUCCEED();
}

TEST(LowVoltageBootGuard, RefusesOnlyALowCellOnBattery) {
  EXPECT_TRUE(lowvolt::bootRefused(3250, false));
  EXPECT_FALSE(lowvolt::bootRefused(lowvolt::kBootClearMv, false));
  EXPECT_FALSE(lowvolt::bootRefused(3900, false));
}

TEST(LowVoltageBootGuard, ExternalPowerAlwaysBoots) { EXPECT_FALSE(lowvolt::bootRefused(2600, true)); }

TEST(LowVoltageBootGuard, NoBatteryBackendBoots) {
  // getBatteryMillivolts() answers 0 on a board with no battery, or a failed read.
  EXPECT_FALSE(lowvolt::bootRefused(0, false));
}

TEST(LowVoltageBootGuard, CutThenReboundDoesNotBoot) {
  // Cut under load at just under kCutMv, rebound at rest by less than the
  // hysteresis: the next power press must be refused, not boot into a load
  // that trips the cut again.
  EXPECT_TRUE(lowvolt::bootRefused(lowvolt::kCutMv + 50, false));
}

// ---- The cut's action: ship mode only on a charger that reports no input ----

using lowvolt::CutAction;
using lowvolt::cutAction;

namespace {
// REG0B / REG11 as the charger reports them on battery alone: VBUS_STAT 000,
// PG_STAT 0, VBUS_GD 0. CHRG_STAT and the low bits are set to show they are
// ignored.
constexpr uint8_t kReg0bBatteryOnly = 0x1B;  // 000 11 0 1 1
constexpr uint8_t kReg11BatteryOnly = 0x00;
}  // namespace

TEST(LowVoltageCut, BatteryOnlyIsShipMode) {
  EXPECT_EQ(cutAction(true, true, kReg0bBatteryOnly, kReg11BatteryOnly), CutAction::ShipMode);
  EXPECT_EQ(cutAction(true, true, 0x00, 0x00), CutAction::ShipMode);
  // VBUSV in REG11's low bits is a reading, not an attach flag.
  EXPECT_EQ(cutAction(true, true, 0x00, 0x7F), CutAction::ShipMode);
}

TEST(LowVoltageCut, NoChargerIsDeepSleep) {
  // X4, X4 Pro, X3: no BQ25896, deep sleep stays the cut.
  EXPECT_EQ(cutAction(false, true, 0x00, 0x00), CutAction::DeepSleep);
}

TEST(LowVoltageCut, FailedReadIsDeepSleep) {
  // An unknown input state must never open the battery FET.
  EXPECT_EQ(cutAction(true, false, 0x00, 0x00), CutAction::DeepSleep);
}

TEST(LowVoltageCut, AnyVbusStatIsDeepSleep) {
  // 001 SDP host, 010 adapter, 111 OTG, and the reserved codes.
  for (uint8_t stat = 1; stat < 8; ++stat) {
    const uint8_t reg0b = static_cast<uint8_t>(stat << 5);
    EXPECT_EQ(cutAction(true, true, reg0b, 0x00), CutAction::DeepSleep) << "VBUS_STAT=" << int(stat);
  }
}

TEST(LowVoltageCut, PowerGoodAloneIsDeepSleep) {
  // A terminated charge or a JEITA-suspended one still reports PG with USB in,
  // and is exactly the case gpio.isUsbConnected() misses.
  EXPECT_EQ(cutAction(true, true, lowvolt::kReg0bPgStat, 0x00), CutAction::DeepSleep);
}

TEST(LowVoltageCut, VbusGoodAloneIsDeepSleep) {
  // Input detection not finished yet: VBUS_STAT still 000, VBUS_GD already 1.
  EXPECT_EQ(cutAction(true, true, 0x00, lowvolt::kReg11VbusGd), CutAction::DeepSleep);
}
