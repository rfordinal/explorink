#include "WalletActivity.h"

#include <Arduino.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>

#include <cstdio>
#include <cstring>

#include "MappedInputManager.h"
#include "SyncPairingStore.h"
#include "WalletAcceptDecide.h"
#include "WalletCodeActivity.h"
#include "WalletCryptoDevice.h"
#include "WalletPairActivity.h"
#include "WalletTitle.h"
#include "WalletViewActivity.h"
#include "activities/ActivityManager.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/ContentTap.h"

namespace {

constexpr const char* kLogTag = "WALLET";
// Title on one line, page count under it -- a document name and its length do
// not fit side by side at 480 px in gloves (RouteSelectActivity.cpp).
constexpr int kRowGap = 16;

}  // namespace

WalletActivity::WalletActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, const int openItem,
                               const int openCode)
    : Activity("Wallet", renderer, mappedInput), openItem_(openItem), openCode_(openCode) {}

void WalletActivity::reloadList() {
  if (!entries_) return;
  // A cursor on a trailing row (Receive, Pair) stays on that row when the
  // document count changes. As a plain index it would land on a document after
  // a sync, and the next Select would open it instead of the row the rider was
  // on (review, 2026-11-28).
  const int oldDocs = docCount();
  const int trailing = selected_ >= oldDocs ? selected_ - oldDocs : -1;
  loadWindow(windowStart_);
  if (trailing >= 0) selected_ = docCount() + trailing;
  if (selected_ >= rowCount()) selected_ = rowCount() - 1;
  ensureWindow();
}

void WalletActivity::loadWindow(const uint32_t first) {
  stored_ = 0;
  total_ = 0;
  error_ = wallet::Error::None;
  windowStart_ = first;
  if (!entries_) {
    error_ = wallet::Error::ManifestTooBig;
    return;
  }
  if (!wallet::Store::listItems(first, entries_.get(), kMaxItems, renderer, stored_, total_, declared_, error_)) {
    LOG_INF(kLogTag, "no list: error %u", static_cast<unsigned>(error_));
    stored_ = 0;
  }
  // A window past the end -- the wallet shrank under it after a sync -- reads
  // again from the top rather than showing no rows over a non-empty wallet.
  if (stored_ == 0 && total_ > 0 && first > 0 && error_ == wallet::Error::None) loadWindow(0);
}

const wallet::ItemEntry* WalletActivity::entryAt(const int index) const {
  if (!entries_ || index < static_cast<int>(windowStart_)) return nullptr;
  const uint32_t at = static_cast<uint32_t>(index) - windowStart_;
  return at < stored_ ? &entries_[at] : nullptr;
}

void WalletActivity::ensureWindow() {
  const int docs = docCount();
  if (docs == 0) return;
  // Every document row the panel will draw, and the selection, must be held.
  int lo = firstVisibleRow();
  int hi = lo + visibleRowCount();
  if (selected_ < lo) lo = selected_;
  if (selected_ + 1 > hi) hi = selected_ + 1;
  if (hi > docs) hi = docs;
  if (lo >= hi) return;
  if (entryAt(lo) != nullptr && entryAt(hi - 1) != nullptr) return;
  // Centre the window on the cursor, so a step in either direction has room.
  int start = selected_ - static_cast<int>(kMaxItems) / 2;
  if (start > docs - static_cast<int>(kMaxItems)) start = docs - static_cast<int>(kMaxItems);
  if (start < 0) start = 0;
  LOG_INF(kLogTag, "list window moves to row %d of %d", start, docs);
  loadWindow(static_cast<uint32_t>(start));
}

