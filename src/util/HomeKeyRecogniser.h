#pragma once

#include <cstdint>

// The capacitive home key's three gestures -- tap, double tap, hold -- told
// apart from the edges the SDK reports for it. Pure logic, no Arduino, so the
// host test can drive it with timed edge sequences (test/home_key_recogniser).
//
// Why it exists as one piece: until T-266 step 5 the decision was spread over
// MappedInputManager::pumpHomeKey() with a refractory window on top, and the
// window swallowed real taps (docs/input-gestures.md, "Thumb counts,
// 2026-12-14": a second tap 500 to 1000 ms after the first vanished). Every
// rule here is one of the rules a gesture detector already follows elsewhere;
// docs/input-gestures.md, "How other systems do it", names them.

enum class HomeKeyGesture : uint8_t { None, Tap, DoubleTap, LongPress };

// What one SDK poll said about the key. At most one of pressed / tapped is set
// per poll on a GT911 board: each poll reads one frame, and a frame changes the
// key level at most once (InputManager::pollGt911, the 0x10 bit).
//   pressed: the down edge.
//   tapped:  the up edge of a press that did not reach the hold threshold.
//   held:    the hold threshold crossed (700 ms, InputManager.h
//            HOME_KEY_LONG_PRESS_MS). The SDK fires it from a LATCHED down
//            state, so after a missed up edge it can belong to a press that
//            is already over.
struct HomeKeyEdges {
  bool pressed = false;
  bool tapped = false;
  bool held = false;
};

class HomeKeyRecogniser {
 public:
  // A second press counts as a double tap when it lands within this long of
  // the first tap's release. 500 ms, not Android's 300: measured on our key,
  // a deliberate double tap's release-to-release spread 144 to 412 ms on
  // 2026-12-14, and 300 was too short in September (docs/input-gestures.md).
  // Timed release to PRESS, so the second tap's own duration no longer counts
  // against it.
  static constexpr uint32_t kDoubleTapWindowMs = 500;

  // How much poll lateness a second press is forgiven. The press is only seen
  // at a poll, so it happened somewhere after the previous poll. When that
  // previous poll was still inside the window, the press may have been in time
  // and the double tap wins. Bounded, because a 3 s loop stall (T-2032) must not
  // turn two separate taps a second apart into a lock toggle. 300 ms is T-266's
  // step 3 gate: the loop's worst gap on the map was 89 ms on an X4 Pro and
  // 273 ms on a T5 S3 Pro after step 2.
  static constexpr uint32_t kLateCreditMs = 300;

  // A single tap is a Confirm: it acts on whatever is under the cursor, and
  // after a long stall that is no longer what the rider aimed at. Older than
  // this from its release, it is dropped instead of fired. A double tap and a
  // hold never age: they toggle a mode, and the mode is still the one the rider
  // meant to toggle.
  static constexpr uint32_t kTapMaxAgeMs = 1500;

  // What one step decided, plus up to two trace words for the HKEY log. The
  // trace is not part of the decision; it is what lets a thumb test tell a
  // gesture never made from one made and dropped.
  struct Step {
    HomeKeyGesture gesture = HomeKeyGesture::None;
    const char* events[2] = {nullptr, nullptr};
  };

  // doubleTapEnabled is false on a board whose key carries no double tap
  // (TouchPolicy::homeKeyDoubleTapLocksTouch()): there a tap fires on release
  // with no window and no latency, and a hold passes straight through, which is
  // what those boards did before this class existed.
  Step step(uint32_t now, const HomeKeyEdges& edges, bool doubleTapEnabled) {
    Step s;
    uint8_t n = 0;
    const auto note = [&](const char* e) {
      if (n < 2) s.events[n++] = e;
    };
    const uint32_t previousPoll = lastPollAt;
    lastPollAt = now;

    if (!doubleTapEnabled) {
      pendingTap = false;
      swallowPress = false;
      if (edges.held) {
        s.gesture = HomeKeyGesture::LongPress;
        note("hold");
      } else if (edges.tapped) {
        s.gesture = HomeKeyGesture::Tap;
        note("tap");
      }
      return s;
    }

    // The second press. Decided on the down edge, the way Android's
    // GestureDetector calls onDoubleTap on the second ACTION_DOWN: the lock
    // toggles as the finger lands, and a release lost in a stall cannot undo it.
    // This is also CrossPoint's second-contact rule (HomeButtonInput.h) in its
    // strongest form -- a press inside the window keeps the double tap, however
    // late its release.
    if (pendingTap && edges.pressed && previousPoll - tapReleasedAt < kDoubleTapWindowMs &&
        now - tapReleasedAt < kDoubleTapWindowMs + kLateCreditMs) {
      pendingTap = false;
      swallowPress = true;
      tapSpentThisPress = true;
      s.gesture = HomeKeyGesture::DoubleTap;
      note("double");
      return s;
    }

    // The window ran out with no second press: the first tap was a tap. First,
    // so a press read late in this same poll starts a gesture of its own.
    if (pendingTap && now - tapReleasedAt >= kDoubleTapWindowMs) {
      pendingTap = false;
      if (now - tapReleasedAt > kTapMaxAgeMs) {
        note("confirm_stale");
      } else {
        s.gesture = HomeKeyGesture::Tap;
        note("confirm");
      }
    }

    if (edges.pressed) {
      // A new press: whatever the last one was spent on no longer applies.
      swallowPress = false;
      tapSpentThisPress = false;
      note("press");
    }

    if (edges.held) {
      if (swallowPress) {
        // The press that completed a double tap, held on: it already did its job.
        note("hold_swallowed");
      } else if (tapSpentThisPress) {
        // A hold with no press edge since a tap. The SDK cannot produce it --
        // a tap edge clears its down state (InputManager::pollGt911), and a
        // hold needs that state -- so this is reachable only if a pump was
        // skipped. Kept as a guard, not as the fix for the 2026-09-05 shape:
        // there the RELEASE was lost, no tap edge came, and the latched hold
        // that follows is indistinguishable from a real one by edges alone
        // (both are a press edge and then silence). That stays open:
        // docs/input-gestures.md, "One recogniser, 2026-12-14".
        note("hold_ignored");
      } else if (s.gesture == HomeKeyGesture::None) {
        s.gesture = HomeKeyGesture::LongPress;
        note("hold");
      } else {
        // Unreachable from the SDK's edges: a hold needs 700 ms of press, and a
        // tap pending that long has already resolved at an earlier poll. Named
        // anyway, so the log shows it rather than a hold that silently vanished.
        note("hold_lost");
      }
      return s;
    }

    if (edges.tapped) {
      tapSpentThisPress = true;
      if (swallowPress) {
        // The release of the press that completed a double tap emits nothing.
        swallowPress = false;
        note("release_swallowed");
      } else {
        pendingTap = true;
        tapReleasedAt = now;
        note("raw_tap");
      }
    }
    return s;
  }

  bool tapPending() const { return pendingTap; }

 private:
  uint32_t tapReleasedAt = 0;
  uint32_t lastPollAt = 0;
  bool pendingTap = false;
  // The current press completed a double tap; its hold and release are its own.
  bool swallowPress = false;
  // A tap (or a double tap) has already been made of the current press.
  bool tapSpentThisPress = false;
};
