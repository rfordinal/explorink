#include "LyraTheme.h"

#include <GfxRenderer.h>
#include <HalGPIO.h>
#include <HalPowerManager.h>
#include <HalStorage.h>
#include <I18n.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "RecentBooksStore.h"
#include "TouchPolicy.h"
#include "components/UITheme.h"
#include "components/icons/bluetooth.h"
#include "components/icons/book.h"
#include "components/icons/book24.h"
#include "components/icons/bookmark.h"
#include "components/icons/cover.h"
#include "components/icons/file24.h"
#include "components/icons/folder.h"
#include "components/icons/folder24.h"
#include "components/icons/hotspot.h"
#include "components/icons/image24.h"
#include "components/icons/library.h"
#include "components/icons/recent.h"
#include "components/icons/settings2.h"
#include "components/icons/text24.h"
#include "components/icons/transfer.h"
#include "components/icons/wallet.h"
#include "components/icons/wifi.h"
#include "components/themes/HintGeometry.h"
#include "fontIds.h"

// Internal constants
namespace {
constexpr int hPaddingInSelection = 8;
constexpr int cornerRadius = 6;
constexpr int topHintButtonY = 345;
// Front hint boxes in X4 portrait pixels; a panel with no keys under the glass
// gets them scaled (HintGeometry). Shared by the drawing and by frontHintBox().
constexpr int kFrontBoxWidth = 80;
constexpr int kX4FrontPositions[4] = {58, 146, 254, 342};
// X3 has wider screen in portrait (528 vs 480), use more spacing
constexpr int kX3FrontPositions[4] = {65, 157, 291, 383};
constexpr int kSideBoxHeight = 78;
constexpr int kSideBoxGap = 5;
constexpr int kSideBoxX3Y = 155;  // X3: one box per side, higher up
// A disabled side box shrinks toward the edge it's anchored to, same "sink
// into the edge" look drawButtonHints()'s SMALL-sized button already gives a
// front box with no label (LyraTheme.cpp, smallButtonHeight vs buttonHeight
// below) -- 15/40 of that box's edge-touching dimension, applied here to
// sideButtonHintsWidth (30) instead of buttonHintsHeight (40).
constexpr int kSideBoxSmallWidth = 11;
constexpr int maxListValueWidth = 200;
constexpr int mainMenuIconSize = 32;
constexpr int listIconSize = 24;
constexpr int mainMenuColumns = 2;
int coverWidth = 0;

const uint8_t* iconForName(UIIcon icon, int size) {
  if (size == 24) {
    switch (icon) {
      case UIIcon::Folder:
        return Folder24Icon;
      case UIIcon::Text:
        return Text24Icon;
      case UIIcon::Image:
        return Image24Icon;
      case UIIcon::Book:
        return Book24Icon;
      case UIIcon::File:
        return File24Icon;
      default:
        return nullptr;
    }
  } else if (size == 32) {
    switch (icon) {
      case UIIcon::Folder:
        return FolderIcon;
      case UIIcon::Book:
        return BookIcon;
      case UIIcon::Recent:
        return RecentIcon;
      case UIIcon::Settings:
        return Settings2Icon;
      case UIIcon::Transfer:
        return TransferIcon;
      case UIIcon::Library:
        return LibraryIcon;
      case UIIcon::Wifi:
        return WifiIcon;
      case UIIcon::Bluetooth:
        return BluetoothIcon;
      case UIIcon::Hotspot:
        return HotspotIcon;
      case UIIcon::Bookmark:
        return BookmarkIcon;
      case UIIcon::Wallet:
        return WalletIcon;
      default:
        return nullptr;
    }
  }
  return nullptr;
}
}  // namespace

void LyraTheme::fillBatteryIcon(const GfxRenderer& renderer, Rect rect, uint16_t percentage, bool charging) const {
  if (charging) {
    // Solid fill when charging so lightning bolt is visible
    renderer.fillRect(rect.x + 2, rect.y + 2, rect.width - 5, rect.height - 4);
    drawBatteryLightningBolt(renderer, rect.x + 4, rect.y + 2);
  } else {
    if (percentage > 10) {
      renderer.fillRect(rect.x + 2, rect.y + 2, 3, rect.height - 4);
    }
    if (percentage > 40) {
      renderer.fillRect(rect.x + 6, rect.y + 2, 3, rect.height - 4);
    }
    if (percentage > 70) {
      renderer.fillRect(rect.x + 10, rect.y + 2, 3, rect.height - 4);
    }
  }
}

int LyraTheme::batteryIconStep(uint16_t percentage, int /*iconWidth*/, bool charging) const {
  // Three bars at fixed offsets, so the glyph has four states and the width it
  // is drawn into does not enter into it -- the thresholds in fillBatteryIcon()
  // above are the whole story.
  //
  // Except while charging, where fillBatteryIcon() paints one solid bar and
  // ignores the percentage entirely. One state, so one step, and a charge from
  // empty to full moves the glyph exactly once: when the bolt appears.
  if (charging) return 4;
  if (percentage > 70) return 3;
  if (percentage > 40) return 2;
  if (percentage > 10) return 1;
  return 0;
}

