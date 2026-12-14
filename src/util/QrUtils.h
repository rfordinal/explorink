#pragma once

#include <GfxRenderer.h>

#include <string>

#include "components/themes/BaseTheme.h"

namespace QrUtils {

// Renders a QR code with the given text payload within the specified bounding box.
void drawQrCode(const GfxRenderer& renderer, const Rect& bounds, const std::string& textPayload);

// Draws at a version and error-correction level the caller chose, with modules
// no larger than `maxModulePx` (0: as large as `bounds` allows). For a caller
// that knows its payload's size: the length ladder above jumps from version 4
// straight to 10, and the library draws a corrupt code rather than refusing
// one too small (QrUtils.cpp). False when the code could not be built.
bool drawQrCodeAt(const GfxRenderer& renderer, const Rect& bounds, const char* text, uint8_t version, uint8_t ecc,
                  int maxModulePx);

}  // namespace QrUtils
