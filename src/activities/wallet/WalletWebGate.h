#pragma once

#include <cstddef>
#include <cstring>
#include <string_view>

// May a Wi-Fi write touch this path? The wallet's half of that question.
//
// **No wallet file is written over Wi-Fi or WebDAV, by any verb** (T-2103,
// 2026-12-02). Every one of `POST /upload`, the WebSocket upload, `/mkdir`,
// `/rename`, `/move`, `/delete` and WebDAV `PUT` / `DELETE` / `MKCOL` / `MOVE` /
// `COPY` asks this before it touches the card, for every path it acts on.
//
// Why refuse rather than seal there, as the BLE receiver does:
//
//   - **Nothing on the Wi-Fi side knows who is sending.** The BLE path runs
//     inside a Noise session with a phone this device paired with
//     (WalletSyncLink); the web server answers anybody who joined the access
//     point or shares the LAN. Sealing a stranger's bytes would make them look
//     exactly like the rider's documents.
//   - **The bypass was real, not argued.** 2026-12-01, X3, firmware
//     t2124-wallet-full 9e5fc333: the phone's Wi-Fi sync put its own EWA1 assets
//     on the card over `POST /upload`, past the sealer, and every page of a
//     50-document wallet drew noise.
//   - **The list is the same story**: `index.enc`, `index.bak`, `l/*` and `m/*`
//     are what the sealed manifest install writes (WalletManifestInstall.h).
//     A Wi-Fi write to one of them is an unsealed list, a deleted backup, or a
//     directory where the half-swap survivor belongs.
//
// The readers refuse an EWA1 on the card anyway (WalletAsset.h, AssetSource),
// so a write that slipped past here would show "not sealed", not a page. This
// gate is what keeps the card from holding the attempt at all, and what keeps a
// DELETE of `index.bak` from destroying the one copy a cut install leaves.
//
// **A string gate in front of FAT, so it refuses every spelling FAT could
// resolve to the wallet, not just the one it is written in.** The BLE receiver
// learned each of these one review at a time (MapTransferPath.h,
// WalletAssetIngest.h); they all apply here:
//
//   - case: SdFat compares names folded (`FatFile::cmpName()`).
//   - leading spaces, which `parsePathName()` skips, and trailing dots and
//     spaces, which FAT trims.
//   - `.` and `..`, which are real directory entries on FAT: a `..` the web
//     layer did not resolve walks the tree.
//   - **the 8.3 alias.** `explorink` is nine characters, so it also answers to a
//     short name -- every form is listed at componentMayAlias() below. A first
//     component is treated as `explorink` only when it fits one of them -- not
//     for any `~`:
//     the first version refused every root file with a `~` in its name, and a
//     card written on Windows has plenty (review, 2026-12-02). `wallet` fits
//     8.3 and gets no `~` alias, but `WALLE~1`-shaped names are refused too:
//     cheap, and one less thing to be right about.
//   - **an embedded NUL.** The gate reads `length()` bytes, Storage reads up to
//     the first NUL, so `wallet%00` would be two strings. Refused outright.
//   - **the legacy root `/trailink`.** CardRootMigration renames it to
//     `/explorink` at boot when `/explorink` is absent, so a wallet written
//     under it today is a wallet under `/explorink` after a reboot.
//
// It also refuses the wallet's **ancestors** -- `/` and `/explorink` -- because
// a MOVE, DELETE or rename of a parent acts on the wallet without naming it.
// **Except for creating one** (`WebAncestor::MayCreate`): `/mkdir` or `MKCOL`
// of a missing `/explorink` harms nothing, and refusing it left a fresh card
// with no way to grow the tree over Wi-Fi.
//
// Pure, no Storage, no Arduino: host-tested in test/wallet (WalletWebGate*).

