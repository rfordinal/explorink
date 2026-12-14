#pragma once

#include <GfxRenderer.h>
#include <HalGPIO.h>

#include "MappedInputManager.h"
#include "TouchPolicy.h"
#include "components/UITheme.h"

// A tap on a screen's own content -- a list row, a lock cell, a zone of a page --
// in either touch mode.
//
// Why it exists: MappedInputManager::wasScreenTapped() answers only in
// TOUCH_ANYWHERE. The T5 S3 Pro runs TOUCH_BUTTONS_ONLY and has two physical keys
// (Back, Confirm), so on that board a list row, a lock cell and a page were not
// touchable at all and every other action hung on an 80x40 or 30 px hint box --
// the maintainer's report off board A, 2026-11-30. In TOUCH_BUTTONS_ONLY the hint
// boxes are already turned into buttons by the theme, so a tap inside their bands
// is refused here: otherwise one tap on "Down" would also select whatever row lies
// under the side box.
namespace contenttap {

inline bool inRect(const int x, const int y, const Rect& r) {
  return r.width > 0 && r.height > 0 && x >= r.x && x < r.x + r.width && y >= r.y && y < r.y + r.height;
}

inline bool wasTapped(const MappedInputManager& input, const GfxRenderer& renderer, int& x, int& y) {
  if (TouchPolicy::touchAnywhere()) return input.wasScreenTapped(x, y);
  if (!TouchPolicy::touchHintBoxes()) return false;
  float nx = 0.0f;
  float ny = 0.0f;
  if (!gpio.wasTouchTap(nx, ny)) return false;
  renderer.tapToLogical(nx, ny, x, y);
  // Only a box that is a button right now: a band with no labelled box in it (the
  // wallet viewer with its strip hidden) is page, and refusing the whole band left
  // dead strips in the page's tap zones (review, 2026-12-01).
  const int w = renderer.getScreenWidth();
  const int h = renderer.getScreenHeight();
  Rect box;
  for (int i = 0; i < 4; ++i) {
    if (GUI.frontHintBox(i, w, h, box) && inRect(x, y, box)) return false;
  }
  for (int i = 0; i < 2; ++i) {
    if (GUI.sideHintBox(i, w, h, box) && inRect(x, y, box)) return false;
  }
  return true;
}

}  // namespace contenttap
