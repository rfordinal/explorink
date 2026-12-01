#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>

#include "WalletAssetIngest.h"
#include "WalletCrypto.h"

// Sealing the **list of documents** on the device, as it arrives (T-2096), one
// manifest v3 file at a time: the root, a list page or a chunk (T-2124).
//
// The last piece of the wallet that was still built with a key the phone holds.
// A board makes its own K now (T-2094) and seals every asset that arrives
// (T-2095); this is the manifest's half of the same move. The phone sends
// plaintext JSON, one manifest v3 file at a time, and the device seals each into
// the `EWM3` envelope and installs it (WalletManifestInstall.h).
//
// **The device never authors the JSON.** It encrypts a blob it was handed, and
// the one number it reads out of that blob -- `walletVersion` -- it reads with
// the parser the read path already uses. Authoring would hand the device the
// manifest format and a second buffer, on a device whose every manifest file
// caps at 8 KB (../../../docs/wallet-crypto.md, "The manifest has to
// fit in RAM", and parent repo docs/wallet-provisioning.md, "Four things to
// specify", point 1).
//
// ## Why this one is buffered, when an asset is streamed
//
// AssetIngest encrypts each chunk where it lands and never holds the file.
// This one holds all of it, and the difference is not GCM versus CTR -- mbedtls
// streams GCM perfectly well (`mbedtls_gcm_update()`, pinned ESP-IDF
// 5.5.2.260206). It is that **the read path cannot stream.** GCM authenticates
// only once it has seen everything, so `feedEncryptedManifestAt()` loads the
// whole file into RAM and refuses anything above kMaxSealedManifestFileBytes.
//
// A streamed seal would therefore accept a manifest this same device can never
// open again: written successfully, confirmed to the phone, and unreadable for
// ever after. That is the worst failure this ladder can produce, so the size is
// refused **at `begin`** -- the frame carries `totalLen`, so the refusal costs
// no bytes on the wire -- and the bound is the read path's own constant rather
// than a second number next to it (WalletCrypto.h, kMaxManifestPlaintextBytes).
//
// ## What the CRC in the reply means
//
// The same weaker thing it means for an asset: the card holds ciphertext, so
// the number answered to the phone is the CRC of the **plaintext as it
// arrived**, not of the file on the card. "These bytes arrived whole and were
// written", not "the card holds these bytes" (WalletAssetIngest.h, and
// firmware docs/wallet-crypto.md).
//
// ## Header-only and callback-bound, same as the asset sealer
//
// The buffering, the envelope and the ordering of the end-of-transfer checks are
// arithmetic, and arithmetic can be host-tested. The device binds the seal to
// mbedtls, the RNG to the hardware and the inspection to ManifestParser; the
// host test binds them to OpenSSL and the same parser. Two independent
// primitives, one contract.

