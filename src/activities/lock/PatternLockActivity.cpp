#include "PatternLockActivity.h"

#include <I18n.h>
#include <Logging.h>

#include <cstdio>
#include <cstring>

#include "MappedInputManager.h"
#include "TouchPolicy.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/ContentTap.h"

namespace {

constexpr const char* kLogTag = "PATTERNLOCK";

// Geometry is derived from the panel, never written in X4 pixels: the same screen
// has to read right on 480x800 and on 540x960 (CLAUDE.md, "Styles must be
// universal"). Everything below is a fraction of the grid pitch the panel allows.
//
// The grid is a lattice of small solid dots, and the cursor is one of those dots
// inside a ring. The first cut drew big hollow rings with a filled blob for the
// cursor; on the T5 S3 Pro, 2026-11-23, that read as sixteen empty holes with one
// of them swallowed. A ring says "you are here" without making the cursor a
// different kind of point from the one it is standing on.
constexpr int kNodeRadiusDiv = 9;  // node dot radius = pitch / 9
constexpr int kMinNodeRadius = 4;
// The grid takes a pitch of span/(cols+2) rather than span/cols, so its ink is
// about half the panel's width instead of seven tenths. A lock grid is a thing to
// aim at, not a wall: the first cut filled the screen with it and read as heavy
// (T5 S3 Pro, 2026-11-23). Two extra pitches of air is the whole difference.
constexpr int kPitchSpanDiv = patternlock::kCols + 2;
constexpr int kCursorRingMul = 26;  // ring radius = node radius * 2.6
constexpr int kCursorRingDiv = 10;
constexpr int kCursorRingWidth = 3;  // thin enough to read, thick enough to survive a FAST refresh

// How far along the entry is: a segmented meter, one segment per possible point,
// filled left to right. Same job as the wallet PIN's dots -- count without the
// path -- and deliberately NOT the same mark.
//
// A row of dots under a lattice of dots reads as a fifth row of the lattice, and
// a box around those dots only makes it a tray of them. Changing the shape is
// what separates the two at a glance; the box is what makes it look like a
// control rather than a stray graphic, and it matches the hint boxes the theme
// already draws. Decided on the panel, 2026-11-23, against three alternatives.
//
// The meter is exactly as wide as the grid above it, and every size here comes
// off the grid's pitch, so a different panel moves both together.
constexpr int kMeterHeightMul = 3;  // meter height = node radius * 3
constexpr int kMeterBorder = 2;
constexpr int kMeterInsetDiv = 3;  // a filled segment's inset = height / 3

bool inside(const int x, const int y, const int left, const int top, const int width, const int height) {
  return x >= left && x < left + width && y >= top && y < top + height;
}

}  // namespace

PatternLockActivity::PatternLockActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, Config config,
                                         Verifier verifier)
    : Activity("PatternLock", renderer, mappedInput),
      config_(config),
      verifier_(std::move(verifier)),
      entry_(config.startCell, config.minPoints, config.maxPoints) {}

void PatternLockActivity::onEnter() {
  Activity::onEnter();
  entry_.wipe();
  lastAttemptWrong_ = false;
  mismatch_ = false;
  speculativeOutstanding_ = false;
  // An enrollment opens on the start picker; a gate has its start cell from the
  // caller and never leaves Walk.
  phase_ = config_.enroll ? Phase::PickStart : Phase::Walk;
  startPick_ = config_.startCell < patternlock::kCells ? config_.startCell : patternlock::kDefaultStart;
  patternlock::secureWipe(firstWalk_, sizeof(firstWalk_));
  lockedOut_ = config_.isLockedOut && config_.isLockedOut();
  if (lockedOut_) LOG_ERR(kLogTag, "entered locked out: the caller is refusing attempts");
  // A rule that is load-bearing at runtime and invisible when broken is a wish
  // (CLAUDE.md, "Code comments answer WHY"). This one is the whole rate limiter:
  // with auto-submit on, every guess arrives speculative and onEntryEnded is the
  // only thing a caller can count.
  if (config_.autoSubmit && !config_.onEntryEnded) {
    LOG_ERR(kLogTag, "auto-submit with no onEntryEnded: this caller cannot count a failed attempt");
  }
  // Ignored rather than obeyed, and said out loud: an auto-submitted first walk
  // would reach the verifier as if it had been confirmed, which during an
  // enrollment means storing a pattern the rider has typed once.
  if (config_.enroll && config_.autoSubmit) {
    LOG_ERR(kLogTag, "enroll with auto-submit: ignoring auto-submit, a first walk must not be stored");
  }
  redraw(HalDisplay::HALF_REFRESH);
}