void WalletActivity::onEnter() {
  Activity::onEnter();

  entries_ = makeUniqueNoThrow<wallet::ItemEntry[]>(kMaxItems);
  if (!entries_) LOG_ERR(kLogTag, "OOM: %u item rows", static_cast<unsigned>(kMaxItems));
  loadWindow(0);
  selected_ = 0;
  {
    syncchannel::PairedPhones table;
    syncstore::loadTable(table);
    pairedPhones_ = table.count;
  }
  // The sync link. Only when the gate is really open: a wallet with no key
  // cannot seal what arrives, and the receiver would refuse it anyway.
  if (wallet::Session::instance().hasKey()) {
    link_ = makeUniqueNoThrow<WalletSyncLink>(&renderer);
    if (!link_ || !link_->start()) {
      LOG_ERR(kLogTag, "no sync link; documents cannot arrive on this visit");
      link_.reset();
    } else {
      seenCompleted_ = link_->transferStatus().completed;
      seenListRefusal_ = link_->transferStatus().listRefusalSeq;
    }
  }
  LOG_INF(kLogTag, "heap with the browse list up (%lu documents): %lu free, %lu largest block",
          static_cast<unsigned long>(total_), static_cast<unsigned long>(ESP.getFreeHeap()),
          static_cast<unsigned long>(ESP.getMaxAllocHeap()));
  // The manifest is read; now, and only now, is it known whether a
  // CMD:GOTO_WALLET index exists. Pushing a child activity from onEnter() is the
  // supported pattern -- pendingActivity is already emptied by then
  // (ActivityManager.cpp:153-159).
  if (applyGotoTarget()) return;
  // HALF on entry: the panel is carrying whatever screen came before, and a
  // differential refresh cannot clear what it never saw
  // (../../../docs/refresh-modes.md).
  renderScreen(HalDisplay::HALF_REFRESH);
}

void WalletActivity::onExit() {
  if (link_) link_->stop();
  link_.reset();
  Activity::onExit();
  entries_.reset();
  stored_ = 0;
}

void WalletActivity::loop() {
  Activity::loop();

  // The wallet key dies if the rider walks away with a wallet screen up. Touched by
  // any button, so the timeout measures idleness and not how long the screen has
  // been open (docs/wallet-crypto.md, "The key's lifetime").
  auto& session = wallet::Session::instance();
  if (mappedInput.wasAnyPressed() || mappedInput.wasAnyReleased()) {
    session.touch();
    // The same press is the accept cap's anchor: the rider is here.
    if (link_) link_->noteRiderInput(millis());
  }
  if (link_) {
    link_->service();
    const MapTransferReceiver::Status t = link_->transferStatus();
    if (t.listRefusalSeq != seenListRefusal_) {
      seenListRefusal_ = t.listRefusalSeq;
      // `missing <id>` is the phone's to heal: it resends the named files in its
      // next pass and the root after them. Saying so on the panel would flash a
      // failure over a sync that is about to succeed.
      if (std::strncmp(t.listRefusal, "missing", 7) != 0) {
        std::memcpy(listRefusal_, t.listRefusal, sizeof(listRefusal_));
        LOG_ERR(kLogTag, "the wallet list was refused: %s", listRefusal_);
        renderScreen(HalDisplay::FAST_REFRESH);
      }
    }
    if (!t.active && t.completed != seenCompleted_) {
      seenCompleted_ = t.completed;
      listRefusal_[0] = '\0';
      LOG_INF(kLogTag, "a document landed; reading the list again");
      reloadList();
      shownAccept_ = link_->acceptOpen();
      renderScreen(HalDisplay::HALF_REFRESH);
    } else if (link_->acceptOpen() != shownAccept_) {
      // The sync ended and took the accept with it. Say so on the panel: an
      // "on" row that is no longer on is the one lie this row must not tell.
      shownAccept_ = link_->acceptOpen();
      renderScreen(HalDisplay::FAST_REFRESH);
    }
  }
  if (session.expireIfIdle()) {
    onGoHome(HomeMenuItem::WALLET);
    return;
  }

  const int rows = rowCount();
  bool moved = false;
  // The selection moves on the side pair only. LEFT and RIGHT used to be a second
  // way to move it; they walk the selected document's machine-readable codes now
  // (P2, docs/wallet-viewer.md, "The code walk"). The side pair is where this
  // device puts list movement anyway.
  if (mappedInput.wasPressed(MappedInputManager::Button::Up)) {
    // Hard stops, not a wrap -- the same as every other list on this device.
    if (selected_ > 0) {
      --selected_;
      moved = true;
    }
  }
  if (mappedInput.wasPressed(MappedInputManager::Button::Down)) {
    if (selected_ + 1 < rows) {
      ++selected_;
      moved = true;
    }
  }
  if (moved) {
    ensureWindow();
    renderScreen(HalDisplay::FAST_REFRESH);
  }

  // A tap on a row is that row's Select. On the T5 S3 Pro the side boxes are the
  // only Up/Down and they are 30 px wide; the rows themselves are the target a
  // finger can hit (wallet UX review, 2026-11-30).
  int tapX = 0;
  int tapY = 0;
  if (contenttap::wasTapped(mappedInput, renderer, tapX, tapY)) {
    wallet::Session::instance().touch();  // a raw tap is not a counted press
    int lx, ly, lw, lh;
    listRect(lx, ly, lw, lh);
    const int pitch = rowPitch();
    if (pitch > 0 && tapY >= ly && tapY < ly + lh) {
      const int row = firstVisibleRow() + (tapY - ly) / pitch;
      if (row >= 0 && row < rows && row < firstVisibleRow() + visibleRowCount()) {
        // No repaint of the selection first: the screen it opens, or the toggle,
        // paints anyway, and a second refresh would be a flicker for nothing.
        selected_ = row;
        ensureWindow();
        openSelected();
        return;
      }
    }
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    openSelected();
    return;
  }
  // RIGHT opens the first code, LEFT the last -- the other way round the same
  // ring the code screen cycles. One code: either button opens it. No codes: both
  // do nothing, which is why the row says how many there are.
  if (mappedInput.wasReleased(MappedInputManager::Button::Right)) {
    openCodeStep(+1);
    return;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Left)) {
    openCodeStep(-1);
    return;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    onGoHome(HomeMenuItem::WALLET);
  }
}

