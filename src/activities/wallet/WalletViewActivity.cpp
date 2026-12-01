#include "WalletViewActivity.h"

#include <Arduino.h>
#include <HalGPIO.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Logging.h>

#include <cstdio>
#include <cstring>

#include "MappedInputManager.h"
#include "WalletCryptoDevice.h"
#include "WalletTitle.h"
#include "activities/ActivityManager.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/ContentTap.h"

namespace {

constexpr const char* kLogTag = "WALLETVIEW";

// How long CONFIRM has to be held to mean "the other version of this page"
// instead of "next level". Long enough that a normal press cannot reach it, short
// enough to be usable in gloves.
constexpr uint32_t kGreyHoldMs = 700;

// Direction glyphs, exactly the map's (MapActivity.cpp, drawPanSideHints and the
// Observe front hints). Side boxes draw their text rotated 90 degrees clockwise
// (BaseTheme::drawSideButtonHints), so the top box (Up) gets "->" and the bottom
// (Down) "<-" -- confirmed on hardware for the map. Front boxes are not rotated.
constexpr const char* kArrowLeft = "←";
constexpr const char* kArrowRight = "→";
constexpr const char* kArrowSideUp = "→";
constexpr const char* kArrowSideDown = "←";

// A missing file, as opposed to a damaged or foreign one. Only these mean "this
// level is not here"; anything else is a real fault and keeps its failure screen.
bool levelFileMissing(const wallet::Error e) {
  return e == wallet::Error::NoAsset || e == wallet::Error::NotInManifest;
}

}  // namespace

WalletViewActivity::WalletViewActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, const int itemIndex,
                                       const char* title, const uint16_t pageCount)
    : Activity("WalletView", renderer, mappedInput), itemIndex_(itemIndex), pageCount_(pageCount) {
  if (title != nullptr) {
    std::strncpy(title_, title, sizeof(title_) - 1);
    title_[sizeof(title_) - 1] = '\0';
  }
}

void WalletViewActivity::onEnter() {
  Activity::onEnter();
  pageIndex_ = 0;
  level_ = wallet::Level::Fit;
  col_ = 0;
  row_ = 0;
  winNativeX_ = 0;
  winNativeY_ = 0;
  // showCurrent() positions the view once it knows which source this level has.
  needsReposition_ = true;
  usingGrey_ = false;
  lastFrameWasGrey_ = false;
  confirmDownMs_ = 0;
  for (bool& m : levelMissing_) m = false;
  for (bool& g : greyFailed_) g = false;
  for (bool& g : greyOnPhone_) g = false;
  for (bool& g : greyChecked_) g = false;
  overlayWanted_ = true;
  overlayOnPanel_ = false;
  failureOnPanel_ = false;
  // A switch flipped while the browse list was up has already been accounted for by
  // the frame below; without this the first loop() would repaint the same window a
  // second time, which is 1.7 s of HALF for nothing.
  wallet::grey::consumeRepaintRequest();
  // HALF on entry to an item: the list is on the panel and a differential
  // refresh cannot clear a frame it never saw (../../../docs/refresh-modes.md).
  showCurrent(HalDisplay::HALF_REFRESH);
}

void WalletViewActivity::onExit() {
  // Leaving means the next screen paints its own frame, so the grey one is off the
  // glass -- the status must not keep claiming the panel carries it. The capture
  // registration goes for the same reason plus a harder one: this reader is about to
  // be deleted, and ActivityManager::exitActivity drops it too.
  wallet::grey::noteBwFrame();
  greyPage_.releaseReplaySource();
  Activity::onExit();
}

void WalletViewActivity::loop() {
  Activity::loop();

  // The wallet key dies if the rider walks away with a wallet screen up. Touched by
  // any button, so the timeout measures idleness and not how long the screen has
  // been open (docs/wallet-crypto.md, "The key's lifetime").
  auto& session = wallet::Session::instance();
  if (mappedInput.wasAnyPressed() || mappedInput.wasAnyReleased()) session.touch();
  if (session.expireIfIdle()) {
    onGoHome(HomeMenuItem::WALLET);
    return;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    finish();
    return;
  }

  // A host flipped the grey switch (CMD:WALLETGREY) while this document was on the
  // panel. Repaint it rather than making somebody leave the screen and come back:
  // the whole value of the A/B is seeing the same window both ways.
  if (wallet::grey::consumeRepaintRequest()) {
    showCurrent(HalDisplay::HALF_REFRESH);
    return;
  }

#if defined(ENABLE_WALLET_TEST_CMDS) && ENABLE_WALLET_TEST_CMDS
  if (mappedInput.wasPressed(MappedInputManager::Button::Confirm)) confirmDownMs_ = millis();
#endif

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
#if defined(ENABLE_WALLET_TEST_CMDS) && ENABLE_WALLET_TEST_CMDS
    // Held, not pressed: the grey switch. A lab affordance, in a lab build -- see
    // the header. confirmDownMs_ is 0 when the press itself was consumed by another
    // screen, and that counts as a short press.
    const uint32_t heldMs = confirmDownMs_ != 0 ? millis() - confirmDownMs_ : 0;
    confirmDownMs_ = 0;
    if (heldMs >= kGreyHoldMs) {
      const bool on = wallet::grey::toggle();
      LOG_INF(kLogTag, "grey switch %s by a %lu ms hold", on ? "ON" : "OFF", static_cast<unsigned long>(heldMs));
      // consumeRepaintRequest() above would catch this on the next loop; repaint now
      // so the press feels like a press.
      wallet::grey::consumeRepaintRequest();
      showCurrent(HalDisplay::HALF_REFRESH);
      return;
    }
#endif
    cycleLevel();
    return;
  }

  // One press, one stable screen. No held-button repeat: a FAST refresh is 500 ms
  // of waveform and a windowed page-image read is another 283 ms (measured,
  // ../../../docs/wallet-viewer.md), so a repeat would queue frames the rider
  // never sees. Design B changed the *size* of a step, not this.
  //
  // The steps are named for what the rider feels, not for a native axis. See the
  // axis note above stepView(): `windowStepX` is a step DOWN the document and
  // `windowStepY` a step ACROSS it, because the payload is stored rotated.
  const wallet::PageImageSpec& spec = activeSpec();
  const int stepDown =
      usingPageImage_ ? static_cast<int>(spec.windowStepX > 0 ? spec.windowStepX : renderer.getDisplayWidth()) : 1;
  const int stepAcross =
      usingPageImage_ ? static_cast<int>(spec.windowStepY > 0 ? spec.windowStepY : renderer.getDisplayHeight()) : 1;

  if (mappedInput.wasReleased(MappedInputManager::Button::Left)) {
    moveAcross(+stepAcross);
    return;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Right)) {
    // Where nothing can move across -- FIT, always -- the right-hand box is
    // "Hide", so the same key takes the controls off the page and puts them back.
    if (acrossLimitOfView() == 0) {
      toggleChrome();
    } else {
      moveAcross(-stepAcross);
    }
    return;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Up)) {
    moveDown(-1, stepDown);
    return;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Down)) {
    moveDown(+1, stepDown);
    return;
  }

  // A tap on the page itself. On the T5 S3 Pro only Back and OK are keys; every
  // other action was an 80x40 or 30 px box (the wallet UX review, 2026-11-30), so
  // the page answers by zone: its outer columns and rows step, its middle shows or
  // hides the controls. The boxes, when shown, are the labelled copy of the same
  // actions, and a tap inside their bands is the theme's (contenttap).
  int tapX = 0;
  int tapY = 0;
  if (contenttap::wasTapped(mappedInput, renderer, tapX, tapY)) {
    // A raw tap is not one of the presses the idle clock counts at the top of
    // loop(), so it is counted here: a rider reading by tap must not be locked out.
    session.touch();
    onPageTap(tapX, tapY, stepDown, stepAcross);
    return;
  }
}