void PatternLockActivity::onExit() {
  Activity::onExit();
  // A walk that is still owed to the caller's counter is settled before the
  // screen dies, so leaving mid-entry is not a free set of guesses.
  settleEntry();
  // Both paths die with the screen, whichever way the screen ended -- the
  // cancelled one included, which is the exit an enrollment is most likely to
  // take.
  entry_.wipe();
  patternlock::secureWipe(firstWalk_, sizeof(firstWalk_));
}

bool PatternLockActivity::handleHomeGesture() {
  // Consumed, deliberately: the alternative is ActivityManager::goHome() tearing
  // down this screen and the caller behind it on one bottom-edge swipe.
  return true;
}

void PatternLockActivity::render(RenderLock&& lock) {
  // The manager already holds the lock; draw into the frame it is offering.
  draw(HalDisplay::FAST_REFRESH);
}

void PatternLockActivity::redraw(const HalDisplay::RefreshMode mode) {
  RenderLock lock;
  draw(mode);
}

void PatternLockActivity::loop() {
  Activity::loop();
  if (finished_) return;

  if (handleTouch()) return;

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    onBack();
    return;
  }

  if (lockedOut_) {
    // Every other button inert, so the screen cannot be walked into a state whose
    // status line says something untrue.
    return;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    onConfirm();
    return;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Left)) {
    onStep(patternlock::Step::Left);
    return;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Right)) {
    onStep(patternlock::Step::Right);
    return;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Up)) {
    onStep(patternlock::Step::Up);
    return;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Down)) {
    onStep(patternlock::Step::Down);
    return;
  }
}

bool PatternLockActivity::handleTouch() {
  // The tap is read before the layout is derived, so a frame with no tap costs
  // nothing: layout() reaches UITheme::getMetrics(), which mutates a shared cache,
  // and running that from the main task on every loop iteration widens a window
  // the render task is also in.
  // contenttap, not wasScreenTapped(): the T5 S3 Pro runs TOUCH_BUTTONS_ONLY, where
  // wasScreenTapped() answers nothing, so a tap on a cell did nothing and every
  // step hung on a 30 px side box (wallet UX review, 2026-11-30). In that mode the
  // theme's boxes are buttons already, and contenttap leaves their bands alone.
  int x = 0;
  int y = 0;
  if (!contenttap::wasTapped(mappedInput, renderer, x, y)) return false;

  const Layout l = layout();
  if (l.ownTouch) {
    if (inside(x, y, l.backLeft, l.boxTop, l.boxWidth, l.boxHeight)) {
      onBack();
      return true;
    }
    if (lockedOut_) return true;  // the tap landed on the screen and means nothing here
    if (inside(x, y, l.okLeft, l.boxTop, l.boxWidth, l.boxHeight)) {
      onConfirm();
      return true;
    }
  } else if (lockedOut_) {
    return true;
  }

  // A tap on a cell orthogonally next to the cursor is that step. Not "walk to
  // wherever I tapped": a path is a sequence of steps the rider chose, and
  // inferring the route between two cells would invent points they never entered.
  // In the start picker the cursor is the cell being chosen, not a walked point.
  const uint8_t cursorCell = phase_ == Phase::PickStart ? startPick_ : entry_.cursor();
  const int cursorRow = cursorCell / patternlock::kCols;
  const int cursorCol = cursorCell % patternlock::kCols;
  for (uint8_t cell = 0; cell < patternlock::kCells; ++cell) {
    const int row = cell / patternlock::kCols;
    const int col = cell % patternlock::kCols;
    const int cx = l.gridLeft + col * l.pitch;
    const int cy = l.gridTop + row * l.pitch;
    if (!inside(x, y, cx - l.pitch / 2, cy - l.pitch / 2, l.pitch, l.pitch)) continue;
    const int dr = row - cursorRow;
    const int dc = col - cursorCol;
    if (dr == 0 && dc == 1)
      onStep(patternlock::Step::Right);
    else if (dr == 0 && dc == -1)
      onStep(patternlock::Step::Left);
    else if (dr == 1 && dc == 0)
      onStep(patternlock::Step::Down);
    else if (dr == -1 && dc == 0)
      onStep(patternlock::Step::Up);
    return true;
  }
  // A tap on dead space is not this screen's business. Reporting it as handled
  // would swallow whatever hardware button released in the same frame.
  return false;
}

