#pragma once

#include <cstdint>

// The firmware's low-voltage floor (T-2142, parent docs/BUGS.md BUG-040).
//
// Before this, nothing reacted to a draining cell at all: battery voltage was
// read to display and to log, never to act. A T5 S3 Pro ran its cell to 2577,
// 2656 and 2505 mV across two firmware versions, and each discharge was ended
// by hardware, not by us (parent docs/power-runs/run10-2026-12-07-card-history.csv).
//
// Platform-free on purpose: the decisions live here, the I/O (reading the cell,
// shedding a radio, sleeping) lives in main.cpp. test/low_voltage_ladder covers
// every branch below without a board.
//
// **Keyed on millivolts, never on percent.** The BQ27220's percentage is
// computed against a FullChargeCapacity that a gauge power loss resets to
// twice board A's cell (BUG-041), and the X4 has no gauge at all. Every board
// can read cell millivolts -- ADC on the X4, BQ27220 on the X3 and T5 S3 Pro,
// CW2017 VCELL on the X4 Pro -- so that is the one quantity the ladder can
// share across the line.
//
// **The shape is copied, not invented.** Meshtastic fires its low-battery deep
// sleep only once a reading has been below the last point of the board's OCV
// table (3100 mV by default) for more than ten readings in a row, 20 s apart,
// so eleven (src/Power.cpp updateLowVoltageCounter(), src/power.h
// LOW_VOLTAGE_SHUTDOWN_READINGS, commit 48167136). The BQ27220 raises its
// SYSDWN flag at 3150 mV held 2 s and clears it at 3250 mV (SLUUBD4A, data
// memory 0x9240-0x9243) -- a flag on its interrupt pin, not a cut. Both are: N
// samples in a row, then one transition, and a release above the trip.
namespace lowvolt {

enum class Rung : uint8_t {
  Ok = 0,
  Warn = 1,  // tell the rider, nothing else
  Shed = 2,  // drop the optional radio (LoRa); the position source stays
  Cut = 3,   // save state and sleep before hardware ends it for us
};

// Loaded terminal voltage, read on a running device.
//
// Why these numbers:
//  - kWarnMv is where the SDK's Li-ion table already puts 0 %
//    (freeink-sdk BatteryMonitor.cpp, the sag-headroom comment on the 3450 mV
//    anchor), so the warning and the empty icon agree.
//  - kCutMv sits 50 mV above the BQ27220's default SYSDWN set point and 100 mV
//    above Meshtastic's default cutoff (3100 mV; each board variant may set
//    its own table).
//  - Every rung is at least 600 mV above the 2.5 to 2.6 V where board A's
//    three discharges actually ended. What ends them -- a cell protection IC or
//    the charger's depletion threshold -- is still `[open]` in BUG-040, but no
//    candidate for it sits anywhere near 3.2 V, so the floor does not wait on
//    that answer.
//
// The cost of a cut this high is capacity left unused in a cold cell, whose
// loaded voltage sags several hundred mV below its rest voltage (board A, boot
// 330: 4180 to 3525 mV in one minute at sub-zero ambient). That is the safe
// failure: the rider loses the last minutes, the cell is not run into the
// floor.
constexpr uint16_t kWarnMv = 3450;
constexpr uint16_t kShedMv = 3350;
constexpr uint16_t kCutMv = 3200;

// A boot is refused below this. 100 mV above kCutMv -- the BQ27220's own
// SYSDWN hysteresis -- so a cell that tripped the cut under load and then
// rebounded a little at rest does not boot, run its load, sag and trip again
// within the minute. It is read at boot, at the lightest load the device ever
// has, which is why it may sit above kCutMv without refusing a healthy cell.
constexpr uint16_t kBootClearMv = 3300;

// One sample every kSampleMs, and a rung needs kSustainSamples below its
// threshold IN A ROW. One minute in all.
//
// A single sample is not enough because board A's own log shows a 648 mV step
// between two consecutive one-minute rows, and a panel refresh sags the cell
// for its whole waveform. One sample above the threshold restarts the count,
// so a sag that is only a refresh cannot add up to a rung.
constexpr uint32_t kSampleMs = 10000;
constexpr uint8_t kSustainSamples = 6;

// Readings outside this window are a failed read, not a cell. 0 is what every
// backend returns on a failed I2C read or on a board with no battery at all
// (HalPowerManager::getBatteryMillivolts). The lower bound sits well below the
// 2505 mV board A really logged, so a genuinely empty cell still counts -- the
// SDK's Picco path uses 2500 for its own "millivoltsKnown"
// (BatteryMonitor.cpp, readStatus), which would have thrown that row away.
constexpr uint16_t kPlausibleMinMv = 2000;
constexpr uint16_t kPlausibleMaxMv = 5000;

constexpr bool plausible(uint16_t mv) { return mv >= kPlausibleMinMv && mv <= kPlausibleMaxMv; }

constexpr uint16_t thresholdMv(Rung r) {
  return r == Rung::Warn ? kWarnMv : r == Rung::Shed ? kShedMv : r == Rung::Cut ? kCutMv : 0;
}

// Whether a boot should be refused. External power always wins: the cell is
// not what runs the device then, and a rider who plugs in a flat device must be
// able to use it at once. An implausible reading never refuses -- a board with
// no battery backend reads 0 and must boot.
constexpr bool bootRefused(uint16_t mv, bool externalPower) {
  return !externalPower && plausible(mv) && mv < kBootClearMv;
}

// What the cut does once the ladder or the boot guard has called it.
//
// Deep sleep is not off. The ESP32 sleeps, but everything else the board
// carries keeps drawing from the cell, and on a T5 S3 Pro that floor kept
// discharging board A until the hardware ended it, after which only USB brought
// the board back (parent docs/BUGS.md, BUG-040). The BQ25896's ship mode opens
// the battery FET instead: SYS goes to zero, and the cell feeds nothing but the
// charger's and the gauge's own quiescent current. The rider gets the board
// back with the power button, which on this board is wired to the charger's
// QON pin, or by plugging in (SLUSC76C 9.2.10.2).
enum class CutAction : uint8_t {
  DeepSleep = 0,
  ShipMode = 1,
};

// BQ25896 status bits the decision reads (SLUSC76C Table 17, REG0B; Table 23,
// REG11, both read off the datasheet 2026-12-08). Named here so the host test
// and main.cpp agree on one definition. REG0B bit 1 is reserved and always
// reads 1, so "no input" is never REG0B == 0.
constexpr uint8_t kReg0bVbusStatShift = 5;  // VBUS_STAT[2:0], 000 = no input
constexpr uint8_t kReg0bPgStat = 0x04;      // PG_STAT, 1 = power good
constexpr uint8_t kReg11VbusGd = 0x80;      // VBUS_GD, 1 = VBUS attached

// Whether the cut may open the battery FET.
//
// **Only with no input of any kind, and only on the charger's own word.**
// BATFET_DIS is honoured with VBUS present (parent docs/t5s3-power-path.md,
// measured 2026-09-12): the board would keep running off USB with the cell
// disconnected, and the cell would not charge while the bit stays set. So an
// input means deep sleep, and the decision does not use gpio.isUsbConnected():
// on this board that reads "charging", which is false for a terminated charge
// and for a cold cell under JEITA suspend, both with USB plugged in. Three
// bits must all say "no input", because no one of them is enough: VBUS_GD is
// set first, at poor-source qualification (SLUSC76C 9.2.3.2); PG_STAT only
// after input source type detection (9.2.3.3); and VBUS_STAT is left unchanged
// from its previous value when AUTO_DPDM_EN is off (9.2.3.3). Any one of them
// saying otherwise,
// or a failed read, falls back to deep sleep, which is today's behaviour and
// never strands a board.
constexpr CutAction cutAction(bool hasCharger, bool readsOk, uint8_t reg0b, uint8_t reg11) {
  if (!hasCharger || !readsOk) return CutAction::DeepSleep;
  const bool vbusStat = ((reg0b >> kReg0bVbusStatShift) & 0x07) != 0;
  const bool powerGood = (reg0b & kReg0bPgStat) != 0;
  const bool vbusGood = (reg11 & kReg11VbusGd) != 0;
  return (vbusStat || powerGood || vbusGood) ? CutAction::DeepSleep : CutAction::ShipMode;
}

class Ladder {
 public:
  // Feed one sample. Returns the rung the ladder stands on after it.
  //
  // **The ladder only climbs while on battery.** A rung, once reached, is not
  // released by the voltage coming back up: shedding load is *supposed* to
  // raise the terminal voltage, and a cell warming in a pocket does too, and
  // neither one put charge back. Releasing on that would warn, shed and
  // re-enable in a loop. Only external power releases it, because only that
  // changes what is feeding the device.
  //
  // External power also stops the sampling from counting at all: with an
  // input present the T5 S3 Pro's gauge reads the BQ25896's regulated node
  // near 4.2 V rather than the cell (parent docs/TODO.md, T-583), and on any
  // board the device is no longer running off the cell it is reading.
  Rung feed(uint16_t mv, bool externalPower) {
    if (externalPower) {
      reset();
      return rung_;
    }
    // A failed read neither counts nor resets. Resetting would let a flaky
    // bus hold the cut off indefinitely; counting would let it trip one.
    if (!plausible(mv)) return rung_;

    for (uint8_t i = 0; i < kRungs; ++i) {
      const Rung r = static_cast<Rung>(i + 1);
      if (mv < thresholdMv(r)) {
        if (below_[i] < 255) ++below_[i];
      } else {
        below_[i] = 0;
      }
    }
    // Highest rung that has held, so a cell that is already under every
    // threshold goes straight to Cut instead of warning first and cutting a
    // minute later.
    for (int i = kRungs - 1; i >= 0; --i) {
      const Rung r = static_cast<Rung>(i + 1);
      if (below_[i] >= kSustainSamples && static_cast<uint8_t>(r) > static_cast<uint8_t>(rung_)) {
        rung_ = r;
        break;
      }
    }
    return rung_;
  }

  Rung rung() const { return rung_; }

  // Consecutive samples below a rung's threshold, for the console's report.
  uint8_t below(Rung r) const { return r == Rung::Ok ? 0 : below_[static_cast<uint8_t>(r) - 1]; }

  void reset() {
    rung_ = Rung::Ok;
    for (auto& b : below_) b = 0;
  }

 private:
  static constexpr uint8_t kRungs = 3;
  Rung rung_ = Rung::Ok;
  uint8_t below_[kRungs] = {0, 0, 0};
};

// The rung the running device stands on, for PowerLog's `lv_rung` column.
// Defined in main.cpp, which owns the one ladder; not used by the host tests.
uint8_t currentRungForLog();

}  // namespace lowvolt