void WalletViewActivity::moveAcross(const int across) {
  if (stepView(0, across)) {
    // Panning is the rider using the controls, so the page gets the whole panel.
    overlayWanted_ = false;
    showCurrent(HalDisplay::FAST_REFRESH);
  } else {
    showOverlayAgain();  // against an edge: show what the keys do from here
  }
}

void WalletViewActivity::moveDown(const int dir, const int stepDown) {
  if (verticalAxisIdle()) {
    if (stepPage(dir)) {
      overlayWanted_ = true;  // a new page: say which one
      showCurrent(HalDisplay::HALF_REFRESH);
    } else {
      showOverlayAgain();
    }
    return;
  }
  if (stepView(dir * stepDown, 0)) {
    overlayWanted_ = false;
    showCurrent(HalDisplay::FAST_REFRESH);
  } else {
    showOverlayAgain();
  }
}

void WalletViewActivity::toggleChrome() {
  // Hiding is the moment a grey page turns grey: it is drawn only without the
  // strip (showCurrent), so the 2.6 s grey frame happens when the rider asks for
  // the clean page and never on a timer while somebody else holds the device.
  // On a failure screen there is no strip to show or hide, and redrawing would
  // only fail again with a HALF flash for a key nothing labels (review round 3).
  if (failureOnPanel_) return;
  overlayWanted_ = !overlayOnPanel_;
  showCurrent(HalDisplay::FAST_REFRESH);
}

void WalletViewActivity::onPageTap(const int x, const int y, const int stepDown, const int stepAcross) {
  const int w = renderer.getScreenWidth();
  const int h = renderer.getScreenHeight();
  const bool zoomed = acrossLimitOfView() > 0 || !verticalAxisIdle();
  if (!zoomed) {
    // FIT: thirds. Outer thirds turn the page, the middle shows or hides.
    if (pageCount_ > 1 && x < w / 3) {
      moveDown(-1, stepDown);
    } else if (pageCount_ > 1 && x >= w - w / 3) {
      moveDown(+1, stepDown);
    } else {
      toggleChrome();
    }
    return;
  }
  // Zoomed: a quarter at each side pans across, a fifth at top and bottom pans
  // down the page, the middle shows or hides.
  if (x < w / 4) {
    moveAcross(+stepAcross);
  } else if (x >= w - w / 4) {
    moveAcross(-stepAcross);
  } else if (y < h / 5) {
    moveDown(-1, stepDown);
  } else if (y >= h - h / 5) {
    moveDown(+1, stepDown);
  } else {
    toggleChrome();
  }
}

uint32_t WalletViewActivity::acrossLimitOfView() const {
  if (usingPageImage_) return acrossLimit();
  return currentGrid().cols > 1 ? 1 : 0;
}

const wallet::PageImageSpec& WalletViewActivity::activeSpec() const {
  return usingGrey_ ? greyPage_.spec() : page_.spec();
}

uint32_t WalletViewActivity::downLimit() const {
  // Down the document is native x, whose travel is a byte count times eight, so
  // every reachable origin on this axis is 8-aligned by construction. A grey plane
  // has the same 1bpp stride as the 1bpp page image, so the same arithmetic holds.
  return wallet::maxWindowX(activeSpec(), renderer.getDisplayWidthBytes());
}

uint32_t WalletViewActivity::acrossLimit() const {
  const uint32_t span = activeSpec().nativeHeight;
  const uint32_t window = renderer.getDisplayHeight();
  return span > window ? span - window : 0;
}

bool WalletViewActivity::verticalAxisIdle() const {
  // A page image with no room to travel down has nothing to pan; a one-row grid
  // has no row to step. Same question, two sources. At FIT the page image is
  // exactly one panel, so both limits are zero and the side buttons turn pages --
  // the same behaviour the tile path had.
  if (usingPageImage_) return downLimit() == 0;
  return currentGrid().rows <= 1;
}