void PatternLockActivity::onBack() {
  if (phase_ == Phase::PickStart) {
    // Nothing has been entered at all. BACK is the cancel, and the caller
    // re-pushes the screen if it wants another go.
    finished_ = true;
    setResult(ActivityResult{PatternLockResult{false}});
    finish();
    return;
  }
  if (entry_.undo()) {
    // Undo abandons a candidate that has already been put to the verifier, so the
    // walk is over for accounting even though the screen stays up. Without this
    // an attacker walks to four points (one real check), backs off, walks a
    // different candidate, and repeats for ever -- every guess reaching the real
    // comparison and the caller billed once, when they finally leave. Found in
    // the second review, 2026-11-23: the first one closed the forward walk and
    // this door was still open.
    settleEntry();
    lastAttemptWrong_ = false;
    tooShort_ = false;
    redraw(HalDisplay::FAST_REFRESH);
    return;
  }
  tooShort_ = false;
  if (config_.enroll) {
    // One phase back rather than out: the second walk returns to the first, and
    // the first returns to the start picker. A rider who mistyped the confirm
    // should be able to redo the pattern without leaving and re-entering the
    // whole setup, and leaving is still two presses away.
    if (phase_ == Phase::Confirm) {
      restartEnrollWalk(false);
      return;
    }
    phase_ = Phase::PickStart;
    mismatch_ = false;
    lastAttemptWrong_ = false;
    redraw(HalDisplay::HALF_REFRESH);
    return;
  }
  // Nothing entered and BACK: leave, cancelled. A gate the caller pushed is the
  // caller's to re-push; this screen does not decide that nobody may go back.
  finished_ = true;
  settleEntry();
  setResult(ActivityResult{PatternLockResult{false}});
  finish();
}

void PatternLockActivity::onStep(const patternlock::Step step) {
  if (phase_ == Phase::PickStart) {
    // The picker walks the same grid with the same walls, so a rider learns one
    // set of controls. It records nothing: the cell under the ring is the only
    // state, and CONFIRM is what fixes it.
    const int row = startPick_ / patternlock::kCols;
    const int col = startPick_ % patternlock::kCols;
    int nextRow = row;
    int nextCol = col;
    switch (step) {
      case patternlock::Step::Left:
        --nextCol;
        break;
      case patternlock::Step::Right:
        ++nextCol;
        break;
      case patternlock::Step::Up:
        --nextRow;
        break;
      case patternlock::Step::Down:
        ++nextRow;
        break;
    }
    if (nextRow < 0 || nextRow >= patternlock::kRows || nextCol < 0 || nextCol >= patternlock::kCols) return;
    startPick_ = static_cast<uint8_t>(nextRow * patternlock::kCols + nextCol);
    // A refusal from the previous attempt is about a pattern that no longer
    // exists -- the rider is picking a new start. Leaving it up means the
    // picker never shows its own prompt and the first presses of the retry look
    // like they are being refused. Found in review, 2026-11-26.
    lastAttemptWrong_ = false;
    mismatch_ = false;
    redraw(HalDisplay::FAST_REFRESH);
    return;
  }

  // A refused step is a wall or a full path. Nothing changed, so nothing is
  // redrawn: a refresh per refused press reads as a stutter and says nothing.
  if (!entry_.step(step)) return;
  lastAttemptWrong_ = false;
  mismatch_ = false;
  tooShort_ = false;

  // Auto-submit is the gate's only, and enrollment ignores it (onEnter says so):
  // a first walk submitted without a press would be stored unconfirmed.
  if (config_.autoSubmit && !config_.enroll && entry_.longEnough()) {
    submit(true);
    // A hit already finished the screen; drawing the grid again here would be a
    // refresh of a frame nobody will look at.
    if (finished_) return;
    if (entry_.full()) {
      // The eighth point is the end of the walk: the rider cannot step further,
      // so the caller is billed and the screen says what happened. Silence here
      // left a rider staring at "8 of 8 points" with no way to tell that the
      // pattern had already been refused (second review, 2026-11-23).
      settleEntry();
      lastAttemptWrong_ = !lockedOut_;
      entry_.wipe();
      redraw(HalDisplay::HALF_REFRESH);
      return;
    }
    if (lockedOut_) {
      redraw(HalDisplay::HALF_REFRESH);
      return;
    }
  }

  // FAST: one cursor move is a small differential change, and a 1.7 s wait per
  // press would make the screen unusable (the same call the wallet PIN makes).
  redraw(HalDisplay::FAST_REFRESH);
}