void LyraTheme::drawHeader(const GfxRenderer& renderer, Rect rect, const char* title, const char* subtitle) const {
  renderer.fillRect(rect.x, rect.y, rect.width, rect.height, false);

  const bool showBatteryPercentage =
      SETTINGS.hideBatteryPercentage != CrossPointSettings::HIDE_BATTERY_PERCENTAGE::HIDE_ALWAYS;
  // Position icon at right edge, drawBatteryRight will place text to the left
  const int batteryX = rect.x + rect.width - 12 - LyraMetrics::values.batteryWidth;
  drawBatteryRight(renderer,
                   Rect{batteryX, rect.y + 5, LyraMetrics::values.batteryWidth, LyraMetrics::values.batteryHeight},
                   showBatteryPercentage);

  int maxTitleWidth = title != nullptr ? renderer.getTextWidth(UI_12_FONT_ID, title, EpdFontFamily::BOLD) : 0;
  int maxSubtitleWidth =
      subtitle != nullptr ? renderer.getTextWidth(SMALL_FONT_ID, subtitle, EpdFontFamily::REGULAR) : 0;

  // Available space is the distance between the side paddings, and a with side padding between title and subtitle.
  const int availableSpace = rect.width - LyraMetrics::values.contentSidePadding * 3;

  if (maxTitleWidth + maxSubtitleWidth > availableSpace) {
    if ((maxTitleWidth > availableSpace / 2) && (maxSubtitleWidth > availableSpace / 2)) {
      // Both are wider then half the space, truncate both.
      maxTitleWidth = availableSpace / 2;
      maxSubtitleWidth = availableSpace / 2;
    } else {
      // Truncate the the longest one
      if (maxTitleWidth > maxSubtitleWidth) {
        maxTitleWidth = availableSpace - maxSubtitleWidth;
      } else {
        maxSubtitleWidth = availableSpace - maxTitleWidth;
      }
    }
  }

  if (title) {
    auto truncatedTitle = renderer.truncatedText(UI_12_FONT_ID, title, maxTitleWidth, EpdFontFamily::BOLD);
    renderer.drawText(UI_12_FONT_ID, rect.x + LyraMetrics::values.contentSidePadding,
                      rect.y + LyraMetrics::values.batteryBarHeight + 3, truncatedTitle.c_str(), true,
                      EpdFontFamily::BOLD);
    renderer.drawLine(rect.x, rect.y + rect.height - 3, rect.x + rect.width - 1, rect.y + rect.height - 3, 3, true);
  }

  if (subtitle) {
    auto truncatedSubtitle = renderer.truncatedText(SMALL_FONT_ID, subtitle, maxSubtitleWidth, EpdFontFamily::REGULAR);
    int truncatedSubtitleWidth = renderer.getTextWidth(SMALL_FONT_ID, truncatedSubtitle.c_str());
    renderer.drawText(SMALL_FONT_ID,
                      rect.x + rect.width - LyraMetrics::values.contentSidePadding - truncatedSubtitleWidth,
                      rect.y + 50, truncatedSubtitle.c_str(), true);
  }
}

void LyraTheme::drawSubHeader(const GfxRenderer& renderer, Rect rect, const char* label, const char* rightLabel) const {
  int currentX = rect.x + LyraMetrics::values.contentSidePadding;
  int rightSpace = LyraMetrics::values.contentSidePadding;
  if (rightLabel) {
    auto truncatedRightLabel =
        renderer.truncatedText(SMALL_FONT_ID, rightLabel, maxListValueWidth, EpdFontFamily::REGULAR);
    int rightLabelWidth = renderer.getTextWidth(SMALL_FONT_ID, truncatedRightLabel.c_str());
    renderer.drawText(SMALL_FONT_ID, rect.x + rect.width - LyraMetrics::values.contentSidePadding - rightLabelWidth,
                      rect.y + 7, truncatedRightLabel.c_str());
    rightSpace += rightLabelWidth + hPaddingInSelection;
  }

  auto truncatedLabel = renderer.truncatedText(
      UI_10_FONT_ID, label, rect.width - LyraMetrics::values.contentSidePadding - rightSpace, EpdFontFamily::REGULAR);
  renderer.drawText(UI_10_FONT_ID, currentX, rect.y + 6, truncatedLabel.c_str(), true, EpdFontFamily::REGULAR);

  renderer.drawLine(rect.x, rect.y + rect.height - 1, rect.x + rect.width - 1, rect.y + rect.height - 1, true);
}

