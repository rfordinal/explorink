#include "LightSleepLab.h"

#if CONFIG_PM_ENABLE

#include <esp_pm.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <soc/usb_serial_jtag_struct.h>

#include <cstdio>

namespace LightSleepLab {
namespace {

// ---------------------------------------------------------------------------
// The correction that this file exists in its current shape for.
//
// `esp_pm.h` documents the light-sleep entry callback as a veto: "@return
// ESP_OK allow entry light sleep mode" (pinned ESP-IDF 5.5.2.260206,
// components/esp_pm/include/esp_pm.h:200-210). **The implementation ignores
// the return value.** `esp_pm_execute_enter_sleep_callbacks()` calls each
// callback and, on anything but ESP_OK, logs `has an err` and moves on
// (pm_impl.c:366-377); its caller `vApplicationSleep()` then sleeps anyway
// (pm_impl.c:844-870). There is no veto.
//
// Measured the hard way on board B, 2026-09-19: a first version of this file
// put the whole safety story in that callback -- a deadline and a forced-awake
// duty cycle -- armed sleep, and lost the board. The USB Serial/JTAG link went
// down with the first sleep and never came back; the hub port sat at
// `state=addressed`, which is a device that answers no descriptor. Recovery
// needed a cable.
//
// So the only two things that actually stop automatic light sleep are the two
// the power manager acts on itself:
//   1. esp_pm_configure() with light_sleep_enable = false;
//   2. a held ESP_PM_NO_LIGHT_SLEEP lock.
// Everything below is built on those. The callbacks are kept, but only as
// instrumentation -- they are still the one way to learn how long the chip
// actually slept.
// ---------------------------------------------------------------------------

// The callbacks run from the idle task inside esp_pm's own critical section,
// which serialises them against that core only; the guard task and the console
// task run wherever the scheduler puts them.
//
// **What is actually under this spinlock**: the four counters the callbacks
// write (sEntries, sSleptUs, sLongestUs, sWouldEntries/sWouldSleepUs) and the
// compare-and-set in holdAwake(). Those are the ones with two writers.
// sVetoUsb, sVetoWindow and sVetoDeadline are written by the guard task
// alone and read by whoever asks for stats, so they stay plain `volatile`:
// a torn read costs one wrong number in one printout. If a second writer
// ever appears they belong under the lock too.
portMUX_TYPE sMux = portMUX_INITIALIZER_UNLOCKED;

volatile uint32_t sEntries = 0;
volatile uint32_t sVetoDeadline = 0;
volatile uint32_t sVetoWindow = 0;
volatile uint32_t sVetoUsb = 0;
volatile uint32_t sWouldEntries = 0;
volatile uint64_t sWouldSleepUs = 0;
volatile uint64_t sSleptUs = 0;
volatile uint32_t sLongestUs = 0;
volatile int64_t sStatsFromUs = 0;

volatile int64_t sArmedUntilUs = 0;
volatile uint8_t sMode = static_cast<uint8_t>(ArmMode::Guarded);

// Starts true so the first second of life is the safe answer: a board that has
// not yet sampled the bus is treated as one with a computer on it.
volatile bool sUsbHost = true;
volatile bool sNoSleepHeld = false;
// Set once in begin(); read by arm(). False means no guard task exists.
volatile bool sGuardOk = false;

int sMinMhz = 80;
int sMaxMhz = 240;

esp_pm_lock_handle_t sNoSleep = nullptr;

esp_err_t enterCb(int64_t expectedUs, void*) {
  // Instrumentation only. This CANNOT refuse the sleep -- see the block above.
  portENTER_CRITICAL_SAFE(&sMux);
  sWouldEntries++;
  if (expectedUs > 0) sWouldSleepUs += static_cast<uint64_t>(expectedUs);
  portEXIT_CRITICAL_SAFE(&sMux);
  return ESP_OK;
}

// `actualUs` is the wall clock esp_pm spent around esp_light_sleep_start(), and
// it is measured whether or not that call returned ESP_OK (pinned ESP-IDF
// pm_impl.c:866-873). So a sleep the chip refused at the last moment still
// lands here with a small positive number: `entries` is "attempts the manager
// carried through", not "sleeps the hardware completed", and a few hundred
// microseconds of them are inside `slept_ms`. Nothing in the callback contract
// distinguishes the two -- esp_pm_dump_locks' own reject counter needs
// CONFIG_PM_PROFILING and is not exposed per sleep.
esp_err_t exitCb(int64_t actualUs, void*) {
  if (actualUs > 0) {
    portENTER_CRITICAL_SAFE(&sMux);
    sEntries++;
    sSleptUs += static_cast<uint64_t>(actualUs);
    if (actualUs > static_cast<int64_t>(sLongestUs)) sLongestUs = static_cast<uint32_t>(actualUs);
    portEXIT_CRITICAL_SAFE(&sMux);
  }
  return ESP_OK;
}

// Both the guard task and the console task reconfigure the manager, and
// esp_pm_configure() does part of its work (sleep_cpu_configure, retention
// allocation) outside its own critical section -- pm_impl.c:505-507, before
// the portENTER_CRITICAL at :508. Nothing documents it as reentrant, so one
// mutex serialises every call this file makes. A plain mutex, not the
// spinlock: esp_pm_configure can block.
SemaphoreHandle_t sConfigMutex = nullptr;

bool applyPm(bool lightSleep) {
  esp_pm_config_t cfg = {};
  cfg.max_freq_mhz = sMaxMhz;
  cfg.min_freq_mhz = sMinMhz;
  cfg.light_sleep_enable = lightSleep;
  if (sConfigMutex) xSemaphoreTake(sConfigMutex, portMAX_DELAY);
  const bool ok = esp_pm_configure(&cfg) == ESP_OK;
  if (sConfigMutex) xSemaphoreGive(sConfigMutex);
  return ok;
}

// Compare-and-set under the spinlock. Two tasks call this -- the guard every
// second and the console inside arm()/disarm() -- and a plain check-then-act
// loses either way round: two acquires leave the lock counted at 2 (esp_pm
// locks are counted, pm_locks.c:107), so one release never frees it and the
// board silently never sleeps again while the status line still says
// nosleep=0.
void holdAwake(bool hold) {
  if (!sNoSleep) return;
  // The lock call is INSIDE the critical section, not after it. With the flag
  // guarded and the lock left outside, two tasks on two cores can interleave
  // between the two -- the console flips the flag to true and is preempted
  // before acquiring, the guard flips it back to false and releases a lock
  // whose count is 0, then the console acquires -- and the board ends up
  // holding a lock it believes it released, or counted at 2 with one release
  // owing. Either way it never light-sleeps again while printStatus says
  // nosleep=0, which is the exact failure this function exists to prevent.
  //
  // Nesting is legal: esp_pm_lock_acquire/release are IRAM_ATTR and take
  // their own spinlock with portENTER_CRITICAL_SAFE (pinned ESP-IDF
  // pm_locks.c:96-133), so calling them with interrupts already disabled is
  // what that variant is for.
  portENTER_CRITICAL(&sMux);
  if (hold != sNoSleepHeld) {
    sNoSleepHeld = hold;
    if (hold) {
      esp_pm_lock_acquire(sNoSleep);
    } else {
      esp_pm_lock_release(sNoSleep);
    }
  }
  portEXIT_CRITICAL(&sMux);
}

// The guard runs in its own task rather than in loop(). loop() is application
// code that can block for a whole panel refresh, and the one thing this task
// must never be late for is putting the board back on USB.
[[noreturn]] void guardTask(void*) {
  uint32_t lastSof = 0;
  uint32_t quietSeconds = 0;
  for (;;) {
    // One sample per second, and this delay is load-bearing twice over. It is
    // the first statement in the loop because every `continue` below has to
    // wait too.
    //
    // 1) The SOF index steps once per millisecond, so two reads taken back to
    //    back are almost always equal -- the guard would answer "no host" with
    //    a computer plugged in, and Guarded would silently behave as Force.
    //    That is the mode that cost board B on 2026-09-19.
    // 2) A priority-5 task that never blocks starves the idle task, and
    //    tickless idle is an idle-task behaviour (pm_impl.c's
    //    vApplicationSleep is called from it). A spinning guard makes light
    //    sleep impossible on that core, which is the thing being measured.
    vTaskDelay(pdMS_TO_TICKS(1000));

    const uint32_t sof = USB_SERIAL_JTAG.fram_num.sof_frame_index;
    const bool ticking = (sof != lastSof);
    lastSof = sof;
    sUsbHost = ticking;

    const int64_t now = esp_timer_get_time();
    const bool armed = sArmedUntilUs != 0;
    if (armed && now >= sArmedUntilUs) {
      sArmedUntilUs = 0;
      applyPm(false);
      holdAwake(false);
      sVetoDeadline++;
      Serial.println("PM:disarm deadline");
      quietSeconds = 0;
      // The deadline is the last line of defence, so it also has to hand the
      // board back to whoever was watching. While armed, the forced-awake
      // window re-presents us every 15 s; after a disarm nothing does, so a
      // host that gave up during the arm would stay given up with the board
      // fully awake and apparently dead. One attach is cheap and only happens
      // when no SOF has been seen.
      if (!ticking) usbReplug(200);
      lastSof = USB_SERIAL_JTAG.fram_num.sof_frame_index;
      continue;
    }

    if (!armed) {
      holdAwake(false);
      quietSeconds = 0;
      continue;
    }

    const ArmMode mode = static_cast<ArmMode>(sMode);
    if (mode == ArmMode::Guarded && ticking) {
      // A computer is on the line: never sleep. This is the guard whose
      // absence cost a board, and it is a lock rather than a callback because
      // only the lock is honoured.
      holdAwake(true);
      sVetoUsb++;
      quietSeconds = 0;
      continue;
    }

    // Forced-awake window, phase-locked to uptime, so a host always has a slot
    // within kWindowPeriodMs even while sleep is armed.
    const uint32_t phaseMs = static_cast<uint32_t>((now / 1000) % kWindowPeriodMs);
    const bool inWindow = phaseMs < kAwakeWindowMs;
    holdAwake(inWindow);
    if (inWindow) {
      sVetoWindow++;
      // A host that gave up on this port never retries it; only a fresh attach
      // does. If nothing has ticked for a while, present ourselves again.
      if (!ticking && ++quietSeconds >= 8) {
        quietSeconds = 0;
        usbReplug(200);
      }
    }
  }
}

}  // namespace

bool usbHostPresent() { return sUsbHost; }

void usbReplug(uint32_t ms) {
  // Dropping the D+ pull-up looks to the host exactly like the cable being
  // pulled and pushed back in, so enumeration starts over against a chip that
  // is awake now. Same three register fields on the S3 as on the C3
  // (soc/esp32s3/register/soc/usb_serial_jtag_struct.h:111-117).
  USB_SERIAL_JTAG.conf0.pad_pull_override = 1;
  USB_SERIAL_JTAG.conf0.dp_pullup = 0;
  vTaskDelay(pdMS_TO_TICKS(ms ? ms : 200));
  USB_SERIAL_JTAG.conf0.dp_pullup = 1;
  USB_SERIAL_JTAG.conf0.pad_pull_override = 0;
}

void begin() {
  static esp_pm_sleep_cbs_register_config_t cbs = {};
  cbs.enter_cb = &enterCb;
  cbs.exit_cb = &exitCb;
  cbs.enter_cb_prior = 1;
  cbs.exit_cb_prior = 1;
  const esp_err_t rc = esp_pm_light_sleep_register_cbs(&cbs);
  sConfigMutex = xSemaphoreCreateMutex();
  // Both of these are checked, and arm() refuses without them, because either
  // failure turns Guarded into Force -- the mode that cost board B. Without
  // the lock, holdAwake() is a no-op and "never sleep while a computer is on
  // the line" silently stops being true; without the guard task, nothing
  // disarms, nothing holds the awake window, and nothing puts USB back.
  const esp_err_t lockRc = esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "pmlab_awake", &sNoSleep);
  sStatsFromUs = esp_timer_get_time();
  const bool ok = applyPm(false);
  // Priority above the application so the return to USB is never queued behind
  // a panel refresh. Small stack: it reads two registers and prints rarely.
  sGuardOk = xTaskCreate(&guardTask, "pmguard", 3072, nullptr, 5, nullptr) == pdPASS;
  Serial.printf("PM:begin cbs_rc=%d lock_rc=%d dfs=%d/%d pm_ok=%d guard=%d note=enter_cb_is_not_a_veto\n",
                static_cast<int>(rc), static_cast<int>(lockRc), sMinMhz, sMaxMhz, ok ? 1 : 0,
                sGuardOk ? 1 : 0);
}