void PatternLockActivity::onConfirm() {
  if (phase_ == Phase::PickStart) {
    beginWalk();
    return;
  }
  if (!entry_.longEnough()) {
    // Not an attempt: nothing reaches the verifier and nothing is billed. But the
    // press has to change the panel, or it cannot be told from a dead button
    // (T-2121). FAST: one line of text changes.
    tooShort_ = true;
    redraw(HalDisplay::FAST_REFRESH);
    return;
  }
  if (config_.enroll) {
    submitEnroll();
    return;
  }
  submit(false);
}

void PatternLockActivity::beginWalk() {
  tooShort_ = false;
  // The entry is rebuilt rather than told its start, because the start cell is
  // the first point of the path and `Entry` writes it in its constructor.
  entry_ = patternlock::Entry(startPick_, config_.minPoints, config_.maxPoints);
  phase_ = Phase::Walk;
  mismatch_ = false;
  lastAttemptWrong_ = false;
  redraw(HalDisplay::HALF_REFRESH);
}

void PatternLockActivity::restartEnrollWalk(const bool mismatch) {
  tooShort_ = false;
  patternlock::secureWipe(firstWalk_, sizeof(firstWalk_));
  entry_.wipe();
  phase_ = Phase::Walk;
  mismatch_ = mismatch;
  lastAttemptWrong_ = false;
  // HALF: the whole message changes and the meter empties, which is a clean
  // frame rather than a differential one.
  redraw(HalDisplay::HALF_REFRESH);
}

void PatternLockActivity::submitEnroll() {
  tooShort_ = false;
  // Zero-initialised, and it has to stay that way: samePattern() compares the
  // whole buffer including the tail past the terminator.
  char path[patternlock::kPathBufBytes] = {0};
  entry_.encode(path);

  if (phase_ == Phase::Walk) {
    std::memcpy(firstWalk_, path, sizeof(firstWalk_));
    patternlock::secureWipe(path, sizeof(path));
    entry_ = patternlock::Entry(startPick_, config_.minPoints, config_.maxPoints);
    phase_ = Phase::Confirm;
    // No point count in the log: it is the length of a pattern that is about to
    // become this device's wallet key. LOG_DBG compiles out of a release build,
    // LOG_INF does not.
    LOG_INF(kLogTag, "first walk taken, asking for it again");
    redraw(HalDisplay::HALF_REFRESH);
    return;
  }

  const bool matched = patternlock::samePattern(path, firstWalk_);
  if (!matched) {
    patternlock::secureWipe(path, sizeof(path));
    LOG_ERR(kLogTag, "the two walks differ: nothing stored");
    restartEnrollWalk(true);
    return;
  }

  // Only now does the caller see the path, and it sees it once. `speculative` is
  // false because it is not a probe: this is the one call that stores.
  const Verdict verdict = verifier_ ? verifier_(path, false) : Verdict::Wrong;
  patternlock::secureWipe(path, sizeof(path));
  patternlock::secureWipe(firstWalk_, sizeof(firstWalk_));

  if (verdict == Verdict::Ok) {
    LOG_INF(kLogTag, "enrolled");
    finishUnlocked();
    return;
  }
  // The walks agreed and the caller could not store them -- NVS, a refused
  // overwrite, no entropy. Saying "wrong pattern" here would send a rider back
  // to re-walk a pattern that was never the problem, so it is its own message
  // and the whole enrollment starts again.
  LOG_ERR(kLogTag, "the caller refused to store the pattern");
  lastAttemptWrong_ = true;
  entry_ = patternlock::Entry(startPick_, config_.minPoints, config_.maxPoints);
  phase_ = Phase::PickStart;
  redraw(HalDisplay::HALF_REFRESH);
}

void PatternLockActivity::settleEntry() {
  if (!speculativeOutstanding_) return;
  speculativeOutstanding_ = false;
  if (config_.onEntryEnded) config_.onEntryEnded();
}