void WalletViewActivity::jumpToLevelDefault() {
  if (usingPageImage_) {
    // Design B's focal *point*, not a focal tile: the window opens where the
    // generator says the content is, clamped into the image.
    const wallet::PageImageSpec& page = activeSpec();
    winNativeX_ = wallet::clampWindowOrigin(static_cast<int32_t>(page.focalX), downLimit(), 0);
    winNativeY_ = wallet::clampWindowOrigin(static_cast<int32_t>(page.focalY), acrossLimit(), 0);
    // focalX is 8-aligned by the generator and downLimit() is a byte count times
    // eight, so the clamp cannot produce anything else. Refused rather than
    // rounded: rounding would hide a generator bug behind a half-pixel shift.
    if ((winNativeX_ % 8) != 0) {
      LOG_ERR(kLogTag, "focalX %u is not 8-aligned; opening at 0", static_cast<unsigned>(page.focalX));
      winNativeX_ = 0;
    }
    return;
  }
  const wallet::LevelGrid& grid = currentGrid();
  const uint8_t cols = grid.cols > 0 ? grid.cols : 1;
  const uint8_t rows = grid.rows > 0 ? grid.rows : 1;
  col_ = grid.defaultCol < cols ? grid.defaultCol : 0;
  row_ = grid.defaultRow < rows ? grid.defaultRow : 0;
}

void WalletViewActivity::cycleLevel() {
  // Not the top-left of the new level: it opens at that level's own focal point
  // (page image) or focal tile (tile grid). Carrying the old position across
  // would land the rider somewhere they never pointed at -- the levels are
  // different sizes, so there is no honest mapping between their coordinates.
  //
  // A level whose file is missing is skipped rather than shown as a failure: the
  // phone holds 1:1 back until the rider asks for it (T-2123), so it is the normal
  // case, not a fault. At most kLevelCount tries, so a page with no level on the
  // card at all ends on the failure screen instead of spinning.
  const wallet::Level from = level_;
  for (uint8_t tries = 0; tries < wallet::kLevelCount; ++tries) {
    level_ = nextShownLevel();
    needsReposition_ = true;
    overlayWanted_ = true;
    probingLevel_ = true;
    // HALF on a level change: the whole image changes, and the previous level is
    // a different picture, not a shifted one.
    const bool shown = showCurrent(HalDisplay::HALF_REFRESH);
    probingLevel_ = false;
    if (shown || !levelFileMissing(error_)) return;  // drawn, or a real fault already on screen
    LOG_INF(kLogTag, "item %d page %d has no %s file; skipped", itemIndex_, pageIndex_, wallet::levelName(level_));
    levelMissing_[static_cast<uint8_t>(level_)] = true;
    if (level_ == from) break;
  }
  drawFailure(HalDisplay::HALF_REFRESH);
}

wallet::Level WalletViewActivity::nextShownLevel() const {
  wallet::Level next = wallet::nextLevel(level_);
  for (uint8_t i = 0; i < wallet::kLevelCount && levelMissing_[static_cast<uint8_t>(next)]; ++i) {
    next = wallet::nextLevel(next);
  }
  return next;
}

void WalletViewActivity::showOverlayAgain() {
  // Already up: a second identical frame would be a refresh that changes nothing.
  // On a failure screen there is no strip to bring back, and the redraw would only
  // fail again with a HALF flash (review round 4, same as toggleChrome).
  if (overlayOnPanel_ || failureOnPanel_) return;
  overlayWanted_ = true;
  showCurrent(HalDisplay::FAST_REFRESH);
}

// ## The axis note
//
// A page image is stored panel-native, which means it is the document turned a
// quarter. `GfxRenderer::rotateCoordinates()` maps logical portrait (x, y) to
// panel (y, panelHeight - 1 - x) (GfxRenderer.cpp:216-223), so in the stored
// image:
//
//   native x  = logical y   -> runs DOWN the document. 0 is the top.
//               This is also the byte-offset axis (a row read starts at x/8), so
//               this is the axis that must stay 8-aligned.
//   native y  = logicalWidth - 1 - logical x  -> runs ACROSS the document,
//               INVERTED. The largest native y is the document's LEFT edge.
//
// Verified by rendering the corners through the host preview
// (test/wallet_preview): native (0, max) is the top-left of the page, title and
// left margin. Wiring these the wrong way round rotates the pan by ninety
// degrees, and wiring the sign the wrong way makes LEFT go right -- both were
// caught here before this code ever reached the panel.
//
// So: `down` is a delta on native x, `across` is a delta on native y with LEFT
// positive.
bool WalletViewActivity::stepView(const int down, const int across) {
  if (usingPageImage_) {
    const uint32_t nextX = wallet::clampWindowOrigin(static_cast<int32_t>(winNativeX_) + down, downLimit(), 0);
    const uint32_t nextY = wallet::clampWindowOrigin(static_cast<int32_t>(winNativeY_) + across, acrossLimit(), 0);
    if (nextX == winNativeX_ && nextY == winNativeY_) return false;
    winNativeX_ = nextX;
    winNativeY_ = nextY;
    return true;
  }

  // Tile grid: one column, one row. `across` positive is LEFT, and a tile column
  // grows to the right, so the sign flips here.
  const wallet::LevelGrid& grid = currentGrid();
  const int cols = grid.cols > 0 ? grid.cols : 1;
  const int rows = grid.rows > 0 ? grid.rows : 1;
  int nextCol = static_cast<int>(col_) + (across < 0 ? 1 : (across > 0 ? -1 : 0));
  int nextRow = static_cast<int>(row_) + (down > 0 ? 1 : (down < 0 ? -1 : 0));
  // Clamp, never wrap: at the edge of a document the next press does nothing,
  // which is what a piece of paper does.
  if (nextCol < 0) nextCol = 0;
  if (nextCol >= cols) nextCol = cols - 1;
  if (nextRow < 0) nextRow = 0;
  if (nextRow >= rows) nextRow = rows - 1;
  if (nextCol == static_cast<int>(col_) && nextRow == static_cast<int>(row_)) return false;
  col_ = static_cast<uint8_t>(nextCol);
  row_ = static_cast<uint8_t>(nextRow);
  return true;
}

