// The 2bpp page -> plane unpack the viewer uses to window assetType 6 (T-196).

#include <gtest/gtest.h>

#include "WalletAsset.h"

using wallet::GreyPlane;

namespace {
bool bitOf(const uint8_t* row, uint32_t x) { return (row[x / 8] >> (7 - (x % 8))) & 1u; }
uint8_t valueOf(const uint8_t* row2bpp, uint32_t x) { return (row2bpp[x / 4] >> (6 - 2 * (x % 4))) & 0x3u; }
}  // namespace

TEST(WalletGreyUnpack, EveryByteAndPlaneMatchesThePerPixelTable) {
  // Two source bytes per plane byte, so a row of 128 source bytes covers all 256
  // byte values twice over in both positions.
  uint8_t src[512];
  for (int i = 0; i < 512; ++i) src[i] = static_cast<uint8_t>(i & 0xFF);
  for (uint8_t p = 0; p < wallet::kGreyPlaneCount; ++p) {
    const auto plane = static_cast<GreyPlane>(p);
    uint8_t dst[256] = {0};
    wallet::greyImageRowToPlane(src, dst, sizeof(dst), plane);
    for (uint32_t x = 0; x < 256 * 8; ++x) {
      const bool want = wallet::greyPlaneBit(wallet::greyShadeFromValue(valueOf(src, x)), plane);
      ASSERT_EQ(want, bitOf(dst, x)) << "plane " << int(p) << " pixel " << x;
    }
  }
}

TEST(WalletGreyUnpack, TheThreePlanesEncodeTheSourceLevelExactly) {
  uint8_t src[64];
  for (int i = 0; i < 64; ++i) src[i] = static_cast<uint8_t>(i * 37 + 11);
  uint8_t base[32], lsb[32], msb[32];
  wallet::greyImageRowToPlane(src, base, 32, GreyPlane::Base);
  wallet::greyImageRowToPlane(src, lsb, 32, GreyPlane::Lsb);
  wallet::greyImageRowToPlane(src, msb, 32, GreyPlane::Msb);
  for (uint32_t x = 0; x < 256; ++x) {
    EXPECT_EQ(valueOf(src, x), wallet::greyValueFromPlaneBits(bitOf(base, x), bitOf(lsb, x), bitOf(msb, x)))
        << "pixel " << x;
  }
}