void PatternLockActivity::submit(const bool speculative) {
  tooShort_ = false;
  char path[patternlock::kPathBufBytes] = {0};
  entry_.encode(path);

  const Verdict verdict = verifier_ ? verifier_(path, speculative) : Verdict::Wrong;
  // Whatever it answered, the typed path has served its purpose. Through
  // secureWipe, not a plain loop: `path` is dead on the next statement and a
  // release build is entitled to drop stores to it, which is exactly how a secret
  // survives its own zeroing.
  patternlock::secureWipe(path, sizeof(path));

  if (verdict == Verdict::Ok) {
    // No point count here: LOG_INF compiles into gh_release (LOG_LEVEL=1), and
    // the length of the pattern cuts the space an attacker has to search from
    // "4 to 8 points" to exactly N. The detail is a debug line.
    LOG_INF(kLogTag, "unlocked");
    LOG_DBG(kLogTag, "unlocked on %u points%s", static_cast<unsigned>(entry_.points()), speculative ? " (auto)" : "");
    speculativeOutstanding_ = false;  // a walk that unlocked costs the caller nothing
    finishUnlocked();
    return;
  }

  lockedOut_ = verdict == Verdict::LockedOut;

  if (speculative) {
    // A probe that missed says nothing on screen. A rider walking toward an
    // 8-point pattern passes through four wrong prefixes, and flashing "wrong" at
    // each of them would be a lie about what they did. The caller hears about the
    // walk once, through settleEntry().
    speculativeOutstanding_ = true;
    return;
  }

  // A CONFIRM is itself the counted attempt, so nothing is owed on top of it.
  speculativeOutstanding_ = false;
  lastAttemptWrong_ = verdict == Verdict::Wrong;
  entry_.wipe();
  LOG_ERR(kLogTag, "attempt refused: %s", lockedOut_ ? "locked out" : "wrong pattern");
  // A real refusal replaces the whole message, so it earns a clean refresh.
  redraw(HalDisplay::HALF_REFRESH);
}

void PatternLockActivity::finishUnlocked() {
  entry_.wipe();
  finished_ = true;
  setResult(ActivityResult{PatternLockResult{true}});
  finish();
}

PatternLockActivity::Layout PatternLockActivity::layout() const {
  Layout l;
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int pageWidth = renderer.getScreenWidth();
  const int pageHeight = renderer.getScreenHeight();
  const int lineHeight = renderer.getLineHeight(UI_10_FONT_ID);

  // The theme draws its hint boxes only where TouchPolicy::hintsVisible() holds --
  // a board with no digitizer, or a touch board in TOUCH_BUTTONS_ONLY. In
  // TOUCH_ANYWHERE, the default, this screen supplies its own.
  l.ownTouch = TouchPolicy::touchAnywhere();
  l.boxHeight = l.ownTouch ? lineHeight * 2 : 0;

  const int bandTop = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing * 2;
  const Rect hints = GUI.buttonHintsRect(renderer);
  const int hintsTop = hints.height > 0 ? hints.y : pageHeight;
  const int bandBottom =
      (l.ownTouch ? pageHeight - l.boxHeight - metrics.verticalSpacing * 2 : hintsTop) - metrics.verticalSpacing;
  const int band = bandBottom - bandTop;

  // An allowance, not the real content height: the pitch is not known yet and the
  // meter's size depends on it. The exact height is computed below and the
  // centring uses that, so an allowance that is a little off moves nothing.
  const int allowance = lineHeight * 5;
  const int availableWidth = pageWidth - metrics.contentSidePadding * 2;
  const int availableHeight = band - allowance;
  const int span = availableWidth < availableHeight ? availableWidth : availableHeight;
  // A panel too short for the grid would otherwise derive a negative pitch and
  // draw the whole screen inside out. The floor is deliberately ugly rather than
  // clever: if a board ever hits it, the grid looks cramped and says so.
  l.pitch = span > kPitchSpanDiv * 8 ? span / kPitchSpanDiv : 8;

  l.nodeRadius = l.pitch / kNodeRadiusDiv;
  if (l.nodeRadius < kMinNodeRadius) l.nodeRadius = kMinNodeRadius;
  l.ringRadius = l.nodeRadius * kCursorRingMul / kCursorRingDiv;
  // The ring has to clear the dot it surrounds by more than its own width, or the
  // two merge into a blob at the first FAST refresh.
  if (l.ringRadius < l.nodeRadius + kCursorRingWidth * 2) l.ringRadius = l.nodeRadius + kCursorRingWidth * 2;

  l.meterHeight = l.nodeRadius * kMeterHeightMul;
  l.meterWidth = l.pitch * (patternlock::kCols - 1);
  l.meterLeft = (pageWidth - l.meterWidth) / 2;

  // What actually sits under the last grid row: a full pitch of air, the meter,
  // and the status line. Measured rather than assumed, so the block is centred on
  // its real height -- the first cut centred on the allowance and sat low.
  // The caption an enrollment draws above the count is part of the content, so
  // the block is centred on a height that includes it. Without this the
  // arithmetic and the drawing disagree about how tall the screen is -- survivable
  // on today's panels only because the band has slack (review, 2026-11-26).
  // The gate draws a caption line too since T-2121 ("You are on the start
  // cell"), so both kinds of screen reserve it.
  const int statusLines = lineHeight * 3 / 2;
  const int belowGrid = l.pitch + l.meterHeight + lineHeight * 2 + statusLines;
  const int contentHeight = l.pitch * (patternlock::kRows - 1) + belowGrid;
  const int slack = band - contentHeight;
  l.gridTop = bandTop + (slack > 0 ? slack / 2 : 0);
  l.gridLeft = (pageWidth - l.pitch * (patternlock::kCols - 1)) / 2;

  // A full pitch of air under the last grid row, not half of one. At half, the
  // meter read as a fifth row of the lattice rather than as a scale beside it --
  // the maintainer's call off the panel, 2026-11-23.
  l.meterTop = l.gridTop + l.pitch * (patternlock::kRows - 1) + l.pitch - l.meterHeight / 2;
  l.statusY = l.meterTop + l.meterHeight + lineHeight * 2;

  if (l.ownTouch) {
    l.boxTop = pageHeight - l.boxHeight - metrics.verticalSpacing;
    l.boxWidth = (pageWidth - metrics.contentSidePadding * 3) / 2;
    l.backLeft = metrics.contentSidePadding;
    l.okLeft = pageWidth - metrics.contentSidePadding - l.boxWidth;
  }
  return l;
}

