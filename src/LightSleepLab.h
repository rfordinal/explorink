#pragma once

// Light-sleep bring-up instrument. Answers "does this chip sleep, for how long,
// and what stops it" without an external meter -- the question T-2033 stage A
// opens and the one an overnight run with no human on site has to answer from
// the board's own counters.
//
// **Why an instrument and not just the feature.** Automatic light sleep is a
// state the chip enters on its own, from the idle task, when nothing is
// runnable and no PM lock is held. Nothing on the outside says whether it
// happened: the console looks identical, the screen looks identical, and the
// only external witness is a current meter. With `esp_pm_light_sleep_register_cbs`
// the power manager tells us directly -- the exit callback is handed the actual
// sleep time in microseconds (ESP-IDF `components/esp_pm/include/esp_pm.h:200-244`,
// pinned 5.5.2.260206). Summed against wall clock that is residency, and
// residency is what the saving is proportional to. Linux's cpuidle exposes the
// same pair (`/sys/devices/system/cpu/cpu0/cpuidle/state*/time` and `/usage`)
// and for the same reason: a sleep state that cannot be counted cannot be
// tuned.
//
// **Why the safety is a PM lock and not the entry callback.** The header for
// that callback documents a veto -- "@return ESP_OK allow entry light sleep
// mode" -- and the pinned ESP-IDF does not implement one: the return value is
// logged and discarded, and the caller sleeps anyway (pm_impl.c:366-377 and
// :844-870, 5.5.2.260206). A first version of this file believed the header
// and lost board B on 2026-09-19. The two mechanisms the manager does honour
// are `esp_pm_configure(light_sleep_enable=false)` and a held
// ESP_PM_NO_LIGHT_SLEEP lock, so the policy is built on those and the
// callbacks are instrumentation only. LightSleepLab.cpp has the full account.
//
// **What light sleep actually does to USB here, which is worse than "gated".**
// The S3 defines SOC_USB_SERIAL_JTAG_SUPPORTED and does NOT define
// SOC_USB_SERIAL_JTAG_SUPPORT_LIGHT_SLEEP (pinned ESP-IDF
// components/soc/esp32s3/include/soc/soc_caps.h:47), so every light sleep
// takes the branch at components/esp_hw_support/sleep_modes.c:726-729 and
// calls sleep_console_usj_pad_backup_and_disable(), which turns the USB PHY
// pad and its bus clock off (sleep_console.c:33-35) and restores them on
// wake. The host does not see a quiet device: it sees the cable come out and
// go back in, at whatever rate the chip is sleeping -- and the manager will
// sleep for any idle gap at or above configEXPECTED_IDLE_TIME_BEFORE_SLEEP,
// which is milliseconds. That is the `state=addressed` the board died in on
// 2026-09-19, and it is why the guard has to prevent the sleeps rather than
// repair the link afterwards.
//
// **The hole this leaves in Guarded, measured nowhere and reasoned here**: the
// guard decides from the host's start-of-frame counter, and a cable plugged in
// *during* a sleep phase may never get far enough into enumeration to start
// sending frames before the pad goes away again. Guarded is sound when a host
// is already on the line at arm time -- the case it exists for -- and is not a
// promise that a board already sleeping will notice a new cable.
//
// **Why the policy runs in its own task.** This board is flashed and driven
// over the S3's native USB Serial/JTAG, which that sleep path takes away.
// A board that sleeps with nobody in the room is a board no host can reach --
// not by console, not by esptool, and there is no external UART bridge here.
// The guard task must put USB back on time, and `loop()` can block for a whole
// panel refresh, so the guard does not live there.
//
// Everything here is bring-up scaffolding behind ENABLE_PM_CMD. It is not the
// shipped policy; T-2033's plan doc (parent repo `docs/tasks/T-2033.md`) has
// what the shipped one has to carry.

#include <Arduino.h>

#include <cstdint>