bool WalletViewActivity::stepPage(const int delta) {
  const int pages = pageCount_ > 0 ? pageCount_ : 1;
  int next = pageIndex_ + delta;
  if (next < 0) next = 0;
  if (next >= pages) next = pages - 1;
  if (next == pageIndex_) return false;
  pageIndex_ = next;
  // A new page is a new document surface: start at its FIT view, positioned at
  // whatever that level's focal point turns out to be.
  level_ = wallet::Level::Fit;
  needsReposition_ = true;
  // Another page may hold levels this one did not.
  for (bool& m : levelMissing_) m = false;
  for (bool& g : greyFailed_) g = false;
  for (bool& g : greyOnPhone_) g = false;
  for (bool& g : greyChecked_) g = false;
  return true;
}

bool WalletViewActivity::showGreyPage(const wallet::PageLookup& page, const wallet::PageImageSpec& src,
                                      const wallet::GreyForm form, bool& fatal) {
  fatal = false;
  const wallet::GreyOutcome opened = greyPage_.open(src, renderer, form);
  if (opened != wallet::GreyOutcome::Ok) {
    LOG_ERR(kLogTag, "grey page not opened: %s", wallet::greyOutcomeName(opened));
    // A capability answer is not the card's fault, so the caller draws the 1bpp
    // version of the same document. Anything else is a wrong or missing file and
    // must be said out loud -- the rider asked for grey and did not get it.
    fatal = !wallet::greyOutcomeIsCapability(opened);
    error_ = wallet::greyOutcomeToError(opened);
    return false;
  }
  // The caller picked a source whose extent is the page image's; the plane stride
  // must agree as well, or the window limits would not be the 1bpp page's.
  if (page.pageImage.present && greyPage_.spec().rowBytes != page.pageImage.rowBytes) {
    LOG_ERR(kLogTag, "grey plane row %u B and 1bpp row %u B disagree: not the same window",
            static_cast<unsigned>(greyPage_.spec().rowBytes), static_cast<unsigned>(page.pageImage.rowBytes));
  }

  usingPageImage_ = true;
  usingGrey_ = true;
  if (needsReposition_) {
    jumpToLevelDefault();
    needsReposition_ = false;
  } else {
    winNativeX_ = wallet::clampWindowOrigin(static_cast<int32_t>(winNativeX_), downLimit(), 0);
    winNativeY_ = wallet::clampWindowOrigin(static_cast<int32_t>(winNativeY_), acrossLimit(), 0);
  }

  wallet::GreyTimings timings;
  wallet::GreyOutcome outcome = wallet::GreyOutcome::Ok;
  {
    // The longest lock the wallet takes by a wide margin: three windows off the
    // card and two full waveforms, ~2 s. Everything inside it reads or writes the
    // framebuffer or the controller, which the render task also owns.
    RenderLock lock;
    outcome = greyPage_.render(winNativeX_, winNativeY_, renderer, wallet::grey::baseMode(), timings);
  }
  wallet::grey::noteGreyAttempt(outcome, timings);
  if (outcome != wallet::GreyOutcome::Ok) {
    LOG_ERR(kLogTag, "grey frame failed: %s", wallet::greyOutcomeName(outcome));
    fatal = !wallet::greyOutcomeIsCapability(outcome);
    error_ = wallet::greyOutcomeToError(outcome);
    usingGrey_ = false;
    // Whatever the panel now holds, the cleanup ran inside render(), so the next
    // refresh is an ordinary one: the caller draws the same page in 1bpp.
    noteBwFrameOnPanel();
    return false;
  }

  lastFrameWasGrey_ = true;
  error_ = wallet::Error::None;
  // One line, one frame, every stage separate. `card_*` is the SD card, everything
  // else is the panel -- which is the split the plan predicted and this measures
  // (docs/wallet-grey.md, "What grey costs").
  LOG_INF(kLogTag,
          "WALLETGREY mode=grey base=%s card_base_us=%lu base_us=%lu card_planes_us=%lu planes_us=%lu nudge_us=%lu "
          "cleanup_us=%lu total_us=%lu total_ms=%lu card_bytes=%lu win=%lu,%lu",
          wallet::grey::baseModeName(), static_cast<unsigned long>(timings.baseCardUs),
          static_cast<unsigned long>(timings.baseDisplayUs), static_cast<unsigned long>(timings.planeCardUs),
          static_cast<unsigned long>(timings.planeWriteUs), static_cast<unsigned long>(timings.nudgeUs),
          static_cast<unsigned long>(timings.cleanupUs), static_cast<unsigned long>(timings.totalUs),
          static_cast<unsigned long>(timings.totalUs / 1000), static_cast<unsigned long>(timings.cardBytes),
          static_cast<unsigned long>(winNativeX_), static_cast<unsigned long>(winNativeY_));
  return true;
}

// Every BW frame this screen puts on the panel goes through here. Three facts move
// together and getting them out of step is how a host ends up believing the wrong
// picture: the refresh cadence (grey residue needs a HALF after it), the status
// ledger's "the glass carries grey" flag, and the capture registration -- whose
// planes describe the grey frame this BW frame just replaced.
void WalletViewActivity::noteBwFrameOnPanel() {
  lastFrameWasGrey_ = false;
  wallet::grey::noteBwFrame();
  greyPage_.releaseReplaySource();
}

void WalletViewActivity::logOneBppCost(const uint32_t cardUs, const uint32_t refreshUs, const uint32_t cardBytes) {
  wallet::grey::recordOneBpp(cardUs, refreshUs, cardBytes);
  LOG_INF(kLogTag, "WALLETGREY mode=1bpp card_us=%lu refresh_us=%lu total_us=%lu total_ms=%lu card_bytes=%lu",
          static_cast<unsigned long>(cardUs), static_cast<unsigned long>(refreshUs),
          static_cast<unsigned long>(cardUs + refreshUs), static_cast<unsigned long>((cardUs + refreshUs) / 1000),
          static_cast<unsigned long>(cardBytes));
}

