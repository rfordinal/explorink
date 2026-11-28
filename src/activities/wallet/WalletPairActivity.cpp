#include "WalletPairActivity.h"

#include <Arduino.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>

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
  // is one attempt, short-lived").
  if (link_ != nullptr) link_->killCode();
  Activity::onExit();
}

void WalletPairActivity::issue() {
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

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    finish();
    return;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    forgetArmed_ = false;
    issue();
    renderScreen(HalDisplay::HALF_REFRESH);
    return;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Left) && link_ != nullptr && link_->pairedCount() > 0) {
    if (!forgetArmed_) {
      forgetArmed_ = true;
      renderScreen(HalDisplay::FAST_REFRESH);
      return;
    }
    forgetArmed_ = false;
    if (!link_->forgetAllPhones()) LOG_ERR(kLogTag, "forget not stored");
    issue();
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
  if (link_ != nullptr && link_->pairedCount() != shownPaired_) renderScreen(HalDisplay::HALF_REFRESH);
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

  char qr[syncchannel::kQrTextLen + 1];
  if (link_ == nullptr) {
    renderer.drawCenteredText(UI_10_FONT_ID, y, tr(STR_SYNC_PAIR_FAILED), true, EpdFontFamily::BOLD);
  } else if (showingCode_ && link_->qrText(millis(), qr, sizeof(qr))) {
    renderer.drawCenteredText(UI_10_FONT_ID, y, tr(STR_SYNC_PAIR_SCAN), true, EpdFontFamily::BOLD);
    y += lineHeight + metrics.verticalSpacing;
    // As large as the width allows and no larger than the space above the
    // hints: a phone camera at arm's length reads a big code first time, and
    // e-ink glare costs contrast that module size buys back.
    const int bottom = pageHeight - metrics.buttonHintsHeight - metrics.verticalSpacing * 2 - lineHeight * 2;
    int side = pageWidth - metrics.contentSidePadding * 2;
    if (side > bottom - y) side = bottom - y;
    // QrUtils takes a std::string, so the secret makes one heap copy that is
    // freed unwiped. Accepted: the same secret sits in the framebuffer for the
    // code's whole life anyway, and the framebuffer is what CMD:SCREENSHOT
    // reads. Wiping the stack copy is still free.
    QrUtils::drawQrCode(renderer, Rect((pageWidth - side) / 2, y, side, side), std::string(qr));
    syncnoise::wipe(qr, sizeof(qr));
    y += side + metrics.verticalSpacing;
    snprintf(line, sizeof(line), tr(STR_SYNC_PAIR_ONCE), static_cast<int>(syncchannel::kCodeLifetimeMs / 1000));
    renderer.drawCenteredText(UI_10_FONT_ID, y, line, true);
  } else if (paired >= syncchannel::kMaxPhones) {
    renderer.drawCenteredText(UI_10_FONT_ID, y, tr(STR_SYNC_PAIR_FULL), true, EpdFontFamily::BOLD);
  } else {
    renderer.drawCenteredText(UI_10_FONT_ID, y, tr(STR_SYNC_PAIR_EXPIRED), true, EpdFontFamily::BOLD);
  }

  if (forgetArmed_) {
    snprintf(line, sizeof(line), tr(STR_SYNC_FORGET_CONFIRM), static_cast<int>(paired));
    renderer.drawCenteredText(UI_10_FONT_ID, pageHeight - metrics.buttonHintsHeight - lineHeight * 2, line, true,
                              EpdFontFamily::BOLD);
  }

  const auto labels =
      mappedInput.mapLabels(tr(STR_BACK), tr(STR_SYNC_NEW_CODE), paired > 0 ? tr(STR_SYNC_FORGET) : "", "");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  renderer.displayBuffer(mode);
}