namespace wallet {

// One component as FAT will look it up: leading spaces dropped, trailing dots
// and spaces dropped. Returns the trimmed length; `start` is moved past the
// leading spaces.
inline size_t fatTrimmedComponent(const char*& start, size_t len) {
  while (len > 0 && *start == ' ') {
    ++start;
    --len;
  }
  while (len > 0 && (start[len - 1] == '.' || start[len - 1] == ' ')) --len;
  return len;
}

inline bool componentEqualFold(const char* part, size_t len, std::string_view name) {
  if (len != name.size()) return false;
  for (size_t i = 0; i < len; ++i) {
    char a = part[i];
    char b = name[i];
    if (a >= 'a' && a <= 'z') a = static_cast<char>(a - 'a' + 'A');
    if (b >= 'a' && b <= 'z') b = static_cast<char>(b - 'a' + 'A');
    if (a != b) return false;
  }
  return true;
}

inline bool isHexChar(char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }

// Could this component be FAT's short alias of `longName`? Every form a writer
// on the desk produces, from its source:
//
//   - `EXPLOR~1` .. `EXPLOR~4`, `EXPLO~10`: a prefix of the name, `~`, digits
//     (SdFat makeSFN, Windows, macOS).
//   - `EXP~1A2B`: **SdFat's own collision form** -- three letters, `~`, four
//     HEX digits from millis() (`FatFile::makeUniqueSfn()`, SdFat 2.3.1
//     FatFileLFN.cpp). The device makes this one itself when it creates
//     `/explorink` on a card whose root already holds an `EXPLOR~1`, e.g. a
//     folder called "Explorations". Round 1 of the review accepted decimal
//     digits only after the `~`, which let ~85 % of these through; round 2
//     caught it (2026-12-02).
//   - `EX1A2B~1`: Windows' hash form -- two letters, four hex digits, `~N`.
//   - `EXPLORIN`: Linux vfat mounted `nonumtail`, the first eight letters and
//     no `~` at all.
//
// So: at most eight characters, and either the first eight letters of the name,
// or a `~` whose head is a prefix of the name (or its first two letters plus
// hex) and whose tail is hex digits. No dot: none of the protected names has an
// extension, so neither has its alias.
inline bool componentMayAlias(const char* part, size_t len, const char* longName) {
  if (len > 8) return false;
  const size_t nameLen = std::strlen(longName);
  if (nameLen > 8 && len == 8 && componentEqualFold(part, 8, std::string_view(longName, 8))) return true;
  const char* tilde = static_cast<const char*>(std::memchr(part, '~', len));
  if (tilde == nullptr || tilde == part || tilde + 1 == part + len) return false;
  for (const char* d = tilde + 1; d < part + len; ++d) {
    if (!isHexChar(*d)) return false;
  }
  const size_t head = static_cast<size_t>(tilde - part);
  if (head <= nameLen && componentEqualFold(part, head, std::string_view(longName, head))) return true;
  if (head > 2 && componentEqualFold(part, 2, std::string_view(longName, 2))) {
    for (size_t k = 2; k < head; ++k) {
      if (!isHexChar(part[k])) return false;
    }
    return true;
  }
  return false;
}

// The name itself, or a short alias FAT may hand out for it.
inline bool componentMayBe(const char* part, size_t len, const char* longName) {
  return componentEqualFold(part, len, longName) || componentMayAlias(part, len, longName);
}

// Whether a verb that only CREATES the named directory may name an ancestor.
enum class WebAncestor : uint8_t { Refuse, MayCreate };

// True when a Wi-Fi write to `path` must be refused: it is the wallet
// directory, anything under it, an ancestor of it, or a spelling this function
// cannot prove is none of those. An absolute path, as the web server hands it
// to Storage; a missing leading '/' is read the same way.
inline bool webPathReachesWallet(const char* path, size_t len, const WebAncestor ancestor = WebAncestor::Refuse) {
  if (path == nullptr) return true;
  if (std::memchr(path, '\0', len) != nullptr) return true;
  // Up to the first two components are all the rule needs.
  const char* comp[2] = {nullptr, nullptr};
  size_t compLen[2] = {0, 0};
  size_t count = 0;

  const char* const end = path + len;
  const char* cursor = path;
  while (cursor < end) {
    const char* slash = static_cast<const char*>(std::memchr(cursor, '/', static_cast<size_t>(end - cursor)));
    const size_t rawLen = slash != nullptr ? static_cast<size_t>(slash - cursor) : static_cast<size_t>(end - cursor);
    if (rawLen > 0) {
      const char* part = cursor;
      const size_t partLen = fatTrimmedComponent(part, rawLen);
      // Empty after FAT's trimming means `.`, `..`, `...`, a run of spaces: each
      // is either a real directory entry that walks the tree or a name FAT
      // collapses into its neighbour. Anywhere in the path, not only near the
      // top -- `a/../explorink/wallet` is the wallet.
      if (partLen == 0) return true;
      if (count < 2) {
        comp[count] = part;
        compLen[count] = partLen;
      }
      ++count;
    }
    cursor = slash != nullptr ? slash + 1 : end;
  }

  // `/` itself: the ancestor of everything.
  if (count == 0) return true;
  const bool rootMayBeExplorink = componentMayBe(comp[0], compLen[0], "explorink");
  const bool rootMayBeLegacy = componentMayBe(comp[0], compLen[0], "trailink");
  if (!rootMayBeExplorink && !rootMayBeLegacy) return false;
  // Creating anything under a root that may be `/trailink` is refused, at any
  // depth: `/mkdir` and `MKCOL` create missing parents (HalStorage::mkdir,
  // pFlag defaults to true), so `/trailink/x` makes `/trailink` too. Next to
  // `/explorink` a second root makes CardRootMigration refuse for good, and on
  // a card whose migration once failed the wallet is stranded under it (review
  // rounds 3 and 4, 2026-12-02).
  if (rootMayBeLegacy && ancestor == WebAncestor::MayCreate) return true;
  // The card root itself: the wallet's parent. Moving, renaming or deleting it
  // takes the wallet along; creating a missing `/explorink` is harmless. Even
  // next to an unmigrated `/trailink` (review round 5): the migration runs at
  // every boot before Wi-Fi can, and removes an EMPTY `/explorink` and retries
  // the move (CardRootMigration.cpp, the Refuse case). A non-empty one is the
  // residual T-2054 already carries -- PowerLog and friends create
  // `/explorink/...` on their own, with no Wi-Fi involved.
  if (count == 1) return ancestor == WebAncestor::Refuse;
  return componentMayBe(comp[1], compLen[1], "wallet");
}

inline bool webPathReachesWallet(const char* path, const WebAncestor ancestor = WebAncestor::Refuse) {
  return path == nullptr || webPathReachesWallet(path, std::strlen(path), ancestor);
}

}  // namespace wallet
