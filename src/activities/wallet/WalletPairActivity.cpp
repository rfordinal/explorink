#include "WalletPairActivity.h"

#include <Arduino.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>
#include <qrcode.h>  // ECC_MEDIUM

#include <cstdio>
#include <string>

#include "MappedInputManager.h"
#include "WalletCryptoDevice.h"
#include "WalletSyncLink.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/QrUtils.h"

namespace {

constexpr const char* kLogTag = "WALLETPAIR";

}  // namespace

WalletPairActivity::WalletPairActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, WalletSyncLink* link)
    : Activity("WalletPair", renderer, mappedInput), link_(link) {}

void WalletPairActivity::onEnter() {
  Activity::onEnter();
  if (link_ == nullptr || !link_->running()) link_ = nullptr;
  issue();
  renderScreen(HalDisplay::HALF_REFRESH);
}

void WalletPairActivity::onExit() {
  // The code dies with this screen, not at the link's leisure: a code that
  // outlives its screen is a code nobody is watching (SyncChannel.h, "The code
  // is one attempt, short-lived"). A pairing whose handshake finished but
  // whose PAIRED has not arrived ends here too: pairing is this screen's act,
  // and must not complete from the list (review, 2026-11-28).
  if (link_ != nullptr) link_->endPairing();
  Activity::onExit();
}

void WalletPairActivity::issue() {
  landedAtIssue_ = link_ != nullptr ? link_->pairingsLanded() : 0;
  showingCode_ = link_ != nullptr && link_->issueCode(millis());
  if (link_ != nullptr && !showingCode_) LOG_INF(kLogTag, "no code: %u phones paired", link_->pairedCount());
}

void WalletPairActivity::loop() {
  Activity::loop();

  auto& session = wallet::Session::instance();
  if (mappedInput.wasAnyPressed() || mappedInput.wasAnyReleased()) session.touch();
  // Before the idle check: service() touches the session while a transfer runs.
  if (link_ != nullptr) link_->service();
  if (session.expireIfIdle()) {
    onGoHome(HomeMenuItem::WALLET);
    return;
  }

  if (forgetArmed_) {
    // Its own question, with its own two answers: OK forgets, BACK keeps. It used
    // to be a second press of a box that sat next to "New code", armed until
    // something else happened (wallet UX review, 2026-11-30).
    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
      forgetArmed_ = false;
      if (!link_->forgetAllPhones()) LOG_ERR(kLogTag, "forget not stored");
      issue();
      renderScreen(HalDisplay::HALF_REFRESH);
      return;
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
      forgetArmed_ = false;
      // Back to what was there: a fresh code only if a code was showing. A
      // "Phone paired" or "Code expired" screen must not turn into a new live
      // secret nobody asked for (review, 2026-12-01).
      if (codeBeforeForget_) issue();
      renderScreen(HalDisplay::HALF_REFRESH);
    }
    return;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    finish();
    return;
  }
  // No link, no code: the box is blank, so the key does nothing rather than flash.
  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm) && link_ != nullptr) {
    issue();
    renderScreen(HalDisplay::HALF_REFRESH);
    return;
  }
  // RIGHT, the box furthest from "New code": forgetting every phone is the one
  // destructive act here and it does not sit beside the routine one.
  if (mappedInput.wasReleased(MappedInputManager::Button::Right) && link_ != nullptr && link_->pairedCount() > 0) {
    forgetArmed_ = true;
    codeBeforeForget_ = showingCode_;
    // The live code comes off the panel with the question, and any pairing still
    // waiting for its proof ends with it: a secret nobody is using must not stay
    // readable, and a phone must not land on the table while the question about
    // forgetting the table is up (review, 2026-12-01).
    link_->endPairing();
    showingCode_ = false;
    renderScreen(HalDisplay::HALF_REFRESH);
    return;
  }

  // The code died on the clock (or was spent by a pairing attempt): take it off
  // the panel. CMD:SCREENSHOT is ungated (T-2081), so a dead code left on the
  // glass is harmless but a live one is readable by any cable -- the reason the
  // lifetime is short at all.
  if (showingCode_ && !link_->codeAlive(millis())) {
    showingCode_ = false;
    renderScreen(HalDisplay::HALF_REFRESH);
    return;
  }
  // A phone paired while the screen was up (the code is spent by then, so the
  // branch above has usually already repainted; this catches the count).
  if (link_ != nullptr && (link_->pairedCount() != shownPaired_ || link_->pairingsLanded() != shownLanded_ ||
                           link_->pairingInProgress() != shownInProgress_)) {
    renderScreen(HalDisplay::HALF_REFRESH);
  }
}

