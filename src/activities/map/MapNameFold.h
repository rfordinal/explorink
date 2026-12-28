#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

// Turns a place name into the form a search compares: lower case, no
// diacritics, every separator one space.
//
// Why: the keyboard types plain ASCII (KeyboardEntryActivity's layouts), and a
// rider on four keys will not hunt for a caron. "zilina" has to find "Žilina"
// and "sulov hradna" has to find "Súľov-Hradná". Both sides go through this one
// function, so the comparison afterwards is a byte compare.
//
// Covers the Latin blocks our tiles hold (Latin-1, Extended-A, the Romanian and
// Vietnamese letters) and the case of Cyrillic. A script it does not know passes
// through unchanged: such a name still lists, it just cannot be typed.
//
// Pure and header-only, host-tested (test/map_place_search/).
namespace MapNameFold {

// U+0100..U+017F, one base letter per code point. The three ligatures in the
// block (ĳ, œ) are handled before the table is read.
inline constexpr char kLatinExtA[] =
    "aaaaaa"        // 0100
    "cccccccc"      // 0106
    "dddd"          // 010E
    "eeeeeeeeee"    // 0112
    "gggggggg"      // 011C
    "hhhh"          // 0124
    "iiiiiiiiii"    // 0128
    "ii"            // 0132, ĳ
    "jj"            // 0134
    "kkk"           // 0136
    "llllllllll"    // 0139
    "nnnnnnnnn"     // 0143
    "oooooo"        // 014C
    "oo"            // 0152, œ
    "rrrrrr"        // 0154
    "ssssssss"      // 015A
    "tttttt"        // 0162
    "uuuuuuuuuuuu"  // 0168
    "ww"            // 0174
    "yyy"           // 0176
    "zzzzzz"        // 0179
    "s";            // 017F
static_assert(sizeof(kLatinExtA) == 0x80 + 1, "one letter per code point in U+0100..U+017F");

// U+00C0..U+00DF; U+00E0..U+00FF is the same row in lower case. A space is a
// separator (the multiplication and division signs).
inline constexpr char kLatin1[] = "aaaaaaaceeeeiiiidnooooo ouuuuyts";
static_assert(sizeof(kLatin1) == 0x20 + 1, "one letter per code point in U+00C0..U+00DF");

// Decodes one code point and advances `p`. A malformed byte comes back as a
// separator and advances by one, so a truncated name cannot run past its nul.
inline uint32_t nextCodePoint(const char*& p) {
  const auto b0 = static_cast<uint8_t>(*p);
  size_t extra = 0;
  uint32_t cp = 0;
  if (b0 < 0x80) {
    ++p;
    return b0;
  }
  if ((b0 & 0xE0) == 0xC0) {
    extra = 1;
    cp = b0 & 0x1Fu;
  } else if ((b0 & 0xF0) == 0xE0) {
    extra = 2;
    cp = b0 & 0x0Fu;
  } else if ((b0 & 0xF8) == 0xF0) {
    extra = 3;
    cp = b0 & 0x07u;
  } else {
    ++p;
    return ' ';
  }
  for (size_t i = 1; i <= extra; ++i) {
    const auto b = static_cast<uint8_t>(p[i]);
    if ((b & 0xC0) != 0x80) {
      ++p;
      return ' ';
    }
    cp = (cp << 6) | (b & 0x3Fu);
  }
  p += extra + 1;
  return cp;
}

// Writes the folded form of one code point into `out` (at most 4 bytes) and
// returns its length. 0 means "drop it", a single space means "separator".
inline size_t foldCodePoint(uint32_t cp, char out[4]) {
  const auto one = [&out](char c) {
    out[0] = c;
    return static_cast<size_t>(1);
  };
  const auto two = [&out](char a, char b) {
    out[0] = a;
    out[1] = b;
    return static_cast<size_t>(2);
  };

  if (cp < 0x80) {
    if (cp >= 'A' && cp <= 'Z') return one(static_cast<char>(cp + ('a' - 'A')));
    if ((cp >= 'a' && cp <= 'z') || (cp >= '0' && cp <= '9')) return one(static_cast<char>(cp));
    return one(' ');
  }
  if (cp < 0xC0) return one(' ');  // Latin-1 punctuation and the no-break space
  if (cp < 0x100) {
    if (cp == 0xC6 || cp == 0xE6) return two('a', 'e');
    if (cp == 0xDE || cp == 0xFE) return two('t', 'h');
    if (cp == 0xDF) return two('s', 's');
    if (cp == 0xFF) return one('y');
    return one(kLatin1[(cp - 0xC0) & 0x1F]);
  }
  if (cp < 0x180) {
    if (cp == 0x132 || cp == 0x133) return two('i', 'j');
    if (cp == 0x152 || cp == 0x153) return two('o', 'e');
    return one(kLatinExtA[cp - 0x100]);
  }
  if (cp == 0x1A0 || cp == 0x1A1) return one('o');
  if (cp == 0x1AF || cp == 0x1B0) return one('u');
  if (cp == 0x218 || cp == 0x219) return one('s');
  if (cp == 0x21A || cp == 0x21B) return one('t');
  // Combining marks: a name stored decomposed ("Z" + caron) folds like the
  // precomposed one.
  if (cp >= 0x300 && cp <= 0x36F) return 0;
  // Vietnamese, laid out by base letter.
  if (cp >= 0x1EA0 && cp <= 0x1EF9) {
    if (cp <= 0x1EB7) return one('a');
    if (cp <= 0x1EC7) return one('e');
    if (cp <= 0x1ECB) return one('i');
    if (cp <= 0x1EE3) return one('o');
    if (cp <= 0x1EF1) return one('u');
    return one('y');
  }
  if (cp >= 0x2000 && cp <= 0x206F) return one(' ');  // dashes, curly quotes, thin spaces
  if (cp >= 0x410 && cp <= 0x42F) cp += 0x20;
  if (cp >= 0x400 && cp <= 0x40F) cp += 0x50;

  if (cp < 0x800) return two(static_cast<char>(0xC0 | (cp >> 6)), static_cast<char>(0x80 | (cp & 0x3F)));
  if (cp < 0x10000) {
    out[0] = static_cast<char>(0xE0 | (cp >> 12));
    out[1] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    out[2] = static_cast<char>(0x80 | (cp & 0x3F));
    return 3;
  }
  out[0] = static_cast<char>(0xF0 | (cp >> 18));
  out[1] = static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
  out[2] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
  out[3] = static_cast<char>(0x80 | (cp & 0x3F));
  return 4;
}

// Folds `in` into `out`, nul-terminated, never splitting a code point. Leading
// and trailing separators are gone and a run of them is one space. Returns the
// length written. Folding never grows a name, so `cap` = the input's own size
// always fits.
inline size_t fold(const char* in, char* out, size_t cap) {
  if (out == nullptr || cap == 0) return 0;
  size_t len = 0;
  bool pendingSpace = false;
  if (in != nullptr) {
    const char* p = in;
    while (*p != '\0') {
      char piece[4];
      const size_t n = foldCodePoint(nextCodePoint(p), piece);
      if (n == 0) continue;
      if (n == 1 && piece[0] == ' ') {
        pendingSpace = len > 0;
        continue;
      }
      if (len + n + (pendingSpace ? 1u : 0u) >= cap) break;
      if (pendingSpace) out[len++] = ' ';
      pendingSpace = false;
      std::memcpy(&out[len], piece, n);
      len += n;
    }
  }
  out[len] = '\0';
  return len;
}

// How well a folded name answers a folded query. Lower is better, and it is the
// first thing a result list is ordered by.
enum class Match : uint8_t {
  Exact = 0,       // "nitra" -> Nitra
  Prefix = 1,      // "nitr" -> Nitra, Nitrianska Streda
  WordPrefix = 2,  // "hrad" -> Súľov-Hradná
  Inside = 3,      // "rava" -> Orava
  None = 4,
};

inline Match match(const char* name, const char* query) {
  if (name == nullptr || query == nullptr || query[0] == '\0') return Match::None;
  const size_t queryLen = std::strlen(query);
  Match best = Match::None;
  for (const char* at = std::strstr(name, query); at != nullptr; at = std::strstr(at + 1, query)) {
    if (at == name) return name[queryLen] == '\0' ? Match::Exact : Match::Prefix;
    if (*(at - 1) == ' ') return Match::WordPrefix;
    best = Match::Inside;
  }
  return best;
}

}  // namespace MapNameFold
