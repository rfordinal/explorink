#include "DebugTouchLog.h"

#ifdef ENABLE_TOUCHLOG_CMD

#include <Arduino.h>
#include <BoardConfig.h>
#include <Wire.h>

#include <cstdlib>
#include <cstring>

#if defined(__XTENSA__)
#include <esp_cpu_utils.h>
#include <esp_debug_helpers.h>
#include <esp_memory_utils.h>
#include <esp_private/freertos_debug.h>
#include <esp_rom_sys.h>
#include <xtensa_context.h>
#endif

namespace DebugTouchLog {
namespace {

constexpr uint16_t kStatusReg = 0x814E;

// Ceilings, not tuning. Eight seconds is long enough for the slowest thing being
// measured (a windowed panel refresh costs about 1,081 ms, docs/map-follow.md)
// with room to tap during it, and short enough that a stuck capture is over
// before anyone reaches for the cable. 1 ms is below the controller's own
// reporting period at any configured refresh rate, so nothing is gained by
// allowing less.
constexpr uint32_t kMaxDurationMs = 8000;
constexpr uint32_t kMinIntervalUs = 1000;

// One sample. Packed because the count is what decides whether this fits: at the
// 1 ms floor an eight-second capture is 8,000 of them, and 48 kB of heap on a C3
// is not available. At 6 bytes it is 48 kB too -- so the sample cap below, not
// this struct, is what keeps it affordable.
struct __attribute__((packed)) Sample {
  uint32_t us;
  uint8_t status;
  uint8_t intLevel;
  // First contact's coordinates, 0xFFFF when the frame reported none. Added
  // 2026-09-14: the status byte alone cannot tell a finger on the capacitive
  // home key from a finger on the glass, and a finger believed to be on the key
  // often reports as an ordinary glass contact instead -- the pad is small and
  // easy to miss. Without the position there is no way to say which one a
  // capture is looking at.
  //
  // Corrected the same day: this said "a held key reports as an ordinary
  // contact with the key bit clear", which the captures refute -- a held key
  // reports NOTHING (docs/measurements/2026-09-14-gt911-x4pro, cap8: eight
  // seconds of hold, not one frame). The contacts came from a finger on the
  // glass beside the pad.
  uint16_t x;
  uint16_t y;
};

// 2,000 samples is 12 kB, which the C3 can spare transiently and which covers
// the default capture (3 s at 5 ms = 600) six times over. A capture that would
// exceed it is refused rather than silently truncated: a log that stops early
// without saying so reads as "nothing happened after this point", which is the
// exact false negative this instrument exists to avoid.
constexpr uint32_t kMaxSamples = 2000;

// How long a delay-mode capture waits for a frame before giving up. 20 s is long
// enough for a human to reach the device after reading an instruction and short
// enough that a forgotten command is over before anyone reaches for the cable.
constexpr uint32_t kArmTimeoutMs = 20000;

constexpr uint16_t kPointReg = 0x8150;
constexpr uint16_t kNoCoord = 0xFFFF;

// Probe the two addresses a GT911 can answer on. The SDK resolves this at boot
// and keeps the answer private, so it is resolved again here rather than
// widening the SDK's surface for a bench command.
uint8_t resolveAddress() {
  const BoardConfig::TouchConfig& t = BoardConfig::ACTIVE.touch;
  const uint8_t candidates[2] = {t.i2cAddress, t.i2cAddressAlt};
  for (const uint8_t addr : candidates) {
    if (addr == 0) continue;
    Wire.beginTransmission(addr);
    if (Wire.endTransmission() == 0) return addr;
  }
  return 0;
}

// Same access the SDK uses (InputManager::gt911ReadReg): 16-bit register
// address, repeated start, then the read.
bool readReg(const uint8_t addr, const uint16_t reg, uint8_t* buf, const uint8_t len) {
  Wire.beginTransmission(addr);
  Wire.write(static_cast<uint8_t>(reg >> 8));
  Wire.write(static_cast<uint8_t>(reg & 0xFF));
  if (Wire.endTransmission(false) != 0) return false;
  const uint8_t got = Wire.requestFrom(addr, len, static_cast<uint8_t>(true));
  if (got != len) {
    while (Wire.available()) Wire.read();
    return false;
  }
  for (uint8_t i = 0; i < len; ++i) buf[i] = Wire.read();
  return true;
}

// Acknowledge a frame the way mainline Linux does after processing a report:
// `goodix_ts_irq_handler()` writes 0 to the coord register once it is done.
void clearStatus(const uint8_t addr) {
  Wire.beginTransmission(addr);
  Wire.write(static_cast<uint8_t>(kStatusReg >> 8));
  Wire.write(static_cast<uint8_t>(kStatusReg & 0xFF));
  Wire.write(static_cast<uint8_t>(0x00));
  Wire.endTransmission();
}

// Wait for room in the output before writing a row.
//
// The dump loses lines without this, and pacing on a fixed row count does not
// fix it: measured on the X4 Pro 2026-09-14, one capture announced 1,601 samples
// and 1,014 arrived, and after a flush-plus-delay every 64 rows a second one
// still lost 95 rows of 1,566. The cause is this fork's own
// `logSerial.setTxTimeoutMs(1)` (load-bearing, src/main.cpp `setup()`): a single
// write has almost no budget to ride out a host stall. `CMD:SCREENSHOT` hit the
// same wall and answered it with `writeAllChunked()` -- retry against
// `availableForWrite()` with a budget of its own. Same answer here.
//
// Bounded, because a host that has stopped reading must not wedge the device:
// after the budget the row is written anyway and the row count in TOUCHLOG_END
// lets the host see what it missed.
void waitForRoom(Print& out, const size_t need) {
  const unsigned long deadline = millis() + 200;
  while (out.availableForWrite() < static_cast<int>(need)) {
    if (static_cast<long>(millis() - deadline) >= 0) return;
    delay(1);
  }
}

}  // namespace

bool capture(Print& out, uint32_t durationMs, uint32_t intervalUs, const bool clearAfterRead,
             const uint32_t clearDelayMs) {
  if (durationMs == 0 || durationMs > kMaxDurationMs) durationMs = 3000;
  if (intervalUs < kMinIntervalUs) intervalUs = kMinIntervalUs;

  const uint32_t wanted = (durationMs * 1000UL) / intervalUs + 1;
  if (wanted > kMaxSamples) {
    out.printf("TOUCHLOG_ERR:too_many_samples:%u>%u\n", static_cast<unsigned>(wanted),
               static_cast<unsigned>(kMaxSamples));
    return false;
  }

  const uint8_t addr = resolveAddress();
  if (addr == 0) {
    out.printf("TOUCHLOG_ERR:no_controller\n");
    return false;
  }

  const int8_t irqPin = BoardConfig::ACTIVE.touch.irq;
  if (irqPin >= 0) {
    // The SDK drives this line during the GT911's address-select reset dance and
    // then leaves it alone, because nothing here reads it. Put it back to an
    // input so the controller's own assertion is visible. Left as an input
    // afterwards on purpose: that is what the datasheet asks of the host, and no
    // code path in this firmware or the SDK reads or drives it again.
    pinMode(irqPin, INPUT);
  }

  Sample* samples = static_cast<Sample*>(malloc(sizeof(Sample) * wanted));
  if (samples == nullptr) {
    out.printf("TOUCHLOG_ERR:no_heap:%u\n", static_cast<unsigned>(sizeof(Sample) * wanted));
    return false;
  }

  char modeName[24];
  if (clearDelayMs > 0) {
    snprintf(modeName, sizeof(modeName), "delay%u", static_cast<unsigned>(clearDelayMs));
  } else {
    snprintf(modeName, sizeof(modeName), "%s", clearAfterRead ? "clear" : "noclear");
  }
  out.printf("TOUCHLOG_BEGIN:%ums,%uus,%s,addr=0x%02X,irq=%d\n", static_cast<unsigned>(durationMs),
             static_cast<unsigned>(intervalUs), modeName, addr, static_cast<int>(irqPin));
  // Flushed before the capture starts: the host must see the marker even if the
  // capture then wedges on the bus, and the write itself must not land inside
  // the timed section.
  out.flush();

  // Arm before recording, in delay mode only.
  //
  // The human cannot be in the timing loop. Coordinating "tap now" through a
  // chat round trip failed three times on 2026-09-14 -- the round trip is
  // unpredictable and sometimes tens of seconds, so the finger kept landing
  // outside the window and the captures came back empty. So the device waits for
  // the event instead of the operator waiting for the device.
  //
  // The wait reads without clearing and without recording, which is exactly the
  // state being studied: a register left unacknowledged while nobody polls. When
  // a frame appears it is already latched, and the recording window plus the
  // delay clock start on it.
  //
  // delay(2) rather than a busy-wait here, unlike the recording loop: this phase
  // can last 20 s and a spin that long would starve the idle task and trip the
  // watchdog. Cadence does not matter while nothing is being recorded.
  uint32_t armWaitedMs = 0;
  if (clearDelayMs > 0) {
    const unsigned long armDeadline = millis() + kArmTimeoutMs;
    const unsigned long armStart = millis();
    for (;;) {
      uint8_t probe = 0;
      if (readReg(addr, kStatusReg, &probe, 1) && (probe & 0x80) != 0) break;
      if (static_cast<long>(millis() - armDeadline) >= 0) break;
      delay(2);
    }
    armWaitedMs = millis() - armStart;
    out.printf("TOUCHLOG_ARMED:%ums,timeout=%u\n", static_cast<unsigned>(armWaitedMs),
               static_cast<unsigned>(armWaitedMs >= kArmTimeoutMs ? 1 : 0));
    out.flush();
  }

  const uint32_t startUs = micros();
  uint32_t taken = 0;
  uint32_t failed = 0;
  uint32_t nextDue = startUs;
  // Delayed-clear state. `firstReadyUs` is when a frame first appeared, which is
  // what the delay is counted from -- counting from the start of the capture
  // would measure how long the finger took to arrive, not how long the frame sat
  // unacknowledged.
  uint32_t firstReadyUs = 0;
  uint32_t clearedAtUs = 0;
  bool delayedClearDone = false;

  while (taken < wanted) {
    // Busy-wait rather than delayMicroseconds(): the loop is blocked for the
    // whole capture anyway, and a spin keeps the cadence honest when a read
    // overruns its slot.
    while (static_cast<int32_t>(micros() - nextDue) < 0) {
    }
    nextDue += intervalUs;

    const uint32_t sampleUs = micros();
    uint8_t status = 0;
    if (!readReg(addr, kStatusReg, &status, 1)) {
      ++failed;
      // Recorded as 0xFF rather than dropped. A silent gap in the log is
      // indistinguishable from a quiet controller, and telling those two apart
      // is half of what the capture is for.
      status = 0xFF;
    }

    uint16_t x = kNoCoord;
    uint16_t y = kNoCoord;
    if (status != 0xFF && (status & 0x80) != 0 && (status & 0x0F) != 0) {
      // One contact record is enough: the question this answers is where a
      // single finger is, and reading all five would cost four more I2C
      // transactions inside a 5 ms slot.
      uint8_t point[8] = {};
      if (readReg(addr, kPointReg, point, sizeof(point))) {
        // Byte layout differs per panel; this board reports coords at byte 0
        // with no track id (BoardConfig gt911CoordsAtByte0 = true), and these
        // are raw controller coordinates, not panel-oriented ones.
        const uint8_t base = BoardConfig::ACTIVE.touch.gt911CoordsAtByte0 ? 0 : 1;
        x = static_cast<uint16_t>(point[base] | (point[base + 1] << 8));
        y = static_cast<uint16_t>(point[base + 2] | (point[base + 3] << 8));
      }
    }
    // Cleared after the point read, never before: clearing the status is what
    // releases the frame, and the coordinates belong to the frame being
    // acknowledged.
    const bool ready = status != 0xFF && (status & 0x80) != 0;
    if (clearDelayMs > 0) {
      // Open question 5: does the controller emit a fresh frame after a LATE
      // acknowledgment, or does the register simply go quiet? The answer decides
      // whether a gesture made during a map render reaches the firmware as one
      // tap, as a phantom long press, or as nothing at all.
      //
      // So: never clear, until the frame has sat unacknowledged for the whole
      // delay, then clear exactly ONCE and never again. What follows that single
      // write is the measurement -- 0x00 forever means no re-report, a fresh
      // frame means there is one. Clearing again afterwards would destroy the
      // very thing being watched.
      if (ready && firstReadyUs == 0) firstReadyUs = sampleUs;
      if (ready && !delayedClearDone && firstReadyUs != 0 && sampleUs - firstReadyUs >= clearDelayMs * 1000UL) {
        clearStatus(addr);
        clearedAtUs = sampleUs - startUs;
        delayedClearDone = true;
      }
    } else if (clearAfterRead && ready) {
      clearStatus(addr);
    }

    samples[taken].us = sampleUs - startUs;
    samples[taken].status = status;
    samples[taken].intLevel = irqPin >= 0 ? static_cast<uint8_t>(digitalRead(irqPin)) : 2;
    samples[taken].x = x;
    samples[taken].y = y;
    ++taken;

    if (sampleUs - startUs >= durationMs * 1000UL) break;
  }

  // Run-length encode on the (status, INT) pair. Printing every sample would
  // send 2,000 lines for a three-second capture and drown the one transition
  // that matters; printing only changes would hide how long each state held.
  // Both, then: the state, when it started, and how many samples it survived.
  if (clearDelayMs > 0) {
    // Printed as its own line rather than folded into a row, because the reader's
    // whole question is "what happened AFTER this instant".
    out.printf("TOUCHLOG_CLEARED:%d\n", delayedClearDone ? static_cast<int>(clearedAtUs) : -1);
  }
  out.printf("TOUCHLOG_DATA:us,status,int,repeats,x,y\n");
  uint32_t runStart = 0;
  uint32_t runCount = 1;
  uint32_t rows = 0;
  for (uint32_t i = 1; i <= taken; ++i) {
    const bool same =
        i < taken && samples[i].status == samples[runStart].status && samples[i].intLevel == samples[runStart].intLevel;
    if (same) {
      ++runCount;
      continue;
    }
    waitForRoom(out, 48);
    out.printf("%u,0x%02X,%u,%u,%d,%d\n", static_cast<unsigned>(samples[runStart].us),
               static_cast<unsigned>(samples[runStart].status), static_cast<unsigned>(samples[runStart].intLevel),
               static_cast<unsigned>(runCount),
               samples[runStart].x == kNoCoord ? -1 : static_cast<int>(samples[runStart].x),
               samples[runStart].y == kNoCoord ? -1 : static_cast<int>(samples[runStart].y));
    ++rows;
    runStart = i;
    runCount = 1;
  }

  const uint32_t spanUs = taken > 0 ? samples[taken - 1].us : 0;
  // `rows` is what makes a lossy capture self-reporting: the host counts the
  // data lines it actually received and compares. Without it, a capture that
  // lost half its lines still ends with a confident-looking END.
  out.printf("TOUCHLOG_END:samples=%u,rows=%u,failed=%u,span_us=%u\n", static_cast<unsigned>(taken),
             static_cast<unsigned>(rows), static_cast<unsigned>(failed), static_cast<unsigned>(spanUs));
  free(samples);
  return true;
}

namespace {

// Upper edge of each bucket, in microseconds. Chosen against what the numbers
// have to distinguish, not for round decades: 10 ms is the GT911's own frame
// period, so a gap under it can never miss a frame; 100 ms is roughly a fast UI
// iteration; and everything from 500 ms up is panel-refresh territory, where a
// gesture is lost outright.
constexpr uint32_t kGapBucketUs[] = {2000, 5000, 10000, 20000, 50000, 100000, 200000, 500000, 1000000, 2000000};
constexpr uint8_t kGapBuckets = sizeof(kGapBucketUs) / sizeof(kGapBucketUs[0]) + 1;
constexpr uint8_t kWorstGaps = 10;

uint32_t gapCount[kGapBuckets] = {};
uint32_t worstUs[kWorstGaps] = {};
uint32_t worstAtMs[kWorstGaps] = {};
uint32_t gapTotal = 0;
// volatile: the gap watcher reads it from the other core, and its address never
// escapes this file, so without it the compiler may keep one read for good.
volatile uint32_t lastUpdateUs = 0;
volatile uint32_t hangAbortUs = 0;

// 2 ms: below it the wait is the mutex hand-off itself, not a frame being
// waited out, and keeping those would fill the table with noise.
constexpr uint32_t kRenderWaitFloorUs = 2000;
uint32_t renderWaitUs[kWorstGaps] = {};
uint32_t renderWaitAtMs[kWorstGaps] = {};
uintptr_t renderWaitPc[kWorstGaps] = {};
uint32_t renderWaitOverFloor = 0;
uint32_t renderWaitOver100ms = 0;

constexpr uint8_t kTraces = 8;
constexpr uint8_t kTraceDepth = 12;
struct GapTrace {
  uint32_t atMs;
  uint32_t gapMs;
  uint8_t state;  // eTaskState
  uint8_t depth;
  uint32_t pc[kTraceDepth];
  // Who holds the loop's core while the loop is ready and not run, and at what
  // priority. Added 2026-12-14 for an 839 ms T5 S3 Pro gap that ended with a
  // 924 ms compose on the render task, which shares the loop's core AND its
  // priority and so should have time-sliced with it. A current priority above
  // the base one is priority inheritance: the holder owns a mutex a
  // higher-priority task is waiting on (docs/input-gestures.md, "On the boards,
  // 2026-12-14").
  char runName[configMAX_TASK_NAME_LEN];
  uint8_t runPrio;
  uint8_t runBasePrio;
  uint8_t loopPrio;
};
GapTrace traces[kTraces] = {};
uint8_t traceCount = 0;
uint32_t tracesDropped = 0;
portMUX_TYPE traceLock = portMUX_INITIALIZER_UNLOCKED;
TaskHandle_t watchedLoop = nullptr;

#if defined(__XTENSA__)
void sampleLoopStack(uint32_t gapUs) {
  GapTrace t = {};
  t.atMs = millis();
  t.gapMs = gapUs / 1000;
  t.state = static_cast<uint8_t>(eTaskGetState(watchedLoop));
  t.loopPrio = static_cast<uint8_t>(uxTaskPriorityGet(watchedLoop));
  const BaseType_t loopCore = xTaskGetCoreID(watchedLoop);
  if (loopCore == 0 || loopCore == 1) {
    TaskHandle_t running = xTaskGetCurrentTaskHandleForCore(loopCore);
    if (running != nullptr) {
      TaskStatus_t status = {};
      vTaskGetInfo(running, &status, pdFALSE, eInvalid);
      strncpy(t.runName, status.pcTaskName != nullptr ? status.pcTaskName : "?", sizeof(t.runName) - 1);
      t.runPrio = static_cast<uint8_t>(status.uxCurrentPriority);
      t.runBasePrio = static_cast<uint8_t>(status.uxBasePriority);
    }
  }
  if (t.state != eRunning) {
    TaskSnapshot_t snap = {};
    if (vTaskGetSnapshot(watchedLoop, &snap) == pdTRUE) {
      const auto* frame = reinterpret_cast<const XtExcFrame*>(snap.pxTopOfStack);
      esp_backtrace_frame_t walk = {};
      walk.pc = frame->pc;
      walk.sp = frame->a1;
      walk.next_pc = frame->a0;
      // Every dereference below is behind esp_stack_ptr_is_sane(): if the task
      // starts running mid-walk the values go stale, and a stale value must cost a
      // wrong address in the table, never a load from outside RAM.
      if (esp_stack_ptr_is_sane(walk.sp)) {
        t.pc[t.depth++] = esp_cpu_process_stack_pc(walk.pc);
        while (t.depth < kTraceDepth && walk.next_pc != 0 && esp_backtrace_get_next_frame(&walk)) {
          t.pc[t.depth++] = esp_cpu_process_stack_pc(walk.pc);
        }
      }
    }
  }
  portENTER_CRITICAL(&traceLock);
  if (traceCount < kTraces) {
    traces[traceCount++] = t;
  } else {
    ++tracesDropped;
  }
  portEXIT_CRITICAL(&traceLock);
}

void gapWatchTask(void*) {
  uint32_t gapStartedAt = 0;
  uint8_t samplesThisGap = 0;
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(50));
    const uint32_t last = lastUpdateUs;
    if (last == 0) continue;
    const uint32_t gapUs = micros() - last;
    if (gapUs < 300000) continue;
    const uint32_t abortAfterUs = hangAbortUs;
    if (abortAfterUs != 0 && gapUs > abortAfterUs) {
      // The ROM printer, not the logger: the logger's lock may be exactly what
      // the loop is stuck on.
      esp_rom_printf("GAPWATCH: sampler silent %u ms -- abort() for a coredump\n", static_cast<unsigned>(gapUs / 1000));
      abort();
    }
    if (gapStartedAt != last) {
      gapStartedAt = last;
      samplesThisGap = 0;
    }
    // 300, 700, 1,100 ms in: the first says where it went, the later two whether
    // it is still in the same place.
    if (samplesThisGap >= 3 || gapUs < 300000u + 400000u * samplesThisGap) continue;
    ++samplesThisGap;
    sampleLoopStack(gapUs);
  }
}
#endif

}  // namespace