void WalletPairActivity::renderScreen(const HalDisplay::RefreshMode mode) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int pageWidth = renderer.getScreenWidth();
  const int pageHeight = renderer.getScreenHeight();
  const int lineHeight = renderer.getLineHeight(UI_10_FONT_ID);

  renderer.clearScreen();
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight}, tr(STR_SYNC_PAIR_TITLE),
                 nullptr);
  int y = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing;

  const uint8_t paired = link_ != nullptr ? link_->pairedCount() : 0;
  shownPaired_ = paired;
  char line[96];
  snprintf(line, sizeof(line), tr(STR_SYNC_PAIRED_COUNT), static_cast<int>(paired));
  renderer.drawCenteredText(UI_10_FONT_ID, y, line, true);
  y += lineHeight + metrics.verticalSpacing;

  const bool justPaired = link_ != nullptr && link_->pairingsLanded() != landedAtIssue_;
  shownLanded_ = link_ != nullptr ? link_->pairingsLanded() : 0;
  shownInProgress_ = link_ != nullptr && link_->pairingInProgress();
  char qr[syncchannel::kQrTextLen + 1];
  if (forgetArmed_) {
    snprintf(line, sizeof(line), tr(STR_SYNC_FORGET_CONFIRM), static_cast<int>(paired));
    renderer.drawCenteredText(UI_12_FONT_ID, y, line, true, EpdFontFamily::BOLD);
    y += renderer.getLineHeight(UI_12_FONT_ID) + metrics.verticalSpacing;
    renderer.drawCenteredText(UI_10_FONT_ID, y, tr(STR_SYNC_FORGET_SUB), true);
    GUI.forgetHintTargets();  // no side pair here; the list's Up/Down must not stay live
    const auto confirm = mappedInput.mapLabels(tr(STR_SYNC_KEEP), tr(STR_SYNC_FORGET), "", "");
    GUI.drawButtonHints(renderer, confirm.btn1, confirm.btn2, confirm.btn3, confirm.btn4);
    renderer.displayBuffer(mode);
    return;
  }
  if (link_ == nullptr) {
    renderer.drawCenteredText(UI_10_FONT_ID, y, tr(STR_SYNC_PAIR_FAILED), true, EpdFontFamily::BOLD);
  } else if (showingCode_ && link_->qrText(millis(), qr, sizeof(qr))) {
    // Where to go on the phone, in the app's own words ("Send to device", "Pair:
    // scan code", app strings.xml). The screen used to say "Scan with the
    // ExplorInk app" and leave the finding to the rider.
    renderer.drawCenteredText(UI_10_FONT_ID, y, tr(STR_SYNC_PAIR_STEP1), true, EpdFontFamily::BOLD);
    y += lineHeight;
    renderer.drawCenteredText(UI_10_FONT_ID, y, tr(STR_SYNC_PAIR_STEP2), true, EpdFontFamily::BOLD);
    y += lineHeight + metrics.verticalSpacing;
    // Version and level from the payload's real size (SyncChannel.h,
    // qrVersionForAlphanumericM): 107 characters is version 5 at level M, 37x37
    // modules. Modules capped at kModulePx so the code reads as a small, plain
    // square rather than filling the panel -- the first version drew 57x57
    // modules edge to edge and looked too dense to the maintainer (2026-11-28).
    // A 4-module quiet zone of white comes from the margin around it.
    constexpr int kModulePx = 8;
    const uint8_t version = syncchannel::qrVersionForAlphanumericM(syncchannel::kQrTextLen);
    const int modules = 4 * version + 17;
    const int bottom = pageHeight - metrics.buttonHintsHeight - metrics.verticalSpacing * 2 - lineHeight * 2;
    int side = modules * kModulePx;
    if (side > pageWidth - metrics.contentSidePadding * 2) side = pageWidth - metrics.contentSidePadding * 2;
    if (side > bottom - y) side = bottom - y;
    if (version == 0 || !QrUtils::drawQrCodeAt(renderer, Rect((pageWidth - side) / 2, y, side, side), qr, version,
                                               ECC_MEDIUM, kModulePx)) {
      LOG_ERR(kLogTag, "pairing code did not draw (version %u)", static_cast<unsigned>(version));
    }
    syncnoise::wipe(qr, sizeof(qr));
    y += side + metrics.verticalSpacing;
    snprintf(line, sizeof(line), tr(STR_SYNC_PAIR_ONCE), static_cast<int>(syncchannel::kCodeLifetimeMs / 1000));
    renderer.drawCenteredText(UI_10_FONT_ID, y, line, true);
  } else if (justPaired) {
    // Checked before "full": the pairing that filled the fourth slot is still a
    // success first, and the rider needs to hear that before the limit. The
    // count goes in the same sentence, so the line under the header and this one
    // cannot be read as two different stories (T-2119).
    renderer.drawCenteredText(UI_12_FONT_ID, y, tr(STR_SYNC_PAIR_DONE), true, EpdFontFamily::BOLD);
    y += renderer.getLineHeight(UI_12_FONT_ID) + metrics.verticalSpacing;
    renderer.drawCenteredText(UI_10_FONT_ID, y, tr(STR_SYNC_PAIR_DONE_SUB), true);
  } else if (link_->pairingInProgress()) {
    renderer.drawCenteredText(UI_10_FONT_ID, y, tr(STR_SYNC_PAIR_CHECKING), true, EpdFontFamily::BOLD);
  } else if (paired >= syncchannel::kMaxPhones) {
    renderer.drawCenteredText(UI_10_FONT_ID, y, tr(STR_SYNC_PAIR_FULL), true, EpdFontFamily::BOLD);
  } else {
    renderer.drawCenteredText(UI_10_FONT_ID, y, tr(STR_SYNC_PAIR_EXPIRED), true, EpdFontFamily::BOLD);
  }

  GUI.forgetHintTargets();  // no side pair here; the list's Up/Down must not stay live
  const auto labels = mappedInput.mapLabels(
      tr(STR_BACK), link_ == nullptr ? "" : (justPaired ? tr(STR_SYNC_PAIR_ANOTHER) : tr(STR_SYNC_NEW_CODE)), "",
      paired > 0 ? tr(STR_SYNC_FORGET) : "");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  renderer.displayBuffer(mode);
}