void LyraTheme::drawTabBar(const GfxRenderer& renderer, Rect rect, const std::vector<TabInfo>& tabs,
                           bool selected) const {
  int currentX = rect.x + LyraMetrics::values.contentSidePadding;

  if (selected) {
    renderer.fillRectDither(rect.x, rect.y, rect.width, rect.height, Color::LightGray);
  }

  for (const auto& tab : tabs) {
    const int textWidth = renderer.getTextWidth(UI_10_FONT_ID, tab.label, EpdFontFamily::REGULAR);

    if (tab.selected) {
      if (selected) {
        renderer.fillRoundedRect(currentX, rect.y + 1, textWidth + 2 * hPaddingInSelection, rect.height - 4,
                                 cornerRadius, Color::Black);
      } else {
        renderer.fillRectDither(currentX, rect.y, textWidth + 2 * hPaddingInSelection, rect.height - 3,
                                Color::LightGray);
        renderer.drawLine(currentX, rect.y + rect.height - 3, currentX + textWidth + 2 * hPaddingInSelection,
                          rect.y + rect.height - 3, 2, true);
      }
    }

    renderer.drawText(UI_10_FONT_ID, currentX + hPaddingInSelection, rect.y + 6, tab.label, !(tab.selected && selected),
                      EpdFontFamily::REGULAR);

    currentX += textWidth + LyraMetrics::values.tabSpacing + 2 * hPaddingInSelection;
  }

  renderer.drawLine(rect.x, rect.y + rect.height - 1, rect.x + rect.width - 1, rect.y + rect.height - 1, true);
}

bool LyraTheme::tabIndexFromPoint(const GfxRenderer& renderer, const Rect rect, const std::vector<TabInfo>& tabs,
                                  const int x, const int y, int& index) const {
  if (tabs.empty() || y < rect.y || y >= rect.y + rect.height) {
    return false;
  }

  int currentX = rect.x + LyraMetrics::values.contentSidePadding;
  for (size_t i = 0; i < tabs.size(); i++) {
    const int textWidth = renderer.getTextWidth(UI_10_FONT_ID, tabs[i].label, EpdFontFamily::REGULAR);
    const int tabWidth = textWidth + 2 * hPaddingInSelection;
    const int left = (i == 0) ? rect.x : currentX - LyraMetrics::values.tabSpacing / 2;
    const int right = currentX + tabWidth + LyraMetrics::values.tabSpacing / 2;
    if (x >= left && x < right) {
      index = static_cast<int>(i);
      return true;
    }
    currentX += tabWidth + LyraMetrics::values.tabSpacing;
  }

  return false;
}

int LyraTheme::getListRowStep(bool hasSubtitle) const {
  int rowHeight = (hasSubtitle) ? LyraMetrics::values.listWithSubtitleRowHeight : LyraMetrics::values.listRowHeight;
  return rowHeight;
}

int LyraTheme::getListPageItems(int contentHeight, bool hasSubtitle) const {
  const int rowStep = getListRowStep(hasSubtitle);
  if (rowStep <= 0) return 1;
  return std::max(1, contentHeight / rowStep);
}