void PatternLockActivity::draw(const HalDisplay::RefreshMode mode) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int pageWidth = renderer.getScreenWidth();
  const Layout l = layout();

  renderer.clearScreen();
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight},
                 config_.title != nullptr ? config_.title : tr(STR_PATTERN_LOCK),
                 config_.hint != nullptr ? config_.hint : tr(STR_PATTERN_LOCK_HINT));

  // The path, drawn **only while enrolling**. A rider choosing a pattern has to
  // see what they walked or they cannot repeat it. At the gate it stays hidden,
  // which is the whole point of that screen (docs/pattern-lock.md, "What the
  // hidden path buys"). Maintainer's call, 2026-11-26, off the first panel run.
  //
  // **Against a shoulder this costs nothing** -- a watcher follows the cursor
  // either way. **Against a host on the cable it costs the whole pattern in one
  // grab**: `CMD:SCREENSHOT` is ungated in every build, and where the gate
  // forces an attacker to poll once per press and reassemble (T-2081), this
  // hands over the finished path during the one moment it is becoming a KEK.
  // Same cable then reads the wrap out of plaintext NVS. Said here because the
  // first version of this comment claimed the shoulder argument covered both,
  // and it does not (review, 2026-11-26).
  //
  // Thin, and drawn before the dots so the lattice sits on top of it: the line
  // is a trace of where the cursor went, not a shape competing with the grid.
  if (config_.enroll && phase_ != Phase::PickStart) {
    for (size_t i = 1; i < entry_.points(); ++i) {
      const uint8_t from = entry_.pointAt(i - 1);
      const uint8_t to = entry_.pointAt(i);
      renderer.drawLine(
          l.gridLeft + (from % patternlock::kCols) * l.pitch, l.gridTop + (from / patternlock::kCols) * l.pitch,
          l.gridLeft + (to % patternlock::kCols) * l.pitch, l.gridTop + (to / patternlock::kCols) * l.pitch, true);
    }
  }

  for (uint8_t cell = 0; cell < patternlock::kCells; ++cell) {
    const int cx = l.gridLeft + (cell % patternlock::kCols) * l.pitch;
    const int cy = l.gridTop + (cell / patternlock::kCols) * l.pitch;
    // Every cell draws its dot, the cursor's included -- the cursor is a position,
    // not a seventeenth kind of point.
    renderer.fillRoundedRect(cx - l.nodeRadius, cy - l.nodeRadius, l.nodeRadius * 2, l.nodeRadius * 2, l.nodeRadius,
                             Color::Black);
    if (cell == (phase_ == Phase::PickStart ? startPick_ : entry_.cursor())) {
      renderer.drawRoundedRect(cx - l.ringRadius, cy - l.ringRadius, l.ringRadius * 2, l.ringRadius * 2,
                               kCursorRingWidth, l.ringRadius, true);
    }
  }

  // The meter: how many points are in, and nothing about which ones. The start
  // picker draws none -- there is no walk yet, and an empty scale under the grid
  // reads as a thing that is waiting for presses the picker does not take.
  if (phase_ != Phase::PickStart) drawMeter(l);

  char line[96];
  writeStatusLine(line, sizeof(line));
  // Enrollment says which of the two walks this is, in words, above the count.
  // Without it the second walk is the first one over again with no sign that
  // anything happened: the same grid, the same empty meter, a sentence about
  // points. Found on the panel, 2026-11-26, by the first person to use the
  // screen who had not written it.
  int statusY = l.statusY;
  if (config_.enroll && phase_ != Phase::PickStart) {
    renderer.drawCenteredText(UI_10_FONT_ID, l.statusY,
                              phase_ == Phase::Walk ? tr(STR_PATTERN_ENROLL_PASS1) : tr(STR_PATTERN_ENROLL_PASS2), true,
                              EpdFontFamily::BOLD);
    statusY += renderer.getLineHeight(UI_10_FONT_ID) * 3 / 2;
  } else if (!config_.enroll) {
    // The gate opens with the cursor already on the start cell and that cell
    // already counted as point 1 (Entry writes it in its constructor). Nothing
    // said so, and the first person to open board A's gate who had not written
    // it could not tell where the walk began or that it had (T-2121). Only while
    // the walk is at that one point: after the first step the ring is the
    // cursor, not the start, and the sentence would be false.
    if (entry_.points() == 1 && !lockedOut_ && !lastAttemptWrong_) {
      renderer.drawCenteredText(UI_10_FONT_ID, l.statusY, tr(STR_PATTERN_LOCK_AT_START), true, EpdFontFamily::BOLD);
    }
    statusY += renderer.getLineHeight(UI_10_FONT_ID) * 3 / 2;
  }
  renderer.drawCenteredText(
      UI_10_FONT_ID, statusY, line, true,
      (lockedOut_ || lastAttemptWrong_ || mismatch_ || tooShort_) ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR);

  if (l.ownTouch) {
    // This screen's own BACK and OK, drawn only where the theme draws none.
    renderer.drawRoundedRect(l.backLeft, l.boxTop, l.boxWidth, l.boxHeight, 2, l.boxHeight / 4, true);
    renderer.drawRoundedRect(l.okLeft, l.boxTop, l.boxWidth, l.boxHeight, 2, l.boxHeight / 4, true);
    const int textY = l.boxTop + (l.boxHeight - renderer.getLineHeight(UI_10_FONT_ID)) / 2;
    const char* backLabel = phase_ != Phase::PickStart && entry_.points() > 1 ? tr(STR_PATTERN_UNDO) : tr(STR_BACK);
    const char* okLabel = tr(STR_OK_BUTTON);
    renderer.drawText(UI_10_FONT_ID, l.backLeft + (l.boxWidth - renderer.getTextWidth(UI_10_FONT_ID, backLabel)) / 2,
                      textY, backLabel);
    renderer.drawText(UI_10_FONT_ID, l.okLeft + (l.boxWidth - renderer.getTextWidth(UI_10_FONT_ID, okLabel)) / 2, textY,
                      okLabel);
  } else {
    // UP/DOWN are the side buttons and they are fixed there, so they get labels --
    // the two directions a rider cannot find by looking at the bottom band.
    // Arrows, as on the map: the side boxes rotate their text 90 degrees clockwise,
    // so Up (top) gets "->" and Down "<-" (MapActivity, drawPanSideHints).
    GUI.drawSideButtonHints(renderer, "→", "←", UI_10_FONT_ID);
    // BACK undoes a step while there is one to undo, and only leaves from the
    // first point. "« Back" said "leave" on every frame, so a rider who mis-stepped
    // did not know the key that fixes it (wallet UX review, 2026-11-30).
    const bool undo = phase_ != Phase::PickStart && entry_.points() > 1;
    const auto labels = mappedInput.mapLabels(undo ? tr(STR_PATTERN_UNDO) : tr(STR_BACK), tr(STR_OK_BUTTON), "←", "→");
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4, 0, UI_10_FONT_ID, UI_10_FONT_ID);
  }
  renderer.displayBuffer(mode);
}