uint32_t arm(uint32_t seconds, ArmMode mode) {
  // Refuse rather than arm something nothing can stop or disarm. See begin().
  if (!sNoSleep || !sGuardOk) {
    Serial.printf("PM:refused arm -- lock=%d guard=%d\n", sNoSleep ? 1 : 0, sGuardOk ? 1 : 0);
    return 0;
  }
  if (seconds > kMaxArmSeconds) seconds = kMaxArmSeconds;
  if (seconds == 0) {
    disarm("arm 0");
    return 0;
  }
  sMode = static_cast<uint8_t>(mode);
  // Hold the board awake across the arm itself, and let the guard decide on
  // its next tick. The guard samples once a second, so between the
  // esp_pm_configure() below and that tick there is up to a second in which
  // nothing refuses -- measured on board B 2026-12-05: a 30 s Guarded arm with
  // a cable attached slept 14 times for 662 ms while every one of the 30 later
  // ticks refused. That the 14 fall inside that first second is a reading of
  // this code rather than an observation -- nothing timestamps an entry -- but
  // it is what 662 ms of 47 ms sleeps against one veto a second fits. Guarded
  // has to mean
  // "a computer on the line is never slept through", including the first
  // second of it.
  // Order matters, and this order is the fixed one: armed first, then held,
  // then sleeping enabled. With the hold taken before sArmedUntilUs is set, a
  // guard tick landing between the two reads armed == false, takes its
  // not-armed branch and calls holdAwake(false) -- dropping the hold that was
  // just taken, and reopening the first-second hole this whole block closes.
  sArmedUntilUs = esp_timer_get_time() + static_cast<int64_t>(seconds) * 1000000LL;
  holdAwake(true);
  applyPm(true);
  return seconds;
}