void startGapWatch() {
#if defined(__XTENSA__)
  if (watchedLoop != nullptr) return;
  watchedLoop = xTaskGetCurrentTaskHandle();
  // The other core from the loop's, so the watcher runs while the loop is busy
  // computing too; priority 2 so ordinary core-0 work cannot hold it off for a
  // whole gap. 3 KB: one GapTrace on the stack plus the walk.
  const BaseType_t otherCore = xPortGetCoreID() == 0 ? 1 : 0;
  xTaskCreatePinnedToCore(gapWatchTask, "gapwatch", 3072, nullptr, 2, nullptr, otherCore);
#endif
}

void noteRenderLockWait(uint32_t waitUs, uintptr_t callerPc) {
  if (waitUs < kRenderWaitFloorUs) return;
  // Name compare, not a stored handle: Arduino's loopTaskHandle is not exported
  // by every core version this tree builds against, and the cost is paid only
  // on a wait already longer than 2 ms.
  if (strcmp(pcTaskGetName(nullptr), "loopTask") != 0) return;
  ++renderWaitOverFloor;
  if (waitUs >= 100000) ++renderWaitOver100ms;
  if (waitUs <= renderWaitUs[kWorstGaps - 1]) return;
  uint8_t at = kWorstGaps - 1;
  while (at > 0 && renderWaitUs[at - 1] < waitUs) {
    renderWaitUs[at] = renderWaitUs[at - 1];
    renderWaitAtMs[at] = renderWaitAtMs[at - 1];
    renderWaitPc[at] = renderWaitPc[at - 1];
    --at;
  }
  renderWaitUs[at] = waitUs;
  renderWaitAtMs[at] = millis();
  renderWaitPc[at] = callerPc;
}