bool WalletViewActivity::showCurrent(const HalDisplay::RefreshMode mode) {
  wallet::PageLookup page;
  if (!wallet::Store::lookupPage(itemIndex_, pageIndex_, level_, col_, row_, page, error_)) {
    // Zero the grid so the arrows have nowhere to step: a failed lookup means we
    // do not know the shape of this level, and stepping against a stale grid
    // would ask for tiles that may not exist either.
    for (uint8_t i = 0; i < wallet::kLevelCount; ++i) grid_[i] = wallet::LevelGrid{};
    usingPageImage_ = false;
    usingGrey_ = false;
    page_.close();
    greyPage_.close();
    return fail();
  }
  // The grid is refreshed on every screen, so the arrows always clamp against
  // the page actually on the panel.
  for (uint8_t i = 0; i < wallet::kLevelCount; ++i) grid_[i] = page.grid[i];
  if (page.pageCount > 0) pageCount_ = page.pageCount;
  if (page.title[0] != '\0') std::memcpy(title_, page.title, sizeof(title_));

  // Grey residue ghosts the frame that follows it, and a plain fast diff cannot
  // clear it (docs/eink-grayscale.md; the reader forces the same cadence at
  // EpubReaderActivity.cpp:1560-1567). So the first BW frame after a grey one is
  // HALF even where the interaction would normally buy a FAST.
  HalDisplay::RefreshMode bwMode = mode;
  if (lastFrameWasGrey_ && mode == HalDisplay::FAST_REFRESH) {
    bwMode = HalDisplay::HALF_REFRESH;
    LOG_INF(kLogTag, "FAST promoted to HALF: the frame on the panel is a grey one");
  }

  // Grey wins over both when the switch is on and this level has a grey asset: it
  // is the same window of the same page, and only the waveform differs (P2b,
  // ../../../docs/wallet-grey.md). Off by default, so a card with no grey assets
  // and a build nobody switched behave exactly as before.
  // The document decides, the switch overrides. `CMD:WALLETGREY on` forces grey
  // wherever the assets are on the card (a lab affordance for comparing the two
  // on the panel -- the phone sends no grey for a black-and-white document, so a
  // B&W one has grey only if an earlier sync left it there); left alone, a document gets grey only if it asked for it. Grey costs
  // 2,604 ms a frame against ~570 ms, so it is not something to hand a rider by
  // default (../../../docs/wallet-grey.md).
  // Only on a panel that can draw grey at all. The X4 Pro answers no_grey_support
  // (measured 2026-12-01); without this it would probe for a 2bpp page and say
  // "grey on phone" over a document no grey could ever change (T-196).
  const bool greyWanted = (wallet::grey::enabled() || page.wantsGrey) && renderer.supportsStripGrayscale();
  // While the overlay is wanted, a grey page is shown in its 1bpp form with the
  // strip on it, and the grey frame replaces it when the strip times out. A grey
  // frame cannot carry the strip: the plane nudge would darken it, and taking it
  // off would cost a whole grey frame anyway. The first version simply drew no
  // strip on grey -- and a photo from the phone is grey by default, so the first
  // real document on board A showed no controls at all, the exact T-2122 report
  // (2026-11-30). Every grey level ships its 1bpp page image beside the planes
  // (WalletSyncPlan), so the fallback is the same page, drawn sooner.
  const bool overlayFirst = overlayWanted_ && page.pageImage.present;
  // Grey only where it is the same picture as the 1bpp page image. The phone bakes
  // grey planes one screen large at every level (960x540 on board A) while DETAIL
  // and 1:1 page images are 1920x1080 and 2576x1819: drawn grey, the view took its
  // travel limits from the one-screen planes, both were zero, and no arrow could
  // move -- "I cannot zoom, cannot pan, nothing", the maintainer on board A,
  // 2026-11-30. A level whose grey does not match is shown in 1bpp, which pans.
  // A level with no 1bpp page image is never grey either: it could never show the
  // strip, and every toggle would redraw the same 2.6 s grey frame (review,
  // 2026-12-01). Every level the phone or walletgen builds carries one.
  // Which grey, if any (T-196). The plane set (assetType 7) when it is the same
  // picture as the page image -- FIT, in practice -- because it streams with no
  // unpack. Otherwise the whole-page 2bpp (assetType 6), which windows and pans
  // like the 1bpp page image. Otherwise none: the level is drawn in 1bpp, which
  // pans. Never the plane set at DETAIL or 1:1: it is one screen, its travel
  // limits were zero and no arrow could move (board A, 2026-11-30). And never
  // grey on a level with no 1bpp page image: it could not show the strip.
  const bool planesMatch = page.pageImage.present && page.greyPlanes.present &&
                           page.greyPlanes.nativeWidth == page.pageImage.nativeWidth &&
                           page.greyPlanes.nativeHeight == page.pageImage.nativeHeight &&
                           page.greyPlanes.rowBytes == page.pageImage.rowBytes;
  const bool imageMatches = page.pageImage.present && page.greyImage.present &&
                            page.greyImage.nativeWidth == page.pageImage.nativeWidth &&
                            page.greyImage.nativeHeight == page.pageImage.nativeHeight;
  // A whole-page grey the phone has not sent yet is known before the strip goes
  // up, not after Hide: otherwise the rider would see dither with no strip to say
  // why. One Storage.exists() per page and level, remembered.
  const uint8_t li = static_cast<uint8_t>(level_);
  if (greyWanted && !planesMatch && imageMatches && !greyChecked_[li]) {
    greyChecked_[li] = true;
    char path[wallet::kAssetPathBufBytes];
    if (wallet::buildAssetPath(page.greyImage.assetId, path, sizeof(path)) && !Storage.exists(path)) {
      greyOnPhone_[li] = true;
      LOG_INF(kLogTag, "%s grey %s is not on the card yet: drawn in 1bpp", wallet::levelName(level_),
              page.greyImage.assetId);
    }
  }
  const wallet::PageImageSpec* greySrc =
      planesMatch ? &page.greyPlanes : (imageMatches && !greyOnPhone_[li] ? &page.greyImage : nullptr);
  const wallet::GreyForm greyForm = planesMatch ? wallet::GreyForm::Planes : wallet::GreyForm::Image;
  if (greyWanted && greySrc == nullptr && !greyOnPhone_[li] && (page.greyPlanes.present || page.greyImage.present)) {
    LOG_INF(kLogTag, "%s has no grey that covers its %ux%u page image: drawn in 1bpp", wallet::levelName(level_),
            static_cast<unsigned>(page.pageImage.nativeWidth), static_cast<unsigned>(page.pageImage.nativeHeight));
  }
  if (greyWanted && greySrc != nullptr && !overlayFirst && !greyFailed_[static_cast<uint8_t>(level_)]) {
    bool fatal = false;
    if (showGreyPage(page, *greySrc, greyForm, fatal)) {
      // Grey never carries the overlay (header), so none is on the panel now, and
      // its boxes must not stay live as invisible buttons (review, 2026-12-01).
      GUI.forgetHintTargets();
      overlayOnPanel_ = false;
      failureOnPanel_ = false;
      return true;
    }
    // greyMatches guarantees a 1bpp page image, so a grey file that is missing or
    // bad still has the same page to show: draw that rather than replace a good
    // page with a failure screen (review, 2026-12-01). Logged, not silent.
    if (fatal) {
      LOG_ERR(kLogTag, "grey asset failed (error %u); drawing the 1bpp page", static_cast<unsigned>(error_));
      // A whole-page grey that is not on the card is the phone holding it back
      // until the rider asks for full quality (SyncClass.GREY_ZOOM). Said on the
      // strip, so a photo never turns into dither silently.
      // Only when the file is really absent: an open can fail on a file that is
      // there (a card hiccup), and "grey on phone" would then send the rider to
      // the phone for something already on the card (review, 2026-12-01).
      if (greyForm == wallet::GreyForm::Image && error_ == wallet::Error::NoAsset) {
        char path[wallet::kAssetPathBufBytes];
        if (wallet::buildAssetPath(greySrc->assetId, path, sizeof(path)) && !Storage.exists(path)) {
          greyOnPhone_[static_cast<uint8_t>(level_)] = true;
        }
      }
      error_ = wallet::Error::None;
      // Not again on this page and level: a plane-stage failure costs a HALF
      // base flash each time, and every pan or hide would pay it (review round 2).
      greyFailed_[static_cast<uint8_t>(level_)] = true;
    }
    // A capability answer: this panel cannot nudge, or there was no heap for the
    // 8 KB band. The 1bpp page below is the same document.
    LOG_INF(kLogTag, "grey unavailable, drawing the 1bpp page instead");
  }

  // A whole-page image wins when the level offers both: it is the only one of the
  // two that can pan by a fraction of the view, which is the whole point of
  // design B. The tile path below is not dead code -- the generator still emits
  // both and a card in the field may hold either.
  if (page.pageImage.present) {
    if (!page_.open(page.pageImage, renderer, error_)) {
      usingPageImage_ = false;
      return fail();
    }
    usingPageImage_ = true;
    usingGrey_ = false;
    if (needsReposition_) {
      jumpToLevelDefault();
      needsReposition_ = false;
    } else {
      // Re-clamp: nothing guarantees the next page's image is the same shape.
      winNativeX_ = wallet::clampWindowOrigin(static_cast<int32_t>(winNativeX_), downLimit(), 0);
      winNativeY_ = wallet::clampWindowOrigin(static_cast<int32_t>(winNativeY_), acrossLimit(), 0);
    }
    bool drawn = false;
    uint32_t cardUs = 0;
    uint32_t refreshUs = 0;
    {
      // The window is read straight into the framebuffer, which the render task
      // owns too, and the refresh reads the same bytes -- so both are inside one
      // lock. 480 strided reads take 283 ms on the X4 (measured), which makes this
      // the longest lock the wallet takes outside a grey frame.
      RenderLock lock;
      const uint32_t t0 = micros();
      drawn = page_.readWindow(winNativeX_, winNativeY_, renderer, error_);
      const uint32_t t1 = micros();
      cardUs = t1 - t0;
      if (drawn) {
        drawOverlay();
        renderer.displayBuffer(bwMode);
      }
      refreshUs = micros() - t1;
    }
    if (!drawn) {
      return fail();
    }
    noteBwFrameOnPanel();
    // The comparison point the grey numbers are read against, measured on the same
    // page in the same session rather than quoted from a doc.
    logOneBppCost(cardUs, refreshUs,
                  static_cast<uint32_t>(renderer.getDisplayWidthBytes()) * renderer.getDisplayHeight());
    error_ = wallet::Error::None;
    LOG_INF(kLogTag, "item %d page %d %s window %lu,%lu of %ux%u", itemIndex_, pageIndex_, wallet::levelName(level_),
            static_cast<unsigned long>(winNativeX_), static_cast<unsigned long>(winNativeY_),
            static_cast<unsigned>(page_.spec().nativeWidth), static_cast<unsigned>(page_.spec().nativeHeight));
    return true;
  }

  // Tile grid.
  usingPageImage_ = false;
  usingGrey_ = false;
  page_.close();
  if (needsReposition_) {
    jumpToLevelDefault();
    needsReposition_ = false;
    // The focal tile is not the tile the lookup above asked for, so the assetId in
    // hand is the wrong one. Re-run for the tile actually wanted.
    if (!wallet::Store::lookupPage(itemIndex_, pageIndex_, level_, col_, row_, page, error_)) {
      return fail();
    }
  }
  if (!page.assetFound) {
    error_ = wallet::Error::NotInManifest;
    return fail();
  }

  wallet::AssetHeader header;
  bool drawn = false;
  uint32_t cardUs = 0;
  uint32_t refreshUs = 0;
  {
    RenderLock lock;
    const uint32_t t0 = micros();
    drawn = wallet::Store::loadAssetIntoFrameBuffer(page.assetId, renderer, header, error_);
    const uint32_t t1 = micros();
    cardUs = t1 - t0;
    if (drawn) {
      drawOverlay();
      renderer.displayBuffer(bwMode);
    }
    refreshUs = micros() - t1;
  }
  if (!drawn) {
    return fail();
  }
  noteBwFrameOnPanel();
  logOneBppCost(cardUs, refreshUs, header.rawLen);

  error_ = wallet::Error::None;
  LOG_INF(kLogTag, "item %d page %d %s tile %u,%u v%lu", itemIndex_, pageIndex_, wallet::levelName(level_),
          static_cast<unsigned>(col_), static_cast<unsigned>(row_), static_cast<unsigned long>(header.version));
  // header.presentation says which way up the generator laid the document out.
  // The generator writes 1 (upright for a device held in portrait) and rotates
  // the bits at build time to make it so, which is the orientation the rest of
  // the UI already uses -- confirmed on real output (docs/wallet-viewer.md,
  // "What the pictures showed"). Nothing acts on the field: the device rotates
  // nothing either way.
  return true;
}

