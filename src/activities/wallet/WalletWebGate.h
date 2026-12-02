#pragma once

#include <cstddef>
#include <cstring>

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
//     `~` short name -- `EXPLOR~1`, or whatever number the card's history gave
//     it. `wallet` fits 8.3 and gets no `~` alias, but a `~` in that position
//     is refused too: it costs nothing legitimate and is one less thing to be
//     right about.
//
// So the rule is deliberately wider than the wallet: a `~` in either of the
// first two components, under anything that could be `/explorink`, is refused.
// Nothing this device writes or reads uses such a name.
//
// It also refuses the wallet's **ancestors** -- `/` and `/explorink` -- because
// a MOVE, DELETE or rename of a parent acts on the wallet without naming it.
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

inline bool componentEqualFold(const char* part, size_t len, const char* name) {
  const size_t nameLen = std::strlen(name);
  if (len != nameLen) return false;
  for (size_t i = 0; i < len; ++i) {
    char a = part[i];
    char b = name[i];
    if (a >= 'a' && a <= 'z') a = static_cast<char>(a - 'a' + 'A');
    if (b >= 'a' && b <= 'z') b = static_cast<char>(b - 'a' + 'A');
    if (a != b) return false;
  }
  return true;
}

inline bool componentHasTilde(const char* part, size_t len) { return std::memchr(part, '~', len) != nullptr; }

// True when a Wi-Fi write to `path` must be refused: it is the wallet
// directory, anything under it, an ancestor of it, or a spelling this function
// cannot prove is none of those. An absolute path, as the web server hands it
// to Storage; a missing leading '/' is read the same way.
inline bool webPathReachesWallet(const char* path, size_t len) {
  if (path == nullptr) return true;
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
  const bool rootMayBeExplorink =
      componentEqualFold(comp[0], compLen[0], "explorink") || componentHasTilde(comp[0], compLen[0]);
  if (!rootMayBeExplorink) return false;
  // `/explorink` itself: the wallet's parent.
  if (count == 1) return true;
  return componentEqualFold(comp[1], compLen[1], "wallet") || componentHasTilde(comp[1], compLen[1]);
}

inline bool webPathReachesWallet(const char* path) {
  return path == nullptr || webPathReachesWallet(path, std::strlen(path));
}

}  // namespace wallet