void WalletActivity::toggleAccept() {
  if (!link_) {
    LOG_INF(kLogTag, "receive: no sync link on this visit");
    return;
  }
  if (link_->acceptOpen()) {
    link_->closeAccept("the rider closed it");
  } else if (!link_->openAccept()) {
    // No phone paired. The row already says so; a press does nothing more.
    return;
  }
  shownAccept_ = link_->acceptOpen();
  renderScreen(HalDisplay::FAST_REFRESH);
}

void WalletActivity::openPairing() {
  LOG_INF(kLogTag, "open pairing");
  // Pairing is its own act. A sync admitted by an accept opened before would
  // otherwise run under the pairing screen.
  if (link_) link_->closeAccept("pairing screen opened");
  shownAccept_ = false;
  startActivityForResult(std::make_unique<WalletPairActivity>(renderer, mappedInput, link_.get()),
                         [this](const ActivityResult&) {
                           syncchannel::PairedPhones table;
                           syncstore::loadTable(table);
                           pairedPhones_ = table.count;
                           renderScreen(HalDisplay::HALF_REFRESH);
                         });
}

void WalletActivity::openSelected() {
  if (pairRowSelected()) {
    openPairing();
    return;
  }
  if (receiveRowSelected()) {
    toggleAccept();
    return;
  }
  const wallet::ItemEntry* row = entryAt(selected_);
  if (row == nullptr) return;

  const int itemIndex = selected_;
  const uint16_t pageCount = row->pageCount;
  LOG_INF(kLogTag, "open item %d (%u pages)", itemIndex, static_cast<unsigned>(pageCount));
  // Pushed, not replaced: BACK out of the viewer returns to this list without
  // reading the manifest again. The result handler repaints, because this screen
  // does not override render() and the automatic post-pop update would leave the
  // document on the panel.
  // A document is being read: nothing may rewrite the list under it.
  if (link_) link_->setCovered(true);
  shownAccept_ = false;
  startActivityForResult(std::make_unique<WalletViewActivity>(renderer, mappedInput, itemIndex, row->title, pageCount),
                         [this](const ActivityResult&) {
                           if (link_) link_->setCovered(false);
                           renderScreen(HalDisplay::HALF_REFRESH);
                         });
}