void disarm(const char* why) {
  sArmedUntilUs = 0;
  applyPm(false);
  holdAwake(false);
  Serial.printf("PM:disarm %s\n", why ? why : "");
}

void tick() { /* the guard task owns the policy; loop() has nothing to do */ }

// Plain uint32_t: written by the console task, read by the loop task, and a
// torn read would cost one wrong delay and nothing else.
uint32_t sIdleLoopDelayMs = 50;
uint32_t idleLoopDelayMs() { return sIdleLoopDelayMs; }
void setIdleLoopDelayMs(uint32_t ms) {
  if (ms < 1) ms = 1;
  if (ms > 5000) ms = 5000;  // a console that cannot be answered is a lost board
  sIdleLoopDelayMs = ms;
}

bool setDfs(int minMhz, int maxMhz) {
  if (minMhz <= 0 || maxMhz < minMhz) return false;
  const int prevMin = sMinMhz, prevMax = sMaxMhz;
  sMinMhz = minMhz;
  sMaxMhz = maxMhz;
  if (applyPm(sArmedUntilUs != 0)) return true;
  sMinMhz = prevMin;
  sMaxMhz = prevMax;
  applyPm(sArmedUntilUs != 0);
  return false;
}

Stats stats() {
  Stats s = {};
  s.entries = sEntries;
  s.vetoDeadline = sVetoDeadline;
  s.vetoWindow = sVetoWindow;
  s.vetoUsb = sVetoUsb;
  s.wouldEntries = sWouldEntries;
  s.wouldSleepUs = sWouldSleepUs;
  s.usbHost = sUsbHost;
  s.sleptUs = sSleptUs;
  s.longestUs = sLongestUs;
  const int64_t now = esp_timer_get_time();
  s.windowUs = static_cast<uint64_t>(now - sStatsFromUs);
  s.armed = sArmedUntilUs != 0;
  // Clamped: between the deadline passing and the guard's next tick the
  // difference is negative, and the cast printed left_ms as about 4.29e9.
  const int64_t leftUs = s.armed ? (sArmedUntilUs - now) : 0;
  s.armLeftMs = leftUs > 0 ? static_cast<uint32_t>(leftUs / 1000) : 0;
  return s;
}