namespace wallet {

enum class ManifestIngestStatus : uint8_t {
  Ok = 0,       // bytes consumed, more expected
  Complete,     // sealed, and the sealed bytes are ready to be written
  TooBig,       // over the cap the read path enforces -- refused at begin
  NoBuffer,     // the caller's buffer is missing or too small for the seal
  NotWired,     // a callback the sealer cannot work without was not supplied
  NoMemory,     // the board could not allocate what the check needed
  BadLength,    // a declared length that cannot be a manifest
  NotJson,      // the body is not a wallet manifest this firmware can read
  IdMismatch,   // a list page or chunk whose bytes do not hash to the name it was sent under
  CrcMismatch,  // the bytes received are not the bytes the sender declared
  Overrun,      // more bytes than declared
  SealFailed,   // the GCM primitive refused
  NotActive,    // fed without a begin()
};

// A short reason for the wire, so the phone's log says which gate shut. Same
// convention as ingestStatusReason(): stable strings, because a host script
// greps them.
inline const char* manifestIngestReason(ManifestIngestStatus status) {
  switch (status) {
    case ManifestIngestStatus::Ok:
    case ManifestIngestStatus::Complete:
      return "ok";
    case ManifestIngestStatus::TooBig:
      return "manifest too big";
    case ManifestIngestStatus::NoBuffer:
      return "oom";
    case ManifestIngestStatus::NotWired:
      // Not "oom": a phone told to retry an out-of-memory condition will, and
      // no amount of retrying fixes a caller that forgot a callback.
      return "sealer not wired";
    case ManifestIngestStatus::NoMemory:
      return "oom";
    case ManifestIngestStatus::BadLength:
      return "manifest length";
    case ManifestIngestStatus::NotJson:
      return "not a manifest";
    case ManifestIngestStatus::IdMismatch:
      // A body sealed under a name it does not hash to would authenticate and
      // then fail every read, and every later sync would skip the name as
      // already present -- one bad chunk, bad for ever (T-2124 review, B2).
      return "id mismatch";
    case ManifestIngestStatus::CrcMismatch:
      return "crc mismatch";
    case ManifestIngestStatus::Overrun:
      return "overrun";
    case ManifestIngestStatus::SealFailed:
      return "seal failed";
    case ManifestIngestStatus::NotActive:
      return "no transfer";
  }
  return "not a manifest";
}

// Reads the arrived JSON well enough to answer two questions: is this a wallet
// manifest at all, and which `walletVersion` does it carry. The device binds
// this to a heap-allocated ManifestParser -- the same class the read path uses,
// so "is it a manifest" is answered by the code that will later have to open it
// rather than by a second opinion.
//
// False means the body is not a manifest this firmware can read, and nothing is
// sealed. `walletVersion` 0 means the manifest does not state one; see
// ManifestEnvelope::walletVersion for what that costs (a resend, never a wrong
// sync).
// `outOfMemory` separates "this board could not run the check" from "this body
// is not a manifest". They used to share one answer, and the one they shared
// was the permanent one: a phone told `ERR not a manifest` stops, and the
// likely failure here is a transient heap condition on a C3 that is already
// holding the whole manifest. The mirror of the mistake NotWired exists to
// avoid. Review, 2026-11-27.
//
// `kind` says which v3 file this is meant to be, so the check is the one its
// reader will apply: a root must say formatVersion 3, a list page or chunk must
// parse as one.
using ManifestInspect = bool (*)(void* ctx, ManifestKind kind, const char* json, size_t len, uint32_t& walletVersion,
                                 bool& outOfMemory);

// RandomFill (WalletAssetIngest.h) gives a fresh 12-byte nonce per write.
// **Fresh is the whole requirement**: one key over two different plaintexts
// with one nonce breaks GCM outright, and this device writes the manifest again
// on every sync.

// AES-256-GCM over the buffer in place, tag out. The device binds this to
// gcmEncryptInPlace(); the host test binds it to OpenSSL.
//
// `aad` is the header plus the file id (WalletCrypto.h, buildManifestAad): the
// same bytes the reader rebuilds from the name it opens.
using ManifestSeal = bool (*)(void* ctx, const uint8_t nonce[kGcmNonceLen], const uint8_t* aad, size_t aadLen,
                              uint8_t* data, size_t len, uint8_t tag[kGcmTagLen]);

// Buffers one arriving manifest, checks it, and seals it in one shot.
//
// One instance per transfer. It owns the buffer it was handed, so the wipe in
// its destructor can never run against memory somebody else already freed --
// the buffer holds every document title in the wallet.
class ManifestIngest {
 public:
  struct Callbacks {
    Crc32Update crc32 = nullptr;
    ManifestInspect inspect = nullptr;
    void* inspectCtx = nullptr;
    RandomFill random = nullptr;
    void* randomCtx = nullptr;
    ManifestSeal seal = nullptr;
    void* sealCtx = nullptr;
  };

  // `kind` and `fileId` come from the path the phone sent it under (null id for
  // the root); `totalLen` is the plaintext JSON the sender declared;
  // `declaredCrc` its CRC-32. `buffer` must hold sealedManifestLen(totalLen) and
  // is taken over.
  //
  // Returns the refusal rather than a bool, because every one of these has to
  // reach the phone as its own `ERR <reason>` -- "it would not start" is the
  // answer that sends somebody reading firmware logs.
  ManifestIngestStatus begin(ManifestKind kind, const uint8_t* fileId, uint32_t totalLen, uint32_t declaredCrc,
                             std::unique_ptr<uint8_t[]> buffer, size_t bufferLen, const Callbacks& cb) {
    // First, before any way out: a refused begin that left `active_` set would
    // let a caller that ignored the answer feed the next transfer into this
    // one's buffer. Same rule, same reason as AssetIngest::begin().
    active_ = false;
    sealedLen_ = 0;
    walletVersion_ = 0;
    // A previous run's state, before any way out: `openingChecked_` left true
    // would skip the `{` refusal for this transfer, and a buffer left behind
    // would keep the previous manifest's titles in RAM past the point the
    // caller believes it dropped them. Unreachable today (the receiver
    // allocates a fresh object per transfer) and one line to keep it so.
    openingChecked_ = false;
    scanAt_ = 0;
    if (buffer_) {
      secureWipe(buffer_.get(), bufferLen_);
      buffer_.reset();
    }
    bufferLen_ = 0;
    if (cb.crc32 == nullptr || cb.inspect == nullptr || cb.random == nullptr || cb.seal == nullptr) {
      return ManifestIngestStatus::NotWired;
    }
    if (totalLen == 0) return ManifestIngestStatus::BadLength;
    if (kind != ManifestKind::Root && fileId == nullptr) return ManifestIngestStatus::BadLength;
    if (totalLen > kMaxManifestPlaintextBytes) return ManifestIngestStatus::TooBig;
    const size_t want = sealedManifestLen(totalLen);
    if (!buffer || bufferLen < want) return ManifestIngestStatus::NoBuffer;

    buffer_ = std::move(buffer);
    bufferLen_ = bufferLen;
    cb_ = cb;
    kind_ = kind;
    if (fileId != nullptr) {
      std::memcpy(fileId_, fileId, kManifestFileIdLen);
    } else {
      std::memset(fileId_, 0, kManifestFileIdLen);
    }
    total_ = totalLen;
    declaredCrc_ = declaredCrc;
    received_ = 0;
    crc_ = 0;
    active_ = true;
    return ManifestIngestStatus::Ok;
  }