void WalletActivity::openCodeStep(const int delta) {
  const wallet::ItemEntry* row = entryAt(selected_);
  if (row == nullptr) return;

  const uint16_t codes = row->codeCount;
  if (codes == 0) {
    // Nothing to open, and nothing to say: a document with no code is the normal
    // case, and spending a 1.7 s HALF refresh on a message about a button that did
    // nothing would be worse than the silence. The row already states the count.
    LOG_INF(kLogTag, "item %d has no codes", selected_);
    return;
  }
  // RIGHT steps onto the ring from before its start, LEFT steps back off its
  // beginning -- one rule, wallet::walkCodeIndex(), shared with the code screen.
  const int from = delta > 0 ? -1 : 0;
  openCodeAt(wallet::walkCodeIndex(from, delta, codes), codes);
}

bool WalletActivity::openCodeAt(const int codeIndex, const uint16_t codeCount) {
  if (codeIndex < 0 || codeIndex >= static_cast<int>(codeCount)) return false;
  const wallet::ItemEntry* row = entryAt(selected_);
  if (row == nullptr) return false;
  LOG_INF(kLogTag, "open item %d code %d of %u", selected_, codeIndex, static_cast<unsigned>(codeCount));
  if (link_) link_->setCovered(true);
  shownAccept_ = false;
  startActivityForResult(std::make_unique<WalletCodeActivity>(renderer, mappedInput, selected_, row->title, codeIndex),
                         [this](const ActivityResult&) {
                           if (link_) link_->setCovered(false);
                           renderScreen(HalDisplay::HALF_REFRESH);
                         });
  return true;
}

bool WalletActivity::applyGotoTarget() {
  const int wantItem = openItem_;
  const int wantCode = openCode_;
  // Consumed: coming back out of the viewer must land on the list, not open the
  // same document again for ever.
  openItem_ = -1;
  openCode_ = -1;
  if (wantItem < 0) return false;

  if (wantItem >= docCount()) {
    // Refused, not clamped. A host script that asks for document 9 of a two-document
    // wallet must not be handed document 0 and believe it got what it asked for.
    LOG_ERR(kLogTag, "GOTO_WALLET: no item %d (wallet has %d)", wantItem, docCount());
    snprintf(gotoError_, sizeof(gotoError_), tr(STR_WALLET_NO_ITEM), wantItem);
    return false;
  }
  selected_ = wantItem;
  ensureWindow();

  if (wantCode < 0) {
    // Document only. openSelected() paints the viewer over this screen.
    LOG_INF(kLogTag, "GOTO_WALLET: item %d", wantItem);
    openSelected();
    return true;
  }
  const wallet::ItemEntry* row = entryAt(wantItem);
  const uint16_t codes = row != nullptr ? row->codeCount : 0;
  if (!openCodeAt(wantCode, codes)) {
    LOG_ERR(kLogTag, "GOTO_WALLET: item %d has %u codes, none at %d", wantItem, static_cast<unsigned>(codes), wantCode);
    snprintf(gotoError_, sizeof(gotoError_), tr(STR_WALLET_NO_CODE), wantItem, wantCode);
    return false;
  }
  LOG_INF(kLogTag, "GOTO_WALLET: item %d code %d", wantItem, wantCode);
  return true;
}

