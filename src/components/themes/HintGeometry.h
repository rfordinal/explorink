#pragma once

#include <BoardConfig.h>
#include <HalGPIO.h>

// Where the on-screen button hint boxes sit on a panel that is not an X4 or an X3.
//
// The X4 and X3 position arrays in each theme are hand-tuned to the physical
// keys under the glass -- the box has to sit above the key it names, so those
// numbers are never derived from anything. Every other panel has no keys under
// the boxes at all (T5 S3 Pro has none; X4 Pro has two on the side), so there
// the boxes are the buttons, and the only requirement is that they land on the
// screen in the same arrangement. Scaling the X4's 480x800 portrait layout does
// that for any panel size and keeps one set of numbers to maintain.
namespace HintGeometry {

// Boards whose two side keys sit on opposite edges get one side box per edge,
// beside the key it names: Up on the left, Down on the right. The X4 stacks
// both keys on the right edge, so it stacks both boxes there.
//
// The X4 Pro has one key on each side -- GPIO0 is Up on the left edge, GPIO7 is
// Down on the right (BoardConfig.h, XTEINK_X4_PRO's button row) -- and until
// 2026-12-05 it fell through to the X4's stacked layout: "+" and "-" both on
// the right, the "+" naming a key on the other edge of the device.
//
// The X4 Classic has the same two side keys on the same two GPIOs. Behind the
// device flag because the simulator's reduced BoardConfig.h has no such board.
inline bool sideBoxesSplit() {
#if FREEINK_DEVICE_X4CLASSIC
  if (BoardConfig::isX4Classic()) return true;
#endif
  return gpio.deviceIsX3() || BoardConfig::isX4Pro();
}

// Centre of both X4 Pro side keys in portrait pixels. Measured on the glass
// 2026-12-05: a 40 px ruler pushed with CMD:SHOWIMAGE, both keys centred on
// mark 6 (y 240) and spanning 4.5 to 7.5 (y 180 to 300), left and right alike.
// The X4 Classic uses the same number: judged by eye on its glass 2026-12-28, the
// boxes sit beside the keys. No ruler was used there.
constexpr int kX4ProSideKeyCenterY = 240;

// Top edge of a split side box of `boxHeight`. The X3 keeps its theme's own
// hand-tuned number; the X4 Pro centres the box on its measured keys.
inline int splitSideBoxTopY(int x3TopY, int boxHeight) {
  return gpio.deviceIsX3() ? x3TopY : kX4ProSideKeyCenterY - boxHeight / 2;
}

// The X4's portrait screen, the reference every scaled layout comes from.
constexpr int kRefWidth = 480;
constexpr int kRefHeight = 800;

inline int scaleX(int v, int screenWidth) { return v * screenWidth / kRefWidth; }
inline int scaleY(int v, int screenHeight) { return v * screenHeight / kRefHeight; }

// True when this panel needs the scaled layout rather than a hand-tuned array.
inline bool scaled(int screenWidth) { return !gpio.deviceIsX3() && screenWidth != kRefWidth; }

// Fill out[0..3] with the left edge of each front hint box and return the box
// width. x4Positions/x3Positions/refBoxWidth are the theme's own numbers.
inline int frontRow(int screenWidth, const int* x4Positions, const int* x3Positions, int refBoxWidth, int out[4]) {
  const int* source = gpio.deviceIsX3() ? x3Positions : x4Positions;
  if (!scaled(screenWidth)) {
    for (int i = 0; i < 4; i++) out[i] = source[i];
    return refBoxWidth;
  }
  for (int i = 0; i < 4; i++) out[i] = scaleX(x4Positions[i], screenWidth);
  return scaleX(refBoxWidth, screenWidth);
}

// The panel in portrait logical coordinates. GfxRenderer derives the same pair
// from the panel dimensions (portrait width is the panel's short side), but
// ThemeMetrics is a singleton with no renderer to ask, so it reads the board
// profile directly.
inline int portraitWidth() { return BoardConfig::ACTIVE.displayHeight; }
inline int portraitHeight() { return BoardConfig::ACTIVE.displayWidth; }

// Scale a theme metric written against the X4's 480px-wide portrait screen.
// A no-op on the X4 and the X3, whose metrics are the hand-tuned originals.
inline int scaleMetric(int v) { return scaled(portraitWidth()) ? scaleX(v, portraitWidth()) : v; }

// The vertical counterpart. A box's Y follows the taller axis, which on a panel
// with a different aspect ratio is not the same factor as its X.
inline int scaleMetricY(int v) { return scaled(portraitWidth()) ? scaleY(v, portraitHeight()) : v; }

}  // namespace HintGeometry