bool WalletViewActivity::fail() {
  // While cycleLevel() probes, a missing file is its business: nothing is drawn,
  // so the panel keeps the last good frame while the next level is tried.
  if (probingLevel_ && levelFileMissing(error_)) return false;
  drawFailure(HalDisplay::HALF_REFRESH);
  return false;
}

void WalletViewActivity::drawOverlay() {
  failureOnPanel_ = false;  // called on every page frame that reaches the panel in 1bpp
  if (!overlayWanted_) {
    // Taking the boxes off the glass takes them off the input too: a tap where
    // "Right" used to be must reach the page's zones, not pan blind.
    GUI.forgetHintTargets();
    overlayOnPanel_ = false;
    return;
  }
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int pageWidth = renderer.getScreenWidth();
  const int pageHeight = renderer.getScreenHeight();
  const int lineHeight = renderer.getLineHeight(UI_10_FONT_ID);
  const int pages = pageCount_ > 0 ? pageCount_ : 1;

  // Levels the rider can actually reach on this page, for "Zoom 2/3".
  int levels = 0;
  int levelNo = 1;
  for (uint8_t i = 0; i < wallet::kLevelCount; ++i) {
    if (levelMissing_[i]) continue;
    ++levels;
    if (i < static_cast<uint8_t>(level_)) ++levelNo;
  }
  if (levels < 1) levels = 1;

  // What the band names: the document at FIT, the zoom when zoomed. Never a level
  // word ("Detail", "1:1"): the review read those as jargon, and the box under a
  // band that said "Fit" read "Detail", which looked like a contradiction.
  char line[96];
  if (level_ == wallet::Level::Fit) {
    char title[wallet::kTitleBufBytes];
    wallet::displayTitle(title_[0] != '\0' ? title_ : tr(STR_WALLET_UNTITLED), tr(STR_WALLET_PHOTO_TITLE), title,
                         sizeof(title));
    if (pages > 1) {
      snprintf(line, sizeof(line), tr(STR_WALLET_VIEW_PAGE), title, pageIndex_ + 1, pages);
    } else {
      snprintf(line, sizeof(line), "%s", title);
    }
  } else if (pages > 1) {
    snprintf(line, sizeof(line), tr(STR_WALLET_VIEW_ZOOM_PAGE), levelNo, levels, pageIndex_ + 1, pages);
  } else {
    snprintf(line, sizeof(line), tr(STR_WALLET_VIEW_ZOOM), levelNo, levels);
  }
  // A zoomed photo drawn in 1bpp because its grey is still on the phone says so,
  // on the same line: the rider sees dither and is told why (T-196).
  if (level_ != wallet::Level::Fit && greyOnPhone_[static_cast<uint8_t>(level_)]) {
    const size_t at = strlen(line);
    snprintf(line + at, sizeof(line) - at, " - %s", tr(STR_WALLET_GREY_ON_PHONE));
  }

  // Zoomed into a page image: a small outline of the page with the visible window
  // filled, so the rider sees where on the paper they are. Drawn in the same frame,
  // so it costs no refresh of its own.
  constexpr int kMapH = 48;
  const bool showMap = level_ != wallet::Level::Fit && usingPageImage_;
  const int bandHeight = metrics.verticalSpacing * 2 + (showMap ? kMapH : lineHeight);
  const int bandTop = pageHeight - metrics.buttonHintsHeight - bandHeight;
  renderer.fillRect(0, bandTop, pageWidth, pageHeight - bandTop, false);
  renderer.drawLine(0, bandTop, pageWidth - 1, bandTop, true);

  if (showMap) {
    const wallet::PageImageSpec& spec = activeSpec();
    const uint32_t docDown = spec.nativeWidth > 0 ? spec.nativeWidth : 1;  // native x runs down the page
    const uint32_t docAcross = spec.nativeHeight > 0 ? spec.nativeHeight : 1;
    int mapW = static_cast<int>(kMapH * docAcross / docDown);
    if (mapW < 12) mapW = 12;
    if (mapW > kMapH * 2) mapW = kMapH * 2;
    const int mapX = pageWidth - metrics.contentSidePadding - mapW;
    const int mapY = bandTop + metrics.verticalSpacing;
    renderer.drawRect(mapX, mapY, mapW, kMapH, true);
    // Native y runs across the page inverted (the axis note), so the window's
    // left edge in page terms is the across travel still to its left.
    const uint32_t viewDown = renderer.getDisplayWidth();
    const uint32_t viewAcross = renderer.getDisplayHeight();
    const uint32_t leftAcross = acrossLimit() >= winNativeY_ ? acrossLimit() - winNativeY_ : 0;
    const int wx = mapX + static_cast<int>(static_cast<uint64_t>(mapW) * leftAcross / docAcross);
    const int wy = mapY + static_cast<int>(static_cast<uint64_t>(kMapH) * winNativeX_ / docDown);
    int ww = static_cast<int>(static_cast<uint64_t>(mapW) * viewAcross / docAcross);
    int wh = static_cast<int>(static_cast<uint64_t>(kMapH) * viewDown / docDown);
    if (ww < 3) ww = 3;
    if (wh < 3) wh = 3;
    if (wx + ww > mapX + mapW) ww = mapX + mapW - wx;
    if (wy + wh > mapY + kMapH) wh = mapY + kMapH - wy;
    renderer.fillRect(wx, wy, ww, wh, true);
  }
  // A long title is cut with "..." rather than run under the edge: the band is one
  // line on a 480 px panel.
  const int maxW = pageWidth - metrics.contentSidePadding * 2 - (showMap ? kMapH * 2 + metrics.contentSidePadding : 0);
  size_t len = strlen(line);
  while (len > 4 && renderer.getTextWidth(UI_10_FONT_ID, line, EpdFontFamily::BOLD) > maxW) {
    len -= 1;
    // Never cut a UTF-8 sequence: back up over continuation bytes so the "..."
    // replaces whole characters (a Slovak title is mostly two-byte letters).
    while (len > 4 && (static_cast<unsigned char>(line[len - 3]) & 0xC0) == 0x80) --len;
    line[len - 3] = '.';
    line[len - 2] = '.';
    line[len - 1] = '.';
    line[len] = '\0';
  }
  const int textY = bandTop + (bandHeight - lineHeight) / 2;
  const int textW = renderer.getTextWidth(UI_10_FONT_ID, line, EpdFontFamily::BOLD);
  const int textX = showMap ? metrics.contentSidePadding : (pageWidth - textW) / 2;
  renderer.drawText(UI_10_FONT_ID, textX, textY, line, true, EpdFontFamily::BOLD);

  // OK names where it goes: "Zoom +" while there is a deeper level, "Fit" from the
  // deepest. The right-hand pair pans where the view can move across, and where it
  // cannot, the right box is "Hide": the same key that puts the controls back.
  const wallet::Level next = nextShownLevel();
  const char* okLabel = next == wallet::Level::Fit ? tr(STR_WALLET_LEVEL_FIT) : tr(STR_WALLET_ZOOM_IN);
  const bool panAcross = acrossLimitOfView() > 0;
  // Directions are arrows, the same glyphs and the same font the map uses for its
  // pan boxes (MapActivity, drawPanSideHints and the Observe hints): words for a
  // direction were the maintainer's complaint, 2026-12-01, "as in the map". Only
  // the arrow boxes get UI_10 (the one face with U+2190-2193); "Hide" and the
  // other words stay at the theme's size.
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), okLabel, panAcross ? kArrowLeft : "",
                                            panAcross ? kArrowRight : tr(STR_WALLET_HIDE));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4, 0, UI_10_FONT_ID,
                      panAcross ? UI_10_FONT_ID : 0);
  if (verticalAxisIdle()) {
    // At FIT the side pair turns pages, so it is labelled only when there is a page
    // to turn to -- a one-page document gets no side boxes at all.
    GUI.drawSideButtonHints(renderer, pages > 1 && pageIndex_ > 0 ? tr(STR_WALLET_PAGE_PREV) : "",
                            pages > 1 && pageIndex_ + 1 < pages ? tr(STR_WALLET_PAGE_NEXT) : "");
  } else {
    GUI.drawSideButtonHints(renderer, kArrowSideUp, kArrowSideDown, UI_10_FONT_ID);
  }
  overlayOnPanel_ = true;
}