void WalletActivity::renderScreen(const HalDisplay::RefreshMode mode) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int pageWidth = renderer.getScreenWidth();

  renderer.clearScreen();
  // No subtitle: "your papers, offline" was a tagline on a working screen.
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight}, tr(STR_WALLET), nullptr);

  const int y = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing / 2;
  char status[112];
  if (gotoError_[0] != '\0') {
    // A CMD:GOTO_WALLET index that is not in this wallet. On the panel as well as
    // in the log, because a host-driven loop verifies by screenshot.
    snprintf(status, sizeof(status), "%s", gotoError_);
  } else if (listRefusal_[0] != '\0') {
    // A sync ended with the list on the card unchanged: the new document is not
    // in it. Said here because the rider is looking at the panel, and the phone's
    // line is on a phone in a pocket (T-2124, step 5; same defect class as
    // T-2119). "Full" for the two refusals that mean this board cannot take a
    // list this size, the device's own reason for anything else.
    const bool full = std::strcmp(listRefusal_, "manifest too big") == 0 || std::strcmp(listRefusal_, "oom") == 0;
    if (full) {
      snprintf(status, sizeof(status), "%s", tr(STR_WALLET_LIST_FULL));
    } else {
      snprintf(status, sizeof(status), tr(STR_WALLET_LIST_REFUSED), listRefusal_);
    }
  } else if (error_ == wallet::Error::PanelMismatch) {
    // Name both panels. "Wrong screen" without saying which is a dead end for
    // whoever has to fix the card.
    const wallet::PanelGeometry live = wallet::livePanel(renderer);
    snprintf(status, sizeof(status), tr(STR_WALLET_PANEL_MISMATCH), declared_.name[0] != '\0' ? declared_.name : "?",
             static_cast<int>(declared_.width), static_cast<int>(declared_.height), static_cast<int>(live.width),
             static_cast<int>(live.height));
  } else if (stored_ == 0) {
    // A failed manifest must not read as an empty wallet. The rider needs to know
    // whether the documents are still on the card -- "something is wrong, here is
    // what is here" and "your documents are gone" are different messages, and only
    // one of them is true here (brief 32). Headers are cleartext, so the count
    // works with no key and no manifest.
    if (wallet::readingBackupManifest()) {
      // An empty list read off the backup used to fall into the branches below
      // and say nothing about where it came from -- the one state in which "no
      // documents" is most likely to be wrong (review, 2026-11-27).
      snprintf(status, sizeof(status), "%s", tr(STR_WALLET_OLD_LIST));
    } else if (error_ == wallet::Error::ManifestUnreadable || error_ == wallet::Error::NoManifest) {
      uint16_t onCard = 0;
      uint16_t codesOnCard = 0;
      wallet::countCardAssets(onCard, codesOnCard);
      if (onCard > 0) {
        // One short line, and that took five screenshots to accept. A second line
        // overlapped the first at every spacing tried, and once it cleared that it
        // was painted over by drawList(). Long text on this panel is not a thing
        // you write and forget: it truncates at the right edge, and neither a unit
        // test nor a host preview nor drawText's return value says so. Keep it
        // under about forty characters.
        snprintf(status, sizeof(status), tr(STR_WALLET_MANIFEST_BROKEN_FILES), wallet::errorText(error_),
                 static_cast<int>(onCard), static_cast<int>(codesOnCard));
      } else {
        snprintf(status, sizeof(status), "%s", wallet::errorText(error_));
      }
    } else {
      snprintf(status, sizeof(status), "%s", wallet::errorText(error_));
    }
  } else if (wallet::readingBackupManifest()) {
    // The card has no `manifest.enc`, only the backup -- a sync that was cut
    // between the two renames of its swap. The documents listed are real and
    // open normally, but the list is one sync old, and a rider has to be told
    // that rather than left to notice a missing document at a border
    // (WalletManifestInstall.h). It clears on the next list load after a
    // completed sync, not on the next render of this screen.
    //
    // **Below the truncation branch on purpose**: a backup list that is also
    // truncated has to say the documents were dropped, which is the more
    // urgent of the two. Since manifest v3 the list is never truncated -- the
    // screen pages through all of it (T-2124).
    snprintf(status, sizeof(status), "%s", tr(STR_WALLET_OLD_LIST));
  } else {
    // Nothing to say: the rows are the count. "1 documents" was the only thing this
    // line said on a healthy wallet, and it said it wrong.
    status[0] = '\0';
  }
  renderer.drawText(UI_10_FONT_ID, metrics.contentSidePadding, y, status, true);

  drawList();

  // LEFT/RIGHT are the code walk now, so the hints say so -- and they say WHICH
  // WAY. Two boxes both reading "Code" cost a real misdiagnosis on the panel: the
  // maintainer could not tell which was which, pressed one, landed on the last
  // code and concluded the code itself was drawn wrong. A label that forces a
  // guess is a defect (../../../docs/wallet-viewer.md, "The hints are
  // directional"). mapLabels() takes (previous, next) and swaps them itself when
  // the nav direction is swapped.
  //
  // Moving the selection is the side pair, which has no hint box on the X4 -- the
  // device-wide convention for a list, and the reason the front pair could be given
  // to codes at all.
  //
  // And only where there is a code to walk. The same four labels used to be
  // drawn on every row, so "Receive documents" and "Pair a phone" promised a
  // code walk that does nothing there -- "absurd", the maintainer's word off
  // board A (T-2120). One code: either button opens it, so one box says so and
  // the other stays empty rather than suggesting a second code.
  const char* prevLabel = "";
  const char* nextLabel = "";
  if (const wallet::ItemEntry* row = entryAt(selected_)) {
    const uint16_t codes = row->codeCount;
    if (codes >= 2) {
      prevLabel = tr(STR_WALLET_CODE_PREV);
      nextLabel = tr(STR_WALLET_CODE_NEXT);
    } else if (codes == 1) {
      nextLabel = tr(STR_WALLET_CODE_NEXT);
    }
  }
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), prevLabel, nextLabel);
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  // The side pair moves the selection, so it gets labels. On the X4 they name two
  // physical buttons nothing else on screen names. On a touch board in
  // TOUCH_BUTTONS_ONLY they are the only way to move at all: a hint box is a tap
  // target only when it carries a label (BaseTheme::sideBoxActive), and the T5 S3
  // Pro has no physical Up or Down. Without them board A's list could not reach
  // "Pair a phone" by touch -- the maintainer's report after T-2120 emptied the
  // code boxes, 2026-11-30. Disabled at the ends, the same hard stops loop() keeps.
  const int rows = rowCount();
  GUI.drawSideButtonHints(renderer, tr(STR_DIR_UP), tr(STR_DIR_DOWN), SMALL_FONT_ID, selected_ <= 0,
                          selected_ + 1 >= rows);
  renderer.displayBuffer(mode);
}

