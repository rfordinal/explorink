#pragma once

#include <cstddef>
#include <cstdio>
#include <cstring>

// A document title a person can read.
//
// The phone names an imported photo after its file, so the list showed
// "20261129_225222" -- a camera's timestamp, read by nobody (wallet UX review,
// 2026-11-30). A title of exactly that shape, YYYYMMDD_HHMMSS, is shown through
// `photoFormat` ("Photo %04d-%02d-%02d %02d:%02d" in English); anything else is
// passed through. ISO date order on purpose: a month name would need a
// translated table, a number does not. Pure, so the host test can pin it.
//
// The phone keeps two imports of one file apart with a "~N" suffix
// ("20261128_091121~2"), and board A's list showed that raw while the row
// above it read "Photo ..." (2026-12-01). So a stamp followed by "~" and one to
// three digits keeps the suffix after the formatted title: the two rows must
// stay told apart, and the number is how.
namespace wallet {

inline bool isDigit(const char c) { return c >= '0' && c <= '9'; }

inline int digits(const char* s, const int n) {
  int v = 0;
  for (int i = 0; i < n; ++i) v = v * 10 + (s[i] - '0');
  return v;
}

// True when `in` was rewritten into `out`; false means `out` holds `in` as is.
inline bool displayTitle(const char* in, const char* photoFormat, char* out, const size_t outLen) {
  if (out == nullptr || outLen == 0) return false;
  out[0] = '\0';
  if (in == nullptr) return false;
  // Copied into a fixed buffer first: the checks below then index a 21-byte
  // array whatever `in` was, so a short title is never read past its end and the
  // compiler can see that too.
  char s[21] = {0};
  size_t n = 0;
  while (n < 20 && in[n] != '\0') {
    s[n] = in[n];
    ++n;
  }
  // Exactly 15, or 15 plus "~" and one to three digits; n == 20 means the
  // loop stopped early, so the title is longer than any of those.
  bool stamp = n == 15 || (n >= 17 && n <= 19 && s[15] == '~');
  for (size_t i = 16; i < n && stamp; ++i) stamp = isDigit(s[i]);
  for (size_t i = 0; i < 15 && stamp; ++i) stamp = i == 8 ? s[i] == '_' : isDigit(s[i]);
  if (stamp) {
    const int month = digits(s + 4, 2);
    const int day = digits(s + 6, 2);
    const int hour = digits(s + 9, 2);
    const int minute = digits(s + 11, 2);
    if (month < 1 || month > 12 || day < 1 || day > 31 || hour > 23 || minute > 59) stamp = false;
    if (stamp) {
      const int used = snprintf(out, outLen, photoFormat, digits(s, 4), month, day, hour, minute);
      // Whole or not at all: a cut "~1" of "~12" names a different copy.
      if (n > 15 && used >= 0 && static_cast<size_t>(used) + 1 + (n - 15) < outLen) {
        // memcpy, not snprintf: the length is known and checked above, and
        // snprintf's "%s" drew -Wformat-truncation the guard cannot silence.
        out[used] = ' ';
        memcpy(out + used + 1, s + 15, n - 15);
        out[used + 1 + (n - 15)] = '\0';
      }
      return true;
    }
  }
  snprintf(out, outLen, "%s", in);
  return false;
}

}  // namespace wallet