void WalletViewActivity::drawFailure(const HalDisplay::RefreshMode mode) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int pageWidth = renderer.getScreenWidth();
  const int lineHeight = renderer.getLineHeight(UI_10_FONT_ID);

  LOG_ERR(kLogTag, "item %d page %d %s %u,%u failed: error %u", itemIndex_, pageIndex_, wallet::levelName(level_),
          static_cast<unsigned>(col_), static_cast<unsigned>(row_), static_cast<unsigned>(error_));

  // A bad asset must not take the screen down. The rider gets a legible reason
  // and every button still works, so BACK and CONFIRM navigate away from it.
  RenderLock lock;
  renderer.clearScreen();
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight},
                 title_[0] != '\0' ? title_ : tr(STR_WALLET), nullptr);

  int y = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing * 2;
  renderer.drawText(UI_10_FONT_ID, metrics.contentSidePadding, y, wallet::errorText(error_), true, EpdFontFamily::BOLD);
  y += lineHeight;
  // A missing file is the one failure the rider can fix, and only from the phone.
  // Saying so is what turns this from a dead end into an errand (T-2123).
  if (levelFileMissing(error_)) {
    renderer.drawText(UI_10_FONT_ID, metrics.contentSidePadding, y, tr(STR_WALLET_ASSET_MISSING_SUB), true);
  }
  y += lineHeight;

  char where[80];
  snprintf(where, sizeof(where), tr(STR_WALLET_PAGE_OF), pageIndex_ + 1,
           static_cast<int>(pageCount_ > 0 ? pageCount_ : 1));
  renderer.drawText(UI_10_FONT_ID, metrics.contentSidePadding, y, where, true);

  // The labels say what loop() will do with each key here, the same rule as the
  // strip: boxes three and four are LEFT and RIGHT, so they pan or are blank; the
  // side pair turns pages where nothing moves vertically and pans where something
  // does (review, 2026-12-01).
  const int pages = pageCount_ > 0 ? pageCount_ : 1;
  const bool panAcross = acrossLimitOfView() > 0;
  const auto labels = mappedInput.mapLabels(
      tr(STR_BACK), nextShownLevel() == wallet::Level::Fit ? tr(STR_WALLET_LEVEL_FIT) : tr(STR_WALLET_ZOOM_IN),
      panAcross ? kArrowLeft : "", panAcross ? kArrowRight : "");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4, 0, UI_10_FONT_ID, UI_10_FONT_ID);
  if (verticalAxisIdle()) {
    GUI.drawSideButtonHints(renderer, pages > 1 && pageIndex_ > 0 ? tr(STR_WALLET_PAGE_PREV) : "",
                            pages > 1 && pageIndex_ + 1 < pages ? tr(STR_WALLET_PAGE_NEXT) : "");
  } else {
    GUI.drawSideButtonHints(renderer, kArrowSideUp, kArrowSideDown, UI_10_FONT_ID);
  }
  renderer.displayBuffer(mode);
  // A full HALF frame is also the cadence that clears grey residue, which is why
  // every failure screen here is HALF and why this is the right place to forget the
  // grey frame that was on the panel.
  noteBwFrameOnPanel();
  overlayOnPanel_ = false;
  failureOnPanel_ = true;
}
