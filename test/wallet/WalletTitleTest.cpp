// The title a person reads for a camera-named photo (WalletTitle.h).

#include <gtest/gtest.h>

#include "WalletTitle.h"

namespace {
constexpr const char* kFmt = "Photo %04d-%02d-%02d %02d:%02d";
}

TEST(WalletTitle, ACameraTimestampBecomesADate) {
  char out[48];
  EXPECT_TRUE(wallet::displayTitle("20261129_225222", kFmt, out, sizeof(out)));
  EXPECT_STREQ("Photo 2026-11-29 22:52", out);
}

TEST(WalletTitle, AnyOtherTitleIsPassedThrough) {
  char out[48];
  EXPECT_FALSE(wallet::displayTitle("Boarding pass", kFmt, out, sizeof(out)));
  EXPECT_STREQ("Boarding pass", out);
  EXPECT_FALSE(wallet::displayTitle("20261129_2252", kFmt, out, sizeof(out)));     // short
  EXPECT_FALSE(wallet::displayTitle("20261129_225222x", kFmt, out, sizeof(out)));  // long
  EXPECT_FALSE(wallet::displayTitle("20261129-225222", kFmt, out, sizeof(out)));   // no underscore
  EXPECT_FALSE(wallet::displayTitle("20261329_225222", kFmt, out, sizeof(out)));   // month 13
  EXPECT_STREQ("20261329_225222", out);
}

TEST(WalletTitle, ThePhonesDuplicateSuffixSurvives) {
  char out[48];
  EXPECT_TRUE(wallet::displayTitle("20261128_091121~2", kFmt, out, sizeof(out)));
  EXPECT_STREQ("Photo 2026-11-28 09:11 ~2", out);
  EXPECT_TRUE(wallet::displayTitle("20261128_091121~123", kFmt, out, sizeof(out)));
  EXPECT_STREQ("Photo 2026-11-28 09:11 ~123", out);
  EXPECT_FALSE(wallet::displayTitle("20261128_091121~", kFmt, out, sizeof(out)));      // no digit
  EXPECT_FALSE(wallet::displayTitle("20261128_091121~1234", kFmt, out, sizeof(out)));  // four digits
  EXPECT_FALSE(wallet::displayTitle("20261128_091121~2a", kFmt, out, sizeof(out)));    // not a number
  EXPECT_FALSE(wallet::displayTitle("20261128_091121-2", kFmt, out, sizeof(out)));     // other mark
  EXPECT_STREQ("20261128_091121-2", out);
}

TEST(WalletTitle, ASuffixThatDoesNotFitIsDroppedNotCut) {
  char out[26];  // room for "Photo 2026-11-28 09:11 ~1" but not "~12"
  EXPECT_TRUE(wallet::displayTitle("20261128_091121~12", kFmt, out, sizeof(out)));
  EXPECT_STREQ("Photo 2026-11-28 09:11", out);
  EXPECT_TRUE(wallet::displayTitle("20261128_091121~1", kFmt, out, sizeof(out)));
  EXPECT_STREQ("Photo 2026-11-28 09:11 ~1", out);
}

TEST(WalletTitle, ANullOrEmptyTitleLeavesAnEmptyString) {
  char out[8] = "x";
  EXPECT_FALSE(wallet::displayTitle(nullptr, kFmt, out, sizeof(out)));
  EXPECT_STREQ("", out);
  EXPECT_FALSE(wallet::displayTitle("", kFmt, out, sizeof(out)));
  EXPECT_STREQ("", out);
}