void LyraTheme::drawList(const GfxRenderer& renderer, Rect rect, int itemCount, int selectedIndex,
                         const std::function<std::string(int index)>& rowTitle,
                         const std::function<std::string(int index)>& rowSubtitle,
                         const std::function<UIIcon(int index)>& rowIcon,
                         const std::function<std::string(int index)>& rowValue, bool highlightValue,
                         const std::function<bool(int index)>& rowDimmed) const {
  int rowHeight =
      (rowSubtitle != nullptr) ? LyraMetrics::values.listWithSubtitleRowHeight : LyraMetrics::values.listRowHeight;
  int pageItems = rowHeight > 0 ? std::max(1, rect.height / rowHeight) : 1;

  const int totalPages = (itemCount + pageItems - 1) / pageItems;
  if (totalPages > 1) {
    const int scrollAreaHeight = rect.height;

    // Draw scroll bar
    const int scrollBarHeight = (scrollAreaHeight * pageItems) / itemCount;
    const int currentPage = selectedIndex / pageItems;
    const int scrollBarY = rect.y + ((scrollAreaHeight - scrollBarHeight) * currentPage) / (totalPages - 1);
    const int scrollBarX = rect.x + rect.width - LyraMetrics::values.scrollBarRightOffset;
    renderer.drawLine(scrollBarX, rect.y, scrollBarX, rect.y + scrollAreaHeight, true);
    renderer.fillRect(scrollBarX - LyraMetrics::values.scrollBarWidth, scrollBarY, LyraMetrics::values.scrollBarWidth,
                      scrollBarHeight, true);
  }

  // Draw selection
  int contentWidth =
      rect.width -
      (totalPages > 1 ? (LyraMetrics::values.scrollBarWidth + LyraMetrics::values.scrollBarRightOffset) : 1);
  if (selectedIndex >= 0) {
    renderer.fillRoundedRect(
        rect.x + LyraMetrics::values.contentSidePadding, rect.y + selectedIndex % pageItems * rowHeight,
        contentWidth - LyraMetrics::values.contentSidePadding * 2, rowHeight, cornerRadius, Color::LightGray);
  }

  int textX = rect.x + LyraMetrics::values.contentSidePadding + hPaddingInSelection;
  int textWidth = contentWidth - LyraMetrics::values.contentSidePadding * 2 - hPaddingInSelection * 2;
  int iconSize;
  if (rowIcon != nullptr) {
    iconSize = (rowSubtitle != nullptr) ? mainMenuIconSize : listIconSize;
    textX += iconSize + hPaddingInSelection;
    textWidth -= iconSize + hPaddingInSelection;
  }

  // Draw all items
  const auto pageStartIndex = selectedIndex / pageItems * pageItems;
  int iconY = (rowSubtitle != nullptr) ? 16 : 10;
  for (int i = pageStartIndex; i < itemCount && i < pageStartIndex + pageItems; i++) {
    const int itemY = rect.y + (i % pageItems) * rowHeight;
    int rowTextWidth = textWidth;

    // Draw name
    int valueWidth = 0;
    std::string valueText = "";
    if (rowValue != nullptr) {
      valueText = rowValue(i);
      valueText = renderer.truncatedText(UI_10_FONT_ID, valueText.c_str(), maxListValueWidth);
      valueWidth = renderer.getTextWidth(UI_10_FONT_ID, valueText.c_str()) + hPaddingInSelection;
      rowTextWidth -= valueWidth;
    }

    auto itemName = rowTitle(i);
    auto item = renderer.truncatedText(UI_10_FONT_ID, itemName.c_str(), rowTextWidth);
    renderer.drawText(UI_10_FONT_ID, textX, itemY + 7, item.c_str(), true);

    // Apply checkerboard dither to create gray text effect for dimmed items
    if (rowDimmed && rowDimmed(i) && i != selectedIndex) {
      const int titleWidth = renderer.getTextWidth(UI_10_FONT_ID, item.c_str());
      const int lineH = renderer.getLineHeight(UI_10_FONT_ID);
      for (int py = itemY + 7; py < itemY + 7 + lineH; py++)
        for (int px = textX; px < textX + titleWidth; px++)
          if ((px + py) % 2 == 0) renderer.drawPixel(px, py, false);
    }

    if (rowIcon != nullptr) {
      UIIcon icon = rowIcon(i);
      const uint8_t* iconBitmap = iconForName(icon, iconSize);
      if (iconBitmap != nullptr) {
        renderer.drawIcon(iconBitmap, rect.x + LyraMetrics::values.contentSidePadding + hPaddingInSelection,
                          itemY + iconY, iconSize);
      }
    }

    if (rowSubtitle != nullptr) {
      // Draw subtitle
      std::string subtitleText = rowSubtitle(i);
      auto subtitle = renderer.truncatedText(SMALL_FONT_ID, subtitleText.c_str(), rowTextWidth);
      renderer.drawText(SMALL_FONT_ID, textX, itemY + 30, subtitle.c_str(), true);
    }

    // Draw value
    if (!valueText.empty()) {
      if (i == selectedIndex && highlightValue) {
        renderer.fillRoundedRect(
            rect.x + contentWidth - LyraMetrics::values.contentSidePadding - hPaddingInSelection - valueWidth, itemY,
            valueWidth + hPaddingInSelection, rowHeight, cornerRadius, Color::Black);
      }

      int valueY = itemY + 6;
      if (rowSubtitle != nullptr) {
        valueY = itemY + 16;
      }
      renderer.drawText(UI_10_FONT_ID, rect.x + contentWidth - LyraMetrics::values.contentSidePadding - valueWidth,
                        valueY, valueText.c_str(), !(i == selectedIndex && highlightValue));
    }
  }
}

