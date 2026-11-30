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

TEST(WalletTitle, ANullOrEmptyTitleLeavesAnEmptyString) {
  char out[8] = "x";
  EXPECT_FALSE(wallet::displayTitle(nullptr, kFmt, out, sizeof(out)));
  EXPECT_STREQ("", out);
  EXPECT_FALSE(wallet::displayTitle("", kFmt, out, sizeof(out)));
  EXPECT_STREQ("", out);
}