void PatternLockActivity::drawMeter(const Layout& l) {
  renderer.drawRoundedRect(l.meterLeft, l.meterTop, l.meterWidth, l.meterHeight, kMeterBorder, l.meterHeight / 2, true);
  const int segInset = l.meterHeight / kMeterInsetDiv;
  const int innerLeft = l.meterLeft + kMeterBorder + segInset / 2;
  const int innerWidth = l.meterWidth - (kMeterBorder + segInset / 2) * 2;
  // The gate's meter counts to the floor, not to the cap: twelve slots under
  // "1 of 8 points" read as two different targets (wallet UX review, 2026-11-30),
  // and the cap is the one number the gate never states. Past the floor it grows
  // a slot per point. Enrolment keeps the whole range, which it states.
  size_t slots = entry_.maxPoints();
  if (!config_.enroll) slots = entry_.points() > entry_.minPoints() ? entry_.points() : entry_.minPoints();
  for (size_t i = 0; i < slots; ++i) {
    const int x0 = innerLeft + static_cast<int>(i) * innerWidth / static_cast<int>(slots);
    const int x1 = innerLeft + static_cast<int>(i + 1) * innerWidth / static_cast<int>(slots);
    if (i < entry_.points()) {
      renderer.fillRect(x0, l.meterTop + segInset, x1 - x0 - kMeterBorder, l.meterHeight - segInset * 2, true);
    } else if (i + 1 < slots) {
      // A hairline between the slots still to come, so the scale is readable when
      // it is nearly empty. No tick after the last one: that is the border.
      renderer.drawLine(x1, l.meterTop + segInset, x1, l.meterTop + l.meterHeight - segInset, true);
    }
  }
}