  // One arriving chunk, in order. Returns Complete on the chunk carrying the
  // last declared byte, and only after the CRC matched, the body inspected as a
  // manifest and the seal succeeded -- the caller writes the card on Complete,
  // so nothing that could still fail may be left past it.
  ManifestIngestStatus feed(const uint8_t* data, size_t len) {
    if (!active_) return ManifestIngestStatus::NotActive;
    if (data == nullptr) return endWith(ManifestIngestStatus::NotActive);
    if (len == 0) return ManifestIngestStatus::Ok;
    if (static_cast<uint64_t>(received_) + len > total_) return endWith(ManifestIngestStatus::Overrun);

    crc_ = cb_.crc32(crc_, data, len);
    std::memcpy(plaintext() + received_, data, len);
    received_ += static_cast<uint32_t>(len);

    // The cheapest refusal there is, taken as early as it can be: a manifest is
    // a JSON object, so the first non-blank byte is '{'. A sender pushing
    // something else -- a tile, an image, a truncated file -- is stopped on its
    // first chunk instead of after it has sent 30 KB that the inspection at the
    // end would reject anyway.
    if (!openingChecked_) {
      // `scanAt_` rather than restarting at 0: a body that is blank for a long
      // way would otherwise be rescanned from the front on every chunk, which
      // at a 20-byte MTU is quadratic in the blank prefix. Each byte is looked
      // at once (review, 2026-11-27).
      for (; scanAt_ < received_; ++scanAt_) {
        const char c = static_cast<char>(plaintext()[scanAt_]);
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        openingChecked_ = true;
        if (c != '{') return endWith(ManifestIngestStatus::NotJson);
        break;
      }
      // All blanks so far: say nothing yet, the next chunk decides. A file that
      // is blank to its end fails the inspection below.
    }

    if (received_ < total_) return ManifestIngestStatus::Ok;
    return endWith(finish());
  }

  // The sealed file: envelope, ciphertext, tag, contiguous and in that order.
  // Valid only after Complete.
  const uint8_t* sealed() const { return sealedLen_ > 0 ? buffer_.get() : nullptr; }
  size_t sealedLen() const { return sealedLen_; }
  // What the manifest said about itself, for the log and the doc. 0 means it
  // said nothing.
  uint32_t walletVersion() const { return walletVersion_; }
  // The CRC-32 of the plaintext, which is the number the sender is waiting for.
  uint32_t plaintextCrc() const { return crc_; }
  bool active() const { return active_; }

  // Ends the transfer and drops the document plaintext. **Only ever called by
  // whoever owns the buffer**, which after takeBuffer() is nobody: the two
  // tasks agree on that through the handover, not through timing.
  void reset() {
    active_ = false;
    sealedLen_ = 0;
    received_ = 0;
    scanAt_ = 0;
    openingChecked_ = false;
    if (buffer_) secureWipe(buffer_.get(), bufferLen_);
  }

  // Hands the buffer to the caller, and nobody else can get it afterwards.
  //
  // **Two tasks race for this buffer and the handover is how they are kept
  // apart.** The host task gives the buffer back part-way through the install
  // (the verification reads the same file off the card into a buffer of its
  // own, and holding both is what an X3 ran out of memory on); the activity
  // task can be inside MapTransferReceiver::abandon() at the same instant,
  // trying to wipe the document titles out of it. Whoever calls this first
  // gets the memory, the other gets an empty hand -- so the buffer is wiped
  // exactly once and freed exactly once, with no window in which one task
  // writes through a pointer the other has freed.
  //
  // **The caller does the wiping**, outside whatever lock it serialises this
  // call with: a wipe is up to 8 KB and has no business inside a critical
  // section. See MapTransferReceiver, `takeManifestBuffer()`.
  //
  // The earlier version of this freed here and let both tasks wipe, which was
  // the use-after-free this whole arrangement exists to remove (review,
  // 2026-11-27).
  std::unique_ptr<uint8_t[]> takeBuffer(size_t& length) {
    length = bufferLen_;
    bufferLen_ = 0;
    active_ = false;
    sealedLen_ = 0;
    received_ = 0;
    scanAt_ = 0;
    openingChecked_ = false;
    return std::move(buffer_);
  }

