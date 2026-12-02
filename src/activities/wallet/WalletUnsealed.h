#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "WalletAsset.h"

// What the card holds that this device will not draw, said back to the phone
// (T-2124, half (a), 2026-12-02).
//
// ## Why the device has to say it
//
// The phone sends an asset only when this board's ledger lacks it as
// (id, sha256). The ledger is written on the device's own `OK`, and nothing
// ever takes an asset back out of it: the root's `ERR missing <id>` drops list
// pages and chunks only. So once a file on the card stops being what the device
// sealed -- the phone's own `EWA1` written past the sealer over Wi-Fi (the X3,
// 2026-12-01), a card in a reader, an older firmware -- the phone believes it is
// delivered for ever and the panel says "Not sealed here. Send it again" for
// ever. The device is the authority on its own card; this is how it says so.
//
// ## Where the answer rides: the root's own `OK`
//
// The phone sends the root at the start of every Bluetooth session and the
// device already answers it with `OK <bytes> <crc32>`. The answer grows a tail
// when, and only when, the card holds something to resend:
//
//     OK <bytes> <crc32hex> unsealed <32 hex>
//
// The 32 hex digits are a 128-bin filter, not a list of ids. A sealed status
// line holds 63 characters (SyncChannel.h, kMaxStatusLineLen) and one asset id
// is 16, so a list fits three ids at most and the case this exists for is a
// whole wallet. A filter fits in one line whatever the card holds, needs no
// second round trip and no state between frames.
//
// **Bin = the asset id's first byte, low 7 bits.** The first byte is also the
// shard directory (WalletAsset.h, buildAssetPathIn), and ids are hashes, so the
// bins fill evenly. Bin `b` is bit `b & 7` of byte `b >> 3`, bytes written in
// order as two lowercase hex digits each.
//
// The phone drops its confirmation of every asset whose bin is set, and sends
// those again in the same session (the root goes before the assets). A bin set
// for one bad file also catches the good files that share it: those are sent
// again once, sealed again, and the next session's filter no longer has the bin.
// That is the price of fitting in a line, and it converges.
//
// ## Orphans must not set a bin
//
// An `EWA1` file that no document names any more -- left by a deleted document,
// never swept, because the sweep covers list pages and chunks only -- would set
// its bin in every session, and the phone would resend the good assets sharing
// it for ever. So an unsealed file counts only when a chunk on the card names
// it. After an install's sweep, `m/` holds exactly the chunks the live root and
// its backup reach (WalletManifestInstall.h), so "a chunk on the card names it"
// is "a document in the list uses it".
//
// Pure: no Storage, no Arduino. WalletStore.cpp walks the card and feeds this;
// the host suite feeds it directly.
namespace wallet {

// Bins in the filter. 16 bytes, 32 hex digits.
inline constexpr size_t kUnsealedBins = 128;
inline constexpr size_t kUnsealedFilterBytes = kUnsealedBins / 8;

// Unsealed files remembered by id for the reachability check. Above this the
// rest set their bin straight away, orphans included: a card that has more than
// 64 bad files is resending most of its wallet anyway. 64 x 8 B on the heap.
inline constexpr size_t kUnsealedTracked = 64;

inline int hexNibble(const char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

// 16 hex characters into 8 bytes. False for anything isValidAssetId refuses.
inline bool parseAssetIdRaw(const char* idHex, uint8_t out[kAssetIdLen / 2]) {
  if (!isValidAssetId(idHex)) return false;
  for (size_t i = 0; i < kAssetIdLen / 2; ++i) {
    out[i] = static_cast<uint8_t>((hexNibble(idHex[2 * i]) << 4) | hexNibble(idHex[2 * i + 1]));
  }
  return true;
}

// The bin an asset id falls in, or -1 for an id that is not one. The phone
// computes the same number from the same id (WalletSyncQueue.unsealedBin).
inline int unsealedBin(const char* idHex) {
  uint8_t raw[kAssetIdLen / 2];
  if (!parseAssetIdRaw(idHex, raw)) return -1;
  return raw[0] & 0x7F;
}

// THE question, asked of one `<id>.dat` on the card: does the phone have to
// send this file again? Yes when the device would not draw it -- not sealed by
// this device (assetMayRestOnCard, the card rule T-2103 made) -- and yes when it
// is not an asset at all: a header that does not read is a file cut short or
// overwritten with something else, and no reader draws that either.
// `headLen` 0 means the header bytes could not be read.
inline bool cardAssetNeedsResend(const uint8_t* head, const size_t headLen) {
  AssetHeader header;
  if (!parseAssetHeader(head, headLen, header)) return true;
  return !assetMayRestOnCard(header);
}

struct UnsealedFilter {
  uint8_t bits[kUnsealedFilterBytes] = {};

  void set(const int bin) {
    if (bin < 0 || static_cast<size_t>(bin) >= kUnsealedBins) return;
    bits[bin >> 3] = static_cast<uint8_t>(bits[bin >> 3] | (1u << (bin & 7)));
  }
  bool test(const int bin) const {
    if (bin < 0 || static_cast<size_t>(bin) >= kUnsealedBins) return false;
    return (bits[bin >> 3] & (1u << (bin & 7))) != 0;
  }
  bool any() const {
    for (const uint8_t b : bits) {
      if (b != 0) return true;
    }
    return false;
  }
};

// One pass over the card: every file the scan found that needs resending, then
// every asset id the chunks name, then the filter.
struct UnsealedScan {
  uint8_t ids[kUnsealedTracked][kAssetIdLen / 2] = {};
  bool named[kUnsealedTracked] = {};
  uint16_t tracked = 0;
  // Every `.dat` the scan looked at, and how many of them need resending
  // (tracked or not). For the log line that measures the cost.
  uint16_t filesSeen = 0;
  uint16_t needResend = 0;
  // Bins set without the reachability check: files past kUnsealedTracked.
  UnsealedFilter overflow;
  // The chunk walk did not finish, so "no chunk names it" is not known. Every
  // tracked file then counts: a resend too many beats a document refused for
  // ever.
  bool walkIncomplete = false;

  // A file the scan found that needs resending (cardAssetNeedsResend).
  void addNeedsResend(const char* idHex) {
    uint8_t raw[kAssetIdLen / 2];
    if (!parseAssetIdRaw(idHex, raw)) return;
    if (needResend < 0xFFFF) ++needResend;
    if (tracked < kUnsealedTracked) {
      std::memcpy(ids[tracked], raw, sizeof(raw));
      named[tracked] = false;
      ++tracked;
      return;
    }
    overflow.set(raw[0] & 0x7F);
  }

  // A chunk names `idHex`. Linear: at most 64 tracked ids, and the walk runs at
  // all only when the scan found one.
  void noteNamed(const char* idHex) {
    if (tracked == 0) return;
    uint8_t raw[kAssetIdLen / 2];
    if (!parseAssetIdRaw(idHex, raw)) return;
    for (uint16_t i = 0; i < tracked; ++i) {
      if (std::memcmp(ids[i], raw, sizeof(raw)) == 0) named[i] = true;
    }
  }

  UnsealedFilter filter() const {
    UnsealedFilter out = overflow;
    for (uint16_t i = 0; i < tracked; ++i) {
      if (named[i] || walkIncomplete) out.set(ids[i][0] & 0x7F);
    }
    return out;
  }
};

// The tail the root's `OK` carries: " unsealed " and 32 hex digits, or nothing
// when no bin is set -- so a clean card answers exactly what it answered before,
// and a phone that predates this reads the line it always read
// (the app's TransferFrames.parseStatus takes the first two fields only).
// Returns the characters written, 0 when there is nothing to say or no room.
inline size_t formatUnsealedTail(const UnsealedFilter& filter, char* out, const size_t cap) {
  if (out == nullptr || cap == 0) return 0;
  out[0] = '\0';
  if (!filter.any()) return 0;
  static constexpr char kPrefix[] = " unsealed ";
  static constexpr char kHex[] = "0123456789abcdef";
  const size_t need = sizeof(kPrefix) - 1 + kUnsealedFilterBytes * 2;
  if (cap < need + 1) return 0;
  std::memcpy(out, kPrefix, sizeof(kPrefix) - 1);
  size_t at = sizeof(kPrefix) - 1;
  for (const uint8_t b : filter.bits) {
    out[at++] = kHex[b >> 4];
    out[at++] = kHex[b & 0x0F];
  }
  out[at] = '\0';
  return at;
}

}  // namespace wallet