void PatternLockActivity::writeStatusLine(char* out, const size_t outLen) {
  const uint32_t wait = config_.waitSecondsLeft ? config_.waitSecondsLeft() : 0;
  if (lockedOut_) {
    snprintf(out, outLen, "%s", tr(STR_PATTERN_LOCK_LOCKED_OUT));
  } else if (wait > 0) {
    // Read on every draw, so a backoff counts down instead of showing the number
    // it had when the screen opened.
    snprintf(out, outLen, tr(STR_PATTERN_LOCK_WAIT), static_cast<int>(wait));
  } else if (mismatch_) {
    // Only an enrollment reaches this, and it says what actually happened: the
    // two walks differed. "Wrong pattern" would be a lie -- there is no stored
    // pattern yet to be wrong about.
    snprintf(out, outLen, "%s", tr(STR_PATTERN_ENROLL_MISMATCH));
  } else if (lastAttemptWrong_) {
    snprintf(out, outLen, "%s", config_.enroll ? tr(STR_PATTERN_ENROLL_FAILED) : tr(STR_PATTERN_LOCK_WRONG));
  } else if (phase_ == Phase::PickStart) {
    snprintf(out, outLen, "%s", tr(STR_PATTERN_ENROLL_START));
  } else if (tooShort_) {
    // The refused CONFIRM names the count it was refused at, so the rider sees
    // both what they did and what is missing (T-2121).
    snprintf(out, outLen, tr(STR_PATTERN_LOCK_TOO_SHORT), static_cast<int>(entry_.points()),
             static_cast<int>(entry_.minPoints()));
  } else if (!entry_.longEnough()) {
    // The floor is the caller's, and during an enrollment it is the number a
    // rider is being asked to reach rather than the one they are failing.
    if (config_.enroll) {
      // Both ends, not just the floor. A rider choosing a pattern is deciding
      // how long to make it, and "At least 8 points" leaves them guessing where
      // it stops -- they find the cap by walking into it. The gate keeps the
      // floor-only line: there the length is already decided and the maximum is
      // a hint about somebody's secret.
      snprintf(out, outLen, tr(STR_PATTERN_ENROLL_RANGE), static_cast<int>(entry_.minPoints()),
               static_cast<int>(entry_.maxPoints()));
    } else {
      // A live count toward the floor. The static "At least 8 points" it
      // replaced was true before and after every press, so it told a rider at 6
      // nothing (T-2121). The floor is public -- it is in the setup screen's own
      // "8 to 12 points" -- so naming it costs nothing.
      snprintf(out, outLen, entry_.points() == 1 ? tr(STR_PATTERN_LOCK_NEED_ONE) : tr(STR_PATTERN_LOCK_NEED),
               static_cast<int>(entry_.points()), static_cast<int>(entry_.minPoints()));
    }
  } else if (!config_.enroll) {
    // Past the floor the count stops being a target and OK becomes the action,
    // so the line says that instead of "9 of 12", which reads as unfinished.
    snprintf(out, outLen, tr(STR_PATTERN_LOCK_READY), static_cast<int>(entry_.points()));
  } else {
    snprintf(out, outLen, tr(STR_PATTERN_LOCK_PROMPT), static_cast<int>(entry_.points()),
             static_cast<int>(entry_.maxPoints()));
  }
}