namespace LightSleepLab {

// Hard ceiling on one arm, seconds. A console that asks for longer gets this.
// Chosen so an unattended board is reachable again within five minutes of any
// mistake, including one in this file.
inline constexpr uint32_t kMaxArmSeconds = 300;

// The forced-awake duty cycle held for the whole time sleep is armed: awake for
// kAwakeWindowMs out of every kWindowPeriodMs. Sized so a host that starts
// talking at the worst possible moment waits under a quarter minute, and so
// esptool's own connect retry loop overlaps at least one window.
inline constexpr uint32_t kAwakeWindowMs = 3000;
inline constexpr uint32_t kWindowPeriodMs = 15000;

// What an arm is allowed to do. The distinction exists because one of these
// costs a board for the night and the other cannot.
//
// Measured here 2026-09-19: an unguarded arm on board B took the USB Serial/
// JTAG link away and it never came back. The hub port sat at `state=addressed`
// -- the chip presents itself electrically and answers no descriptor -- and
// nothing short of a cable replug or a root-level port power cycle recovers
// it. A deadline in the sleep-entry callback does not help: it stops the chip
// sleeping again, and the host has already given up by then. The guard that
// was missing is the one Flowe OS carries, and it is not a deadline, it is
// "do not sleep at all while a computer is on the line".
//
// A third mode was designed and removed, 2026-12-05: a Probe that never slept
// and counted what the manager WOULD have slept, read off the entry callback.
// It cannot exist. The entry callbacks run inside `vApplicationSleep()` only
// after `should_skip_light_sleep()` has already said yes, and that function
// returns early whenever the mode is not PM_MODE_LIGHT_SLEEP -- which is
// exactly what a held ESP_PM_NO_LIGHT_SLEEP lock forces (pinned ESP-IDF
// 5.5.2.260206, pm_impl.c:829-834 and :844-857). A board that is kept awake
// offers nothing to count. Guarded with a cable attached is the safe mode,
// and it reports its refusals as `veto_usb` instead.
enum class ArmMode : uint8_t {
  // Real sleep, but the guard task holds the board awake while a USB host is
  // polling -- a lock, not a callback, for the reason in the block above.
  // Safe on a bench: pull the cable and it sleeps, plug it in and it does not.
  Guarded,
  // Real sleep, USB guard ignored. This is the mode that cost a board.
  // Only with a human who can reach the cable.
  Force,
};

struct Stats {
  // The three veto counters count GUARD TASK TICKS, one a second, not refused
  // sleep entries -- the guard cannot see an entry it prevented, because a
  // held lock stops the manager before the callbacks run. So `vetoUsb = 30`
  // means "a host was on the line for 30 seconds", not "30 sleeps refused".
  uint32_t entries;        // sleeps the manager actually completed
  uint32_t vetoDeadline;   // ticks on which the arm had expired
  uint32_t vetoWindow;     // ticks spent inside a forced-awake window
  uint32_t vetoUsb;        // ticks on which a USB host was polling
  // Every offer, not only the refused ones: the manager calls the enter
  // callback before it checks the gap is long enough to be worth sleeping
  // (pinned ESP-IDF pm_impl.c:861), so offers exceed entries even with
  // nothing refusing.
  uint32_t wouldEntries;   // sleeps the manager offered
  uint64_t wouldSleepUs;   // summed expected sleep time of those offers
  bool usbHost;            // a host was polling within the last second
  uint64_t sleptUs;        // summed actual sleep time
  uint32_t longestUs;      // longest single sleep
  uint64_t windowUs;       // wall clock the stats cover
  bool armed;
  uint32_t armLeftMs;
};

// Registers the callbacks. Light sleep itself stays OFF -- boot never arms it,
// and no arm is ever persisted, so a reset is always a way back to a fully
// awake board.
void begin();

// Called from loop(), and deliberately empty: the guard task owns the whole
// policy, because loop() can block for a panel refresh and the one thing the
// policy must never be late for is putting the board back on USB. Kept as a
// call site so a future policy that does belong in loop() has somewhere to go.
void tick();

// Arm for `seconds`, clamped to kMaxArmSeconds. Returns the seconds armed.
uint32_t arm(uint32_t seconds, ArmMode mode);

// True while the host's SOF frames are still arriving. A computer issues a
// start-of-frame every millisecond and the USB Serial/JTAG peripheral counts
// them in hardware whether or not anything has the port open, so this answers
// "is a computer on the line" without a VBUS pin and without a driver
// (ESP-IDF soc/esp32s3/register/soc/usb_serial_jtag_struct.h:153, the same
// field Flowe OS reads on the C3).
bool usbHostPresent();

// Drop the USB D+ pull-up for `ms`, which a host reads as the cable being
// pulled and pushed back in. The recovery for exactly what happened on
// 2026-09-19: a host that has given up on a port never retries it by itself,
// only a fresh attach starts enumeration again.
void usbReplug(uint32_t ms);
void disarm(const char* why);

// The idle pacing of the Arduino loop task, in milliseconds, and the one
// number that bounds how long this chip may sleep at a time.
//
// `loop()` ends in a delay -- 10 ms normally, 50 ms once nothing has happened
// for IDLE_POWER_SAVING_MS -- so the loop task asks to be woken 20 times a
// second and no light sleep can outlast the gap. It shows up in every run as
// `longest_ms=50`, in every state, on every binary: the cap is ours, not the
// chip's.
//
// Raising it is the parked-state lever. It costs input latency in exactly the
// same proportion, which on this board is affordable only because its two
// real keys are GPIOs and the S3 wakes from GPIO -- a parked device can hold
// a one-second loop and still answer a press at once. That wake path is not
// built yet, so treat a large value as a bench instrument rather than a
// setting.
uint32_t idleLoopDelayMs();
void setIdleLoopDelayMs(uint32_t ms);

// Dynamic frequency scaling, live. Under CONFIG_PM_ENABLE the power manager
// owns the clock, so HalPowerManager's setCpuFrequencyMhz path is no longer
// the thing that decides it -- see the note in HalPowerManager.h about MSPI
// timing, which esp_pm handles and a raw frequency set does not
// (`components/esp_pm/pm_impl.c:708` calls
// esp_clk_utils_mspi_speed_mode_sync_before_cpu_freq_switching).
bool setDfs(int minMhz, int maxMhz);

Stats stats();
void resetStats();
void printStatus(Print& out);
void dumpLocks(Print& out);

}  // namespace LightSleepLab