void LyraTheme::drawButtonHints(GfxRenderer& renderer, const char* btn1, const char* btn2, const char* btn3,
                                const char* btn4, int fontId, int btn3FontId, int btn4FontId) const {
  if (fontId == 0) fontId = SMALL_FONT_ID;
  if (btn3FontId == 0) btn3FontId = fontId;
  if (btn4FontId == 0) btn4FontId = fontId;
  if (!TouchPolicy::hintsVisible()) {
    drawTouchLockIndicator(renderer);
    return;
  }
  rememberFrontLabels(btn1, btn2, btn3, btn4);

  const GfxRenderer::Orientation orig_orientation = renderer.getOrientation();
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);

  const int pageHeight = renderer.getScreenHeight();
  const int smallButtonHeight = HintGeometry::scaleMetricY(15);
  const int buttonHeight = UITheme::getInstance().getMetrics().buttonHintsHeight;
  const int buttonY = buttonHeight;                      // Distance from bottom
  const int textYOffset = HintGeometry::scaleMetric(7);  // Distance from top of button to text baseline
  int buttonPositions[4] = {0, 0, 0, 0};
  const int buttonWidth = HintGeometry::frontRow(renderer.getScreenWidth(), kX4FrontPositions, kX3FrontPositions,
                                                 kFrontBoxWidth, buttonPositions);
  const char* labels[] = {btn1, btn2, btn3, btn4};
  const int fontIds[] = {fontId, fontId, btn3FontId, btn4FontId};

  for (int i = 0; i < 4; i++) {
    const int x = buttonPositions[i];
    if (labels[i] != nullptr && labels[i][0] != '\0') {
      // Draw the filled background and border for a FULL-sized button
      renderer.fillRoundedRect(x, pageHeight - buttonY, buttonWidth, buttonHeight, cornerRadius, Color::White);
      renderer.drawRoundedRect(x, pageHeight - buttonY, buttonWidth, buttonHeight, 1, cornerRadius, true, true, false,
                               false, true);
      const int textWidth = renderer.getTextWidth(fontIds[i], labels[i]);
      const int textX = x + (buttonWidth - 1 - textWidth) / 2;
      renderer.drawText(fontIds[i], textX, pageHeight - buttonY + textYOffset, labels[i]);
    } else {
      // Draw the filled background and border for a SMALL-sized button
      renderer.fillRoundedRect(x, pageHeight - smallButtonHeight, buttonWidth, smallButtonHeight, cornerRadius,
                               Color::White);
      renderer.drawRoundedRect(x, pageHeight - smallButtonHeight, buttonWidth, smallButtonHeight, 1, cornerRadius, true,
                               true, false, false, true);
    }
  }

  renderer.setOrientation(orig_orientation);
}

void LyraTheme::drawTouchLockBox(GfxRenderer& renderer, const Rect box) const {
  // The same pairing and the same corner flags this theme's own hint boxes use
  // (drawButtonHints above): rounded at the top, square where they meet the
  // bottom edge. A square box here read as a different kind of thing next to
  // them, which is what the padlock must NOT be -- it stands in their place.
  renderer.fillRoundedRect(box.x, box.y, box.width, box.height, cornerRadius, Color::White);
  renderer.drawRoundedRect(box.x, box.y, box.width, box.height, 1, cornerRadius, true, true, false, false, true);
}

bool LyraTheme::frontHintBox(const int index, const int portraitWidth, const int portraitHeight, Rect& out) const {
  if (!TouchPolicy::hintsVisible() || !frontBoxActive(index)) return false;
  int positions[4] = {0, 0, 0, 0};
  const int width =
      HintGeometry::frontRow(portraitWidth, kX4FrontPositions, kX3FrontPositions, kFrontBoxWidth, positions);
  const int height = UITheme::getInstance().getMetrics().buttonHintsHeight;
  out = Rect{positions[index], portraitHeight - height, width, height};
  return true;
}

bool LyraTheme::sideHintBox(const int index, const int portraitWidth, const int portraitHeight, Rect& out) const {
  (void)portraitHeight;
  if (!TouchPolicy::hintsVisible() || !sideBoxActive(index)) return false;
  const int screenWidth = portraitWidth;
  const int width = UITheme::getInstance().getMetrics().sideButtonHintsWidth;
  const int height = HintGeometry::scaleMetricY(kSideBoxHeight);
  if (HintGeometry::sideBoxesSplit()) {
    // One box per side rather than stacked: top = left edge.
    out = Rect{(index == 0) ? 0 : screenWidth - width, HintGeometry::splitSideBoxTopY(kSideBoxX3Y, height), width,
               height};
    return true;
  }
  out = Rect{screenWidth - width, HintGeometry::scaleMetricY(topHintButtonY) + index * (height + kSideBoxGap), width,
             height};
  return true;
}