void noteUpdate() {
  startGapWatch();
  const uint32_t now = micros();
  const uint32_t previous = lastUpdateUs;
  lastUpdateUs = now;
  // The first call after boot or after a report has no predecessor, and a
  // made-up gap there would be the largest number in the table.
  if (previous == 0) return;

  const uint32_t gap = now - previous;
  ++gapTotal;
  uint8_t bucket = kGapBuckets - 1;
  for (uint8_t i = 0; i < kGapBuckets - 1; ++i) {
    if (gap <= kGapBucketUs[i]) {
      bucket = i;
      break;
    }
  }
  ++gapCount[bucket];

  // Insertion into a ten-slot descending list. Linear, and that is fine: it only
  // runs for a gap that beats the current tenth, which after the first second is
  // almost never.
  if (gap <= worstUs[kWorstGaps - 1]) return;
  uint8_t at = kWorstGaps - 1;
  while (at > 0 && worstUs[at - 1] < gap) {
    worstUs[at] = worstUs[at - 1];
    worstAtMs[at] = worstAtMs[at - 1];
    --at;
  }
  worstUs[at] = gap;
  worstAtMs[at] = millis();
}

void armHangAbort(uint32_t ms) { hangAbortUs = ms * 1000u; }

void reportGaps(Print& out) {
  out.printf("LOOPGAP_BEGIN:samples=%u\n", static_cast<unsigned>(gapTotal));
  uint32_t lower = 0;
  for (uint8_t i = 0; i < kGapBuckets; ++i) {
    const uint32_t upper = i < kGapBuckets - 1 ? kGapBucketUs[i] : 0;
    if (upper == 0) {
      out.printf("%u..inf,%u\n", static_cast<unsigned>(lower), static_cast<unsigned>(gapCount[i]));
    } else {
      out.printf("%u..%u,%u\n", static_cast<unsigned>(lower), static_cast<unsigned>(upper),
                 static_cast<unsigned>(gapCount[i]));
      lower = upper;
    }
  }
  out.printf("LOOPGAP_WORST:us,at_ms\n");
  for (uint8_t i = 0; i < kWorstGaps; ++i) {
    if (worstUs[i] == 0) break;
    out.printf("%u,%u\n", static_cast<unsigned>(worstUs[i]), static_cast<unsigned>(worstAtMs[i]));
  }
  out.printf("RENDERLOCK_WAIT:over2ms=%u,over100ms=%u\n", static_cast<unsigned>(renderWaitOverFloor),
             static_cast<unsigned>(renderWaitOver100ms));
  out.printf("RENDERLOCK_WORST:us,at_ms,pc\n");
  for (uint8_t i = 0; i < kWorstGaps; ++i) {
    if (renderWaitUs[i] == 0) break;
    out.printf("%u,%u,0x%08x\n", static_cast<unsigned>(renderWaitUs[i]), static_cast<unsigned>(renderWaitAtMs[i]),
               static_cast<unsigned>(renderWaitPc[i]));
  }
  GapTrace copy[kTraces];
  uint8_t copied;
  uint32_t dropped;
  portENTER_CRITICAL(&traceLock);
  copied = traceCount;
  dropped = tracesDropped;
  for (uint8_t i = 0; i < copied; ++i) copy[i] = traces[i];
  traceCount = 0;
  tracesDropped = 0;
  portEXIT_CRITICAL(&traceLock);
  out.printf(
      "GAPTRACE:count=%u,dropped=%u (at_ms,gap_ms,state,on_core=name/prio/base,loop_prio,pcs; state 0 running 1 "
      "ready 2 blocked 3 suspended)\n",
      static_cast<unsigned>(copied), static_cast<unsigned>(dropped));
  for (uint8_t i = 0; i < copied; ++i) {
    out.printf("%u,%u,%u,%s/%u/%u,%u,", static_cast<unsigned>(copy[i].atMs), static_cast<unsigned>(copy[i].gapMs),
               static_cast<unsigned>(copy[i].state), copy[i].runName[0] != '\0' ? copy[i].runName : "?",
               static_cast<unsigned>(copy[i].runPrio), static_cast<unsigned>(copy[i].runBasePrio),
               static_cast<unsigned>(copy[i].loopPrio));
    for (uint8_t d = 0; d < copy[i].depth; ++d) out.printf(" 0x%08x", static_cast<unsigned>(copy[i].pc[d]));
    out.printf("\n");
  }
  out.printf("LOOPGAP_END\n");

  for (uint8_t i = 0; i < kGapBuckets; ++i) gapCount[i] = 0;
  for (uint8_t i = 0; i < kWorstGaps; ++i) {
    worstUs[i] = 0;
    worstAtMs[i] = 0;
  }
  gapTotal = 0;
  lastUpdateUs = 0;
  for (uint8_t i = 0; i < kWorstGaps; ++i) {
    renderWaitUs[i] = 0;
    renderWaitAtMs[i] = 0;
    renderWaitPc[i] = 0;
  }
  renderWaitOverFloor = 0;
  renderWaitOver100ms = 0;
}

}  // namespace DebugTouchLog

#endif  // ENABLE_TOUCHLOG_CMD