  // A transfer killed mid-stream -- Back pressed, link dropped -- never reaches
  // a terminal feed(), so this is the only wipe it gets.
  ~ManifestIngest() { reset(); }

 private:
  uint8_t* plaintext() { return buffer_.get() + kManifestEnvelopeLen; }

  // Everything that has to be true before the card is touched, in the order
  // that matters.
  ManifestIngestStatus finish() {
    // The bytes the sender declared, first: inspecting or sealing a corrupt
    // body wastes the work and could seal half a document list.
    if (crc_ != declaredCrc_) return ManifestIngestStatus::CrcMismatch;

    // A list page or chunk must hash to the name it came under, checked before
    // it is sealed under that name. The reader checks the same thing after
    // every decrypt; checking only there would let a mis-sent body sit on the
    // card authenticated and unreadable, skipped by every later sync as already
    // present (T-2124 review, B2).
    if (kind_ != ManifestKind::Root) {
      Sha256 hash;
      hash.update(plaintext(), total_);
      uint8_t digest[kSha256Bytes];
      hash.finish(digest);
      const bool same = std::memcmp(digest, fileId_, kManifestFileIdLen) == 0;
      secureWipe(digest, sizeof(digest));
      if (!same) return ManifestIngestStatus::IdMismatch;
    }

    // Then: is it a manifest? Asked with the read path's own parser, so a body
    // that seals here is a body that opens later.
    uint32_t version = 0;
    bool inspectOom = false;
    if (!cb_.inspect(cb_.inspectCtx, kind_, reinterpret_cast<const char*>(plaintext()), total_, version, inspectOom)) {
      return inspectOom ? ManifestIngestStatus::NoMemory : ManifestIngestStatus::NotJson;
    }
    walletVersion_ = kind_ == ManifestKind::Root ? version : 0;

    // Fresh nonce, into the envelope and into the seal from the same bytes --
    // written once and read twice, rather than generated twice.
    uint8_t nonce[kGcmNonceLen] = {0};
    cb_.random(cb_.randomCtx, nonce, sizeof(nonce));
    if (!buildManifestEnvelope(kind_, nonce, total_, walletVersion_, buffer_.get(), bufferLen_)) {
      return ManifestIngestStatus::SealFailed;
    }
    uint8_t aad[kManifestAadLen];
    buildManifestAad(buffer_.get(), kind_ == ManifestKind::Root ? nullptr : fileId_, aad);
    // In place: the plaintext becomes the ciphertext between the envelope and
    // the tag, so the file is one buffer and one write.
    if (!cb_.seal(cb_.sealCtx, nonce, aad, sizeof(aad), plaintext(), total_,
                  buffer_.get() + kManifestEnvelopeLen + total_)) {
      return ManifestIngestStatus::SealFailed;
    }
    sealedLen_ = sealedManifestLen(total_);
    return ManifestIngestStatus::Complete;
  }

  // Every exit but "more bytes please" goes through here -- including Complete,
  // where `active_` must drop but the sealed bytes must survive for the caller
  // to write.
  ManifestIngestStatus endWith(ManifestIngestStatus status) {
    if (status == ManifestIngestStatus::Complete) {
      active_ = false;
      openingChecked_ = false;
      scanAt_ = 0;
      return status;
    }
    reset();
    return status;
  }

  Callbacks cb_;
  ManifestKind kind_ = ManifestKind::Root;
  uint8_t fileId_[kManifestFileIdLen] = {0};
  std::unique_ptr<uint8_t[]> buffer_;
  size_t bufferLen_ = 0;
  size_t sealedLen_ = 0;
  uint32_t total_ = 0;
  uint32_t declaredCrc_ = 0;
  uint32_t received_ = 0;
  uint32_t crc_ = 0;
  uint32_t walletVersion_ = 0;
  // How far the opening-brace scan has looked. Reset with everything else.
  uint32_t scanAt_ = 0;
  bool openingChecked_ = false;
  bool active_ = false;
};

}  // namespace wallet