void WalletActivity::listRect(int& x, int& y, int& w, int& h) const {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int pageWidth = renderer.getScreenWidth();
  const int pageHeight = renderer.getScreenHeight();
  const int lineHeight = renderer.getLineHeight(UI_10_FONT_ID);
  const int top = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing + lineHeight;

  x = metrics.contentSidePadding;
  w = pageWidth - metrics.contentSidePadding * 2;
  y = top;
  h = pageHeight - top - metrics.buttonHintsHeight - metrics.verticalSpacing * 2;
}

int WalletActivity::visibleRowCount() const {
  int lx, ly, lw, lh;
  listRect(lx, ly, lw, lh);
  const int rowHeight = rowPitch();
  const int fits = rowHeight > 0 ? lh / rowHeight : 0;
  return fits < 1 ? 1 : fits;
}

int WalletActivity::firstVisibleRow() const {
  const int fits = visibleRowCount();
  const int rows = rowCount();
  if (rows <= fits) return 0;
  int first = selected_ - fits / 2;
  if (first < 0) first = 0;
  if (first > rows - fits) first = rows - fits;
  return first;
}

int WalletActivity::rowPitch() const {
  // The document's name in the larger face, its details under it in the small
  // one: one size for everything gave the eye nothing to land on (wallet UX
  // review, 2026-11-30).
  return renderer.getLineHeight(UI_12_FONT_ID) + renderer.getLineHeight(UI_10_FONT_ID) + kRowGap;
}

void WalletActivity::drawList() {
  int lx, ly, lw, lh;
  listRect(lx, ly, lw, lh);
  renderer.fillRect(lx, ly, lw, lh, false);

  const int rowHeight = rowPitch();
  const int first = firstVisibleRow();
  const int fits = visibleRowCount();
  const int rows = rowCount();
  for (int i = first; i < rows && i < first + fits; ++i) {
    drawRow(i, ly + (i - first) * rowHeight, rowHeight);
  }
}