void resetStats() {
  sEntries = 0;
  sVetoDeadline = 0;
  sVetoWindow = 0;
  sVetoUsb = 0;
  sWouldEntries = 0;
  sWouldSleepUs = 0;
  sSleptUs = 0;
  sLongestUs = 0;
  sStatsFromUs = esp_timer_get_time();
}

void printStatus(Print& out) {
  const Stats s = stats();
  esp_pm_config_t cfg = {};
  esp_pm_get_configuration(&cfg);
  const uint32_t permille = s.windowUs ? static_cast<uint32_t>((s.sleptUs * 1000ULL) / s.windowUs) : 0;
  out.printf(
      "PM:armed=%d mode=%u left_ms=%lu usbhost=%d nosleep=%d dfs=%d/%d ls_cfg=%d entries=%lu slept_ms=%lu "
      "window_ms=%lu resid_permille=%lu longest_ms=%lu offers=%lu offered_ms=%lu veto_usb=%lu veto_window=%lu "
      "veto_deadline=%lu\n",
      s.armed ? 1 : 0, static_cast<unsigned>(sMode), static_cast<unsigned long>(s.armLeftMs), s.usbHost ? 1 : 0,
      sNoSleepHeld ? 1 : 0, cfg.min_freq_mhz, cfg.max_freq_mhz, cfg.light_sleep_enable ? 1 : 0,
      static_cast<unsigned long>(s.entries), static_cast<unsigned long>(s.sleptUs / 1000ULL),
      static_cast<unsigned long>(s.windowUs / 1000ULL), static_cast<unsigned long>(permille),
      static_cast<unsigned long>(s.longestUs / 1000UL), static_cast<unsigned long>(s.wouldEntries),
      static_cast<unsigned long>(s.wouldSleepUs / 1000ULL), static_cast<unsigned long>(s.vetoUsb),
      static_cast<unsigned long>(s.vetoWindow), static_cast<unsigned long>(s.vetoDeadline));
}

void dumpLocks(Print& out) {
  out.println("PM:locks follow on stdout");
  esp_pm_dump_locks(stdout);
  fflush(stdout);
}

}  // namespace LightSleepLab

#else  // !CONFIG_PM_ENABLE

namespace LightSleepLab {
void begin() { Serial.println("PM:begin unavailable (CONFIG_PM_ENABLE off)"); }
void tick() {}
uint32_t idleLoopDelayMs() { return 50; }
void setIdleLoopDelayMs(uint32_t) {}
uint32_t arm(uint32_t, ArmMode) { return 0; }
void disarm(const char*) {}
bool usbHostPresent() { return true; }
void usbReplug(uint32_t) {}
bool setDfs(int, int) { return false; }
Stats stats() { return Stats{}; }
void resetStats() {}
void printStatus(Print& out) { out.println("PM:unavailable CONFIG_PM_ENABLE=0"); }
void dumpLocks(Print& out) { out.println("PM:unavailable CONFIG_PM_ENABLE=0"); }
}  // namespace LightSleepLab

#endif  // CONFIG_PM_ENABLE
