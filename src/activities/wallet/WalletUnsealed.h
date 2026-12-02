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
// That is the price of fitting in a line, and it converges -- as long as only
// files the wallet uses can set a bin, which is the next rule.
//
// ## Only files a document names are looked at
//
// Assets are never swept (the sweep covers list pages and chunks), so a card
// keeps the `EWA1` files of every document deleted since. Measured on the X3,
// 2026-12-02: 295 `.dat` on the card, 267 of them unsealed, all but two of them
// left by an earlier 50-document wallet. A first version scanned the directory,
// let those set bins, and the phone resent good assets sharing them -- in every
// session, for ever, because nothing ever removes an orphan.
//
// So the walk goes the other way: every chunk in `m/` is read, and only an
// asset id a chunk names is opened. After an install's sweep, `m/` holds what
// the live root and its backup reach (WalletManifestInstall.h), so "a chunk
// names it" is "a document in the list uses it". An orphan is never opened.
//
// A named file that is **absent** sets no bin. The deferred 1:1 level is named
// and, by design, often never sent: a bin set for it would drop the good assets
// sharing that bin in every session.
//
// Pure: no Storage, no Arduino. WalletStore.cpp walks the card and feeds this;
// the host suite feeds it directly.
namespace wallet {

// Bins in the filter. 16 bytes, 32 hex digits.
inline constexpr size_t kUnsealedBins = 128;
inline constexpr size_t kUnsealedFilterBytes = kUnsealedBins / 8;

inline int hexNibble(const char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

// The bin an asset id falls in, or -1 for an id that is not one. The phone
// computes the same number from the same id (WalletSyncQueue.unsealedBin).
inline int unsealedBin(const char* idHex) {
  if (!isValidAssetId(idHex)) return -1;
  return ((hexNibble(idHex[0]) << 4) | hexNibble(idHex[1])) & 0x7F;
}

// THE question, asked of one named `<id>.dat` on the card: does the phone have
// to send this file again? Yes when the device would not draw it -- not sealed
// by this device (assetMayRestOnCard, the card rule T-2103 made) -- and yes when
// it is not an asset at all: a header that does not read is a file cut short or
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

// One id a chunk names, and what the card holds under it. `present` false: no
// file by that name (sets no bin, see above). Otherwise `head`/`headLen` are its
// header bytes, `headLen` 0 when they could not be read. True when it set a bin.
inline bool noteNamedAsset(UnsealedFilter& filter, const char* idHex, const bool present, const uint8_t* head,
                           const size_t headLen) {
  if (!present) return false;
  const int bin = unsealedBin(idHex);
  if (bin < 0) return false;
  if (!cardAssetNeedsResend(head, headLen)) return false;
  filter.set(bin);
  return true;
}

// The filter one walk built, and the counts for the log line that measures it.
struct UnsealedScan {
  UnsealedFilter filter;
  uint16_t chunks = 0;
  uint32_t named = 0;
  uint32_t opened = 0;
  uint32_t needResend = 0;
  // A chunk did not read (no heap under BLE, the wallet locked mid-walk). The
  // ids it names were not looked at; the next root asks again.
  bool walkIncomplete = false;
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