void WalletActivity::drawRow(const int index, const int y, const int rowHeight) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  int lx, ly, lw, lh;
  listRect(lx, ly, lw, lh);
  const int lineHeight = renderer.getLineHeight(UI_10_FONT_ID);

  const int titleHeight = renderer.getLineHeight(UI_12_FONT_ID);
  // The phone rows are settings, not papers: a rule above the first one says so.
  // Not on the first visible row: there the gap above is the status line's.
  if (index == docCount() && docCount() > 0 && index != firstVisibleRow()) {
    renderer.drawLine(lx, y - kRowGap / 2, lx + lw - 1, y - kRowGap / 2, true);
  }
  const bool highlighted = index == selected_;
  if (highlighted) {
    // Four pixels of the gap above and below, so the rule between the papers and the
    // phone rows (at the gap's middle) never touches a highlight.
    renderer.fillRect(lx, y - 4, lw, rowHeight - kRowGap + 8, true);
  }
  const bool ink = !highlighted;

  if (index == docCount()) {
    drawReceiveRow(y, ink);
    return;
  }
  if (index == docCount() + 1) {
    char paired[48];
    snprintf(paired, sizeof(paired), tr(STR_SYNC_PAIRED_COUNT), static_cast<int>(pairedPhones_));
    renderer.drawText(UI_10_FONT_ID, lx + metrics.contentSidePadding / 2, y, tr(STR_SYNC_PAIR_ROW), ink,
                      EpdFontFamily::BOLD);
    renderer.drawText(UI_10_FONT_ID, lx + metrics.contentSidePadding / 2, y + titleHeight, paired, ink);
    return;
  }

  const wallet::ItemEntry* held = entryAt(index);
  // ensureWindow() runs before every paint, so this is only a guard: a row the
  // window does not hold is drawn blank rather than read out of bounds.
  if (held == nullptr) return;
  const wallet::ItemEntry& entry = *held;
  // Only what tells documents apart: a page count above one, and codes. "1 page"
  // under every photo was noise.
  char detail[96] = {0};
  if (entry.pageCount > 1) {
    snprintf(detail, sizeof(detail), tr(STR_WALLET_PAGES), static_cast<int>(entry.pageCount));
  }
  // A code count on the row is what makes LEFT/RIGHT discoverable: without it a
  // rider cannot tell a document with no code from a button that does nothing.
  if (entry.codeCount > 0) {
    const size_t at = std::strlen(detail);
    char codes[32];
    if (entry.codeCount == 1) {
      snprintf(codes, sizeof(codes), "%s", tr(STR_WALLET_CODE_ONE));
    } else {
      snprintf(codes, sizeof(codes), tr(STR_WALLET_CODES), static_cast<int>(entry.codeCount));
    }
    snprintf(detail + at, sizeof(detail) - at, at > 0 ? ", %s" : "%s", codes);
  }

  char title[wallet::kTitleBufBytes];
  wallet::displayTitle(entry.title[0] != '\0' ? entry.title : tr(STR_WALLET_UNTITLED), tr(STR_WALLET_PHOTO_TITLE),
                       title, sizeof(title));
  renderer.drawText(UI_12_FONT_ID, lx + metrics.contentSidePadding / 2, y, title, ink, EpdFontFamily::BOLD);
  renderer.drawText(UI_10_FONT_ID, lx + metrics.contentSidePadding / 2, y + titleHeight, detail, ink);
}

void WalletActivity::drawReceiveRow(const int y, const bool ink) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  int lx, ly, lw, lh;
  listRect(lx, ly, lw, lh);
  const int lineHeight = renderer.getLineHeight(UI_10_FONT_ID);
  // The second line says what Select will do, or why it will do nothing. Under
  // forty characters, the same limit the status line above learned the hard way.
  const char* detail;
  if (!wallet::Session::instance().hasKey()) {
    // A cleartext wallet on a board with no wrap browses with no key, and the
    // link is never started then: nothing could seal what arrives. Not a
    // Bluetooth failure, so it must not say one.
    detail = tr(STR_SYNC_RECEIVE_NO_KEY);
  } else if (!link_) {
    detail = tr(STR_SYNC_RECEIVE_NO_LINK);
  } else if (link_->acceptOpen()) {
    detail = tr(STR_SYNC_RECEIVE_ON);
  } else if (!walletaccept::canOpen(true, pairedPhones_)) {
    detail = tr(STR_SYNC_RECEIVE_PAIR_FIRST);
  } else {
    detail = tr(STR_SYNC_RECEIVE_OFF);
  }
  renderer.drawText(UI_10_FONT_ID, lx + metrics.contentSidePadding / 2, y, tr(STR_SYNC_RECEIVE_ROW), ink,
                    EpdFontFamily::BOLD);
  renderer.drawText(UI_10_FONT_ID, lx + metrics.contentSidePadding / 2, y + renderer.getLineHeight(UI_12_FONT_ID),
                    detail, ink);
  (void)lineHeight;
}