void LyraTheme::drawSideButtonHints(const GfxRenderer& renderer, const char* topBtn, const char* bottomBtn, int fontId,
                                    const bool topDisabled, const bool bottomDisabled, const bool bold,
                                    const freeink::Icon* topIcon, const freeink::Icon* bottomIcon) const {
  if (!TouchPolicy::hintsVisible()) {
    return;
  }
  const EpdFontFamily::Style style = bold ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR;
  rememberSideLabels(topBtn, bottomBtn);

  const int screenWidth = renderer.getScreenWidth();
  const int buttonWidth =
      UITheme::getInstance().getMetrics().sideButtonHintsWidth;         // Width on screen (height when rotated)
  const int buttonHeight = HintGeometry::scaleMetricY(kSideBoxHeight);  // Height on screen (width when rotated)
  constexpr int buttonMargin = 0;

  const bool hasTop = topBtn != nullptr && topBtn[0] != '\0';
  const bool hasBottom = bottomBtn != nullptr && bottomBtn[0] != '\0';

  if (HintGeometry::sideBoxesSplit()) {
    // X3 / X4 Pro layout: Up on left side, Down on right side, beside the keys
    const int x3ButtonY = HintGeometry::splitSideBoxTopY(kSideBoxX3Y, buttonHeight);

    // White backing first, same reason as the X4 branch below: drawRoundedRect
    // strokes only the outline, so without this the live map shows through.
    if (topDisabled) {
      // Shrunk to a stub against the left edge it's anchored to -- same
      // corners, no text, same "still there, can't fire" look
      // drawButtonHints() gives an empty front label (kSideBoxSmallWidth).
      // Checked first, ahead of hasTop: a disabled caller (MapActivity's
      // zoom hints) still passes its glyph, and the stub must win over it.
      renderer.fillRoundedRect(buttonMargin, x3ButtonY, kSideBoxSmallWidth, buttonHeight, cornerRadius, false, true,
                               false, true, Color::White);
      renderer.drawRoundedRect(buttonMargin, x3ButtonY, kSideBoxSmallWidth, buttonHeight, 1, cornerRadius, false, true,
                               false, true, true);
    } else if (hasTop) {
      renderer.fillRoundedRect(buttonMargin, x3ButtonY, buttonWidth, buttonHeight, cornerRadius, false, true, false,
                               true, Color::White);
      renderer.drawRoundedRect(buttonMargin, x3ButtonY, buttonWidth, buttonHeight, 1, cornerRadius, false, true, false,
                               true, true);
      if (topIcon != nullptr) {
        // drawMono1bpp(), not drawIcon(): confirmed on hardware 2026-10-20 --
        // drawIcon()'s quarter turn is the same rotation that already made
        // this box's TEXT illegible (side_hint_icons.h's docstring), not a
        // convention to match.
        renderer.drawMono1bpp(topIcon->bits, buttonMargin + (buttonWidth - topIcon->w) / 2,
                              x3ButtonY + (buttonHeight - topIcon->h) / 2, topIcon->w, topIcon->h, true);
      } else {
        const int textWidth = renderer.getTextWidth(fontId, topBtn);
        renderer.drawTextRotated90CW(fontId, buttonMargin, x3ButtonY + (buttonHeight + textWidth) / 2, topBtn, true,
                                     style);
      }
    }

    if (bottomDisabled) {
      const int rightX = screenWidth - kSideBoxSmallWidth;
      renderer.fillRoundedRect(rightX, x3ButtonY, kSideBoxSmallWidth, buttonHeight, cornerRadius, true, false, true,
                               false, Color::White);
      renderer.drawRoundedRect(rightX, x3ButtonY, kSideBoxSmallWidth, buttonHeight, 1, cornerRadius, true, false, true,
                               false, true);
    } else if (hasBottom) {
      const int rightX = screenWidth - buttonWidth;
      renderer.fillRoundedRect(rightX, x3ButtonY, buttonWidth, buttonHeight, cornerRadius, true, false, true, false,
                               Color::White);
      renderer.drawRoundedRect(rightX, x3ButtonY, buttonWidth, buttonHeight, 1, cornerRadius, true, false, true, false,
                               true);
      if (bottomIcon != nullptr) {
        renderer.drawMono1bpp(bottomIcon->bits, rightX + (buttonWidth - bottomIcon->w) / 2,
                              x3ButtonY + (buttonHeight - bottomIcon->h) / 2, bottomIcon->w, bottomIcon->h, true);
      } else {
        const int textWidth = renderer.getTextWidth(fontId, bottomBtn);
        renderer.drawTextRotated90CW(fontId, rightX, x3ButtonY + (buttonHeight + textWidth) / 2, bottomBtn, true,
                                     style);
      }
    }
  } else {
    // X4 layout: Both buttons stacked on right side
    const char* labels[] = {topBtn, bottomBtn};
    const int x = screenWidth - buttonWidth;
    const int smallX = screenWidth - kSideBoxSmallWidth;
    const int topY = HintGeometry::scaleMetricY(topHintButtonY);
    const int boxY[] = {topY, topY + buttonHeight + kSideBoxGap};

    // White backing first, same pairing drawButtonHints() uses just above
    // (fillRoundedRect then drawRoundedRect) -- this call draws no fill of
    // its own otherwise, so a caller over live content (a map, a rendered
    // page) shows through it. Right edge (x+width / smallX+kSideBoxSmallWidth)
    // stays flush with the screen edge in both sizes -- same anchor
    // drawButtonHints() keeps against the bottom edge when it shrinks a box.
    if (topDisabled) {
      // Checked first, ahead of hasTop -- same reason as the X3 branch above.
      renderer.fillRoundedRect(smallX, topY, kSideBoxSmallWidth, buttonHeight, cornerRadius, true, false, true, false,
                               Color::White);
      renderer.drawRoundedRect(smallX, topY, kSideBoxSmallWidth, buttonHeight, 1, cornerRadius, true, false, true,
                               false, true);
    } else if (hasTop) {
      renderer.fillRoundedRect(x, topY, buttonWidth, buttonHeight, cornerRadius, true, false, true, false,
                               Color::White);
      renderer.drawRoundedRect(x, topY, buttonWidth, buttonHeight, 1, cornerRadius, true, false, true, false, true);
    }

    if (bottomDisabled) {
      renderer.fillRoundedRect(smallX, boxY[1], kSideBoxSmallWidth, buttonHeight, cornerRadius, true, false, true,
                               false, Color::White);
      renderer.drawRoundedRect(smallX, boxY[1], kSideBoxSmallWidth, buttonHeight, 1, cornerRadius, true, false, true,
                               false, true);
    } else if (hasBottom) {
      renderer.fillRoundedRect(x, boxY[1], buttonWidth, buttonHeight, cornerRadius, true, false, true, false,
                               Color::White);
      renderer.drawRoundedRect(x, boxY[1], buttonWidth, buttonHeight, 1, cornerRadius, true, false, true, false, true);
    }

    const bool disabled[] = {topDisabled, bottomDisabled};
    const freeink::Icon* icons[] = {topIcon, bottomIcon};
    for (int i = 0; i < 2; i++) {
      // Disabled beats a non-empty label here too -- MapActivity always
      // passes "+"/"--", and the stub box above must show no text.
      if (!disabled[i] && labels[i] != nullptr && labels[i][0] != '\0') {
        const int y = topY + (i * buttonHeight) + kSideBoxGap;
        if (icons[i] != nullptr) {
          renderer.drawMono1bpp(icons[i]->bits, x + (buttonWidth - icons[i]->w) / 2,
                                y + (buttonHeight - icons[i]->h) / 2, icons[i]->w, icons[i]->h, true);
          continue;
        }
        const int textWidth = renderer.getTextWidth(fontId, labels[i]);
        renderer.drawTextRotated90CW(fontId, x, y + (buttonHeight + textWidth) / 2, labels[i], true, style);
      }
    }
  }
}

