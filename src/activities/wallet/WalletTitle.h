#pragma once

#include <cstddef>
#include <cstdio>

// A document title a person can read.
//
// The phone names an imported photo after its file, so the list showed
// "20261129_225222" -- a camera's timestamp, read by nobody (wallet UX review,
// 2026-11-30). A title of exactly that shape, YYYYMMDD_HHMMSS, is shown through
// `photoFormat` ("Photo %04d-%02d-%02d %02d:%02d" in English); anything else is
// passed through. ISO date order on purpose: a month name would need a
// translated table, a number does not. Pure, so the host test can pin it.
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
  // Copied into a fixed buffer first: the checks below then index a 17-byte
  // array whatever `in` was, so a short title is never read past its end and the
  // compiler can see that too.
  char s[17] = {0};
  size_t n = 0;
  while (n < 16 && in[n] != '\0') {
    s[n] = in[n];
    ++n;
  }
  bool stamp = n == 15;  // the loop stopped at 15, so in[15] is the terminator
  for (size_t i = 0; i < 15 && stamp; ++i) stamp = i == 8 ? s[i] == '_' : isDigit(s[i]);
  if (stamp) {
    const int month = digits(s + 4, 2);
    const int day = digits(s + 6, 2);
    const int hour = digits(s + 9, 2);
    const int minute = digits(s + 11, 2);
    if (month < 1 || month > 12 || day < 1 || day > 31 || hour > 23 || minute > 59) stamp = false;
    if (stamp) {
      snprintf(out, outLen, photoFormat, digits(s, 4), month, day, hour, minute);
      return true;
    }
  }
  snprintf(out, outLen, "%s", in);
  return false;
}

}  // namespace wallet