void LyraTheme::drawRecentBookCover(GfxRenderer& renderer, Rect rect, const std::vector<RecentBook>& recentBooks,
                                    const int selectorIndex, bool& coverRendered, bool& coverBufferStored,
                                    bool& bufferRestored, std::function<bool()> storeCoverBuffer) const {
  const int tileWidth = rect.width - 2 * LyraMetrics::values.contentSidePadding;
  const int tileHeight = rect.height;
  const int tileY = rect.y;
  const bool hasContinueReading = !recentBooks.empty();
  if (coverWidth == 0) {
    coverWidth = LyraMetrics::values.homeCoverHeight * 0.6;
  }

  // Draw book card regardless, fill with message based on `hasContinueReading`
  // Draw cover image as background if available (inside the box)
  // Only load from SD on first render, then use stored buffer
  if (hasContinueReading) {
    RecentBook book = recentBooks[0];
    if (!coverRendered) {
      std::string coverPath = book.coverBmpPath;
      bool hasCover = true;
      int tileX = LyraMetrics::values.contentSidePadding;
      if (coverPath.empty()) {
        hasCover = false;
      } else {
        const std::string coverBmpPath = UITheme::getCoverThumbPath(coverPath, LyraMetrics::values.homeCoverHeight);

        // First time: load cover from SD and render
        HalFile file;
        if (Storage.openFileForRead("HOME", coverBmpPath, file)) {
          Bitmap bitmap(file);
          if (bitmap.parseHeaders() == BmpReaderError::Ok) {
            coverWidth = bitmap.getWidth();
            renderer.drawBitmap(bitmap, tileX + hPaddingInSelection, tileY + hPaddingInSelection, coverWidth,
                                LyraMetrics::values.homeCoverHeight);
          } else {
            hasCover = false;
          }
          file.close();
        }
      }

      // Draw either way
      renderer.drawRect(tileX + hPaddingInSelection, tileY + hPaddingInSelection, coverWidth,
                        LyraMetrics::values.homeCoverHeight, true);

      if (!hasCover) {
        // Render empty cover
        renderer.fillRect(tileX + hPaddingInSelection,
                          tileY + hPaddingInSelection + (LyraMetrics::values.homeCoverHeight / 3), coverWidth,
                          2 * LyraMetrics::values.homeCoverHeight / 3, true);
        renderer.drawIcon(CoverIcon, tileX + hPaddingInSelection + 24, tileY + hPaddingInSelection + 24, 32);
      }

      coverBufferStored = storeCoverBuffer();
      coverRendered = coverBufferStored;  // Only consider it rendered if we successfully stored the buffer
    }

    bool bookSelected = (selectorIndex == 0);

    int tileX = LyraMetrics::values.contentSidePadding;
    int textWidth = tileWidth - 2 * hPaddingInSelection - LyraMetrics::values.verticalSpacing - coverWidth;

    if (bookSelected) {
      // Draw selection box
      renderer.fillRoundedRect(tileX, tileY, tileWidth, hPaddingInSelection, cornerRadius, true, true, false, false,
                               Color::LightGray);
      renderer.fillRectDither(tileX, tileY + hPaddingInSelection, hPaddingInSelection,
                              LyraMetrics::values.homeCoverHeight, Color::LightGray);
      renderer.fillRectDither(tileX + hPaddingInSelection + coverWidth, tileY + hPaddingInSelection,
                              tileWidth - hPaddingInSelection - coverWidth, LyraMetrics::values.homeCoverHeight,
                              Color::LightGray);
      renderer.fillRoundedRect(tileX, tileY + LyraMetrics::values.homeCoverHeight + hPaddingInSelection, tileWidth,
                               hPaddingInSelection, cornerRadius, false, false, true, true, Color::LightGray);
    }

    auto titleLines = renderer.wrappedText(UI_12_FONT_ID, book.title.c_str(), textWidth, 3, EpdFontFamily::BOLD);

    auto author = renderer.truncatedText(UI_10_FONT_ID, book.author.c_str(), textWidth);
    const int titleLineHeight = renderer.getLineHeight(UI_12_FONT_ID);
    const int titleBlockHeight = titleLineHeight * static_cast<int>(titleLines.size());
    const int authorHeight = book.author.empty() ? 0 : (renderer.getLineHeight(UI_10_FONT_ID) * 3 / 2);
    const int totalBlockHeight = titleBlockHeight + authorHeight;
    int titleY = tileY + tileHeight / 2 - totalBlockHeight / 2;
    const int textX = tileX + hPaddingInSelection + coverWidth + LyraMetrics::values.verticalSpacing;
    for (const auto& line : titleLines) {
      renderer.drawText(UI_12_FONT_ID, textX, titleY, line.c_str(), true, EpdFontFamily::BOLD);
      titleY += titleLineHeight;
    }
    if (!book.author.empty()) {
      titleY += renderer.getLineHeight(UI_10_FONT_ID) / 2;
      renderer.drawText(UI_10_FONT_ID, textX, titleY, author.c_str(), true);
    }
  } else {
    drawEmptyRecents(renderer, rect);
  }
}

void LyraTheme::drawEmptyRecents(const GfxRenderer& renderer, const Rect rect) const {
  constexpr int padding = 48;
  renderer.drawText(UI_12_FONT_ID, rect.x + padding,
                    rect.y + rect.height / 2 - renderer.getLineHeight(UI_12_FONT_ID) - 2, tr(STR_NO_OPEN_BOOK), true,
                    EpdFontFamily::BOLD);
  renderer.drawText(UI_10_FONT_ID, rect.x + padding, rect.y + rect.height / 2 + 2, tr(STR_START_READING), true);
}

void LyraTheme::drawButtonMenu(GfxRenderer& renderer, Rect rect, int buttonCount, int selectedIndex,
                               const std::function<std::string(int index)>& buttonLabel,
                               const std::function<UIIcon(int index)>& rowIcon) const {
  for (int i = 0; i < buttonCount; ++i) {
    int tileWidth = rect.width - LyraMetrics::values.contentSidePadding * 2;
    Rect tileRect = Rect{rect.x + LyraMetrics::values.contentSidePadding,
                         rect.y + i * (LyraMetrics::values.menuRowHeight + LyraMetrics::values.menuSpacing), tileWidth,
                         LyraMetrics::values.menuRowHeight};

    const bool selected = selectedIndex == i;

    if (selected) {
      renderer.fillRoundedRect(tileRect.x, tileRect.y, tileRect.width, tileRect.height, cornerRadius, Color::LightGray);
    }

    std::string labelStr = buttonLabel(i);
    const char* label = labelStr.c_str();
    int textX = tileRect.x + 16;
    const int lineHeight = renderer.getLineHeight(UI_12_FONT_ID);
    const int textY = tileRect.y + (LyraMetrics::values.menuRowHeight - lineHeight) / 2;

    if (rowIcon != nullptr) {
      UIIcon icon = rowIcon(i);
      const uint8_t* iconBitmap = iconForName(icon, mainMenuIconSize);
      if (iconBitmap != nullptr) {
        renderer.drawIcon(iconBitmap, textX, textY, mainMenuIconSize);
        textX += mainMenuIconSize + hPaddingInSelection + 2;
      }
    }

    renderer.drawText(UI_12_FONT_ID, textX, textY, label, true);
  }
}
