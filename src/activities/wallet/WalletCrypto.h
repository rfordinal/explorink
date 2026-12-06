#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "WalletAsset.h"

// Wallet crypto v1, the parts that are pure byte work.
//
// The contract is frozen and lives in the parent repo's `docs/wallet-format.md`,
// section 11. This header implements the half of it that needs no library: the
// CTR IV, the offset arithmetic a windowed read depends on, the encrypted
// manifest's envelope, and the unlock pattern. `WalletCryptoDevice.h` binds the
// primitives to mbedtls on the device; the host tests bind them to OpenSSL, and
// the arithmetic below is the same code on both sides -- which is the point,
// because the arithmetic is what a windowed read gets wrong.
//
// ## What is encrypted, and what that buys
//
//   assets    AES-256-CTR, key K; IV = a fresh 12-byte nonce per seal (EWA2,
//             since T-2114), or the header-derived forms on older EWA1 assets
//   manifest  AES-256-GCM, key K, fresh 12-byte nonce per write
//
// Card pulled out and read elsewhere: nothing readable. **Device in hand with a
// USB cable: readable** -- the wrapped key is in NVS, NVS is plaintext flash.
// See ../../../docs/wallet-crypto.md, "The threat boundary".

namespace wallet {

inline constexpr size_t kWalletKeyLen = 32;
inline constexpr size_t kAesBlockLen = 16;
inline constexpr size_t kAssetIvLen = 16;

// Exactly `outLen * 2` hex characters into `outLen` bytes, or false. Used for the
// key and the salt a provisioning command hands over: a short or mistyped hex
// string must be refused, never zero-padded into a key that half works.
inline bool hexToBytes(const char* hex, uint8_t* out, size_t outLen) {
  if (hex == nullptr || out == nullptr) return false;
  size_t i = 0;
  for (; hex[i] != '\0'; ++i) {
    if (i >= outLen * 2) return false;
    uint8_t nibble = 0;
    if (!hexNibble(hex[i], nibble)) return false;
    if ((i % 2) == 0) {
      out[i / 2] = static_cast<uint8_t>(nibble << 4);
    } else {
      out[i / 2] = static_cast<uint8_t>(out[i / 2] | nibble);
    }
  }
  return i == outLen * 2;
}

// ---------------------------------------------------------------------------
// Assets: AES-256-CTR
// ---------------------------------------------------------------------------

// IV = assetId raw bytes (8) || u32 version little endian || u32 zero.
//
// The trailing word is where the block counter lives. AES-CTR increments the
// whole 128-bit block, which is the same thing here: the largest asset is a page
// image of a few hundred thousand bytes, tens of thousands of blocks, nowhere
// near a carry out of that word.
inline bool buildAssetIv(const char* assetId, uint32_t version, uint8_t iv[kAssetIvLen]) {
  if (iv == nullptr || !isValidAssetId(assetId)) return false;
  std::memset(iv, 0, kAssetIvLen);
  for (size_t i = 0; i < 8; ++i) {
    uint8_t hi = 0;
    uint8_t lo = 0;
    if (!hexNibble(assetId[i * 2], hi) || !hexNibble(assetId[i * 2 + 1], lo)) return false;
    iv[i] = static_cast<uint8_t>((hi << 4) | lo);
  }
  iv[8] = static_cast<uint8_t>(version & 0xFF);
  iv[9] = static_cast<uint8_t>((version >> 8) & 0xFF);
  iv[10] = static_cast<uint8_t>((version >> 16) & 0xFF);
  iv[11] = static_cast<uint8_t>((version >> 24) & 0xFF);
  return true;
}

// IV = sha256(payload)[0:8] || u32 version little endian || u32 zero.
//
// **The content-derived form, flags bit 1 (`kFlagContentIv`).** Same shape as
// the assetId form above and the same trailing counter word; only the first
// eight bytes change, from "which asset is this" to "which bytes are these".
// It fixed the re-render case: an assetId repeats across a re-render, the
// payload's hash does not. **It does not hold when the party that writes the
// header is not the party that hashes the bytes**: a sender that copies another
// asset's prefix and version gets that asset's keystream over its own
// plaintext, because the device checked the prefix only after encrypting
// (T-2114, buildAssetIvFromNonce below). So it stays a read form, and a writer
// form only for a writer that hashes what it encrypts itself (the phone's
// store).
//
// Two assets with identical bytes do get identical ciphertext. That is not a new
// leak: the plaintext hash sits in the cleartext header either way.
inline bool buildAssetIvFromHash(const uint8_t* sha256Prefix, size_t prefixLen, uint32_t version,
                                 uint8_t iv[kAssetIvLen]) {
  if (iv == nullptr || sha256Prefix == nullptr || prefixLen < 8) return false;
  std::memset(iv, 0, kAssetIvLen);
  std::memcpy(iv, sha256Prefix, 8);
  iv[8] = static_cast<uint8_t>(version & 0xFF);
  iv[9] = static_cast<uint8_t>((version >> 8) & 0xFF);
  iv[10] = static_cast<uint8_t>((version >> 16) & 0xFF);
  iv[11] = static_cast<uint8_t>((version >> 24) & 0xFF);
  return true;
}

// IV = nonce (12) || u32 zero. **The sealed form, EWA2, flags bit 2.**
//
// The only IV form whose input the sender cannot choose. The two above are both
// built from header fields the sender writes -- the content form from a hash
// prefix that is verified only after every block is on the card -- so a sender
// that copies a victim asset's prefix and version gets the victim's keystream
// run over its own known bytes (T-2114). Here the device draws the nonce from
// its own RNG when it seals, writes it in the clear, and reads it back from
// nowhere else.
//
// 96 random bits: a collision between two assets under one key is a birthday
// bound at 2^48 seals, far past any card. The trailing word is the block
// counter, same as the other two forms.
inline bool buildAssetIvFromNonce(const uint8_t* nonce, size_t nonceLen, uint8_t iv[kAssetIvLen]) {
  if (iv == nullptr || nonce == nullptr || nonceLen != kAssetNonceLen) return false;
  std::memset(iv, 0, kAssetIvLen);
  std::memcpy(iv, nonce, kAssetNonceLen);
  return true;
}

// Picks the IV form the asset's own header asks for. Every call site goes
// through this rather than choosing for itself -- a call site that picked the
// wrong form would decrypt to noise, with no error anywhere. Takes the parsed
// header rather than loose fields, so a new form cannot be missed by a caller
// that forgot to pass one more argument.
inline bool buildAssetIvForAsset(const AssetHeader& header, const char* assetId, uint8_t iv[kAssetIvLen]) {
  if ((header.flags & kFlagNonceIv) != 0) return buildAssetIvFromNonce(header.nonce, sizeof(header.nonce), iv);
  if ((header.flags & kFlagContentIv) != 0) {
    return buildAssetIvFromHash(header.sha256Prefix, sizeof(header.sha256Prefix), header.version, iv);
  }
  return buildAssetIv(assetId, header.version, iv);
}

// Where a decrypt has to start to reach payload byte `offset`.
//
// **This is the property design B depends on.** A windowed read seeks to a row at
// an arbitrary byte offset inside the payload -- 480 of them per frame, none of
// them 16-aligned in general -- and every one has to be decryptable without
// touching the bytes before it. CTR gives that: start the counter at
// `offset / 16` and throw away `offset % 16` bytes of keystream. Anything chained
// would have forced a decrypt from byte zero per row.
struct CtrStart {
  uint32_t block = 0;
  uint8_t skip = 0;
};

inline CtrStart ctrStartForOffset(uint32_t offset) {
  CtrStart start;
  start.block = offset / kAesBlockLen;
  start.skip = static_cast<uint8_t>(offset % kAesBlockLen);
  return start;
}

// The IV advanced by `blocks` blocks, big-endian over all 128 bits -- what
// AES-CTR does to its counter block between blocks.
inline void advanceCounter(const uint8_t iv[kAssetIvLen], uint32_t blocks, uint8_t out[kAesBlockLen]) {
  std::memcpy(out, iv, kAesBlockLen);
  uint32_t carry = blocks;
  for (int i = static_cast<int>(kAesBlockLen) - 1; i >= 0 && carry != 0; --i) {
    const uint32_t sum = static_cast<uint32_t>(out[i]) + (carry & 0xFF);
    out[i] = static_cast<uint8_t>(sum & 0xFF);
    carry = (carry >> 8) + (sum >> 8);
  }
}

// Encrypts one AES block. The device binds this to mbedtls's ECB (hardware
// accelerated on the C3); the host tests bind it to OpenSSL. Deliberately a
// callback rather than two copies of the loop below: the loop is the part that
// gets an offset wrong, so it exists once and is host-tested once.
//
// **It answers, and a false is not ignorable.** On both chips the ESP-IDF AES
// driver is the DMA one, and on an allocation failure, an ISR init failure or any
// AES failure it zeroises the output block and returns -1 (framework-espidf
// 5.5.2, components/mbedtls/port/aes/dma/esp_aes_dma_core.c, the comment above
// esp_aes_process_dma). A zero keystream block XORed in is the plaintext left as
// it was: on the ingest path that is a document written to the card in the
// clear, under an `OK`, because both end-of-transfer checks are over the
// plaintext. Found by the T-2104 security review, 2026-11-28.
using BlockEncrypt = bool (*)(void* ctx, const uint8_t in[kAesBlockLen], uint8_t out[kAesBlockLen]);

// Defined at the end of this file; ctrXorInPlace() below wipes with it.
inline void secureWipe(void* data, size_t len);

// XORs `len` bytes at `data` with the keystream for payload offset `offset`.
// Symmetric: the same call encrypts and decrypts. **In place, always** -- the
// data is already in the framebuffer and a second 48 KB buffer would not fit
// (../../../docs/map-memory.md:57).
//
// False when a block failed to encrypt. `data` is then partly XORed and must be
// treated as nothing: the caller refuses the whole unit (walletCipher() ends the
// transfer, the read path reports a decrypt failure). The keystream and counter
// are wiped on every return, so no keystream this loop holds outlives the call.
// (What mbedtls or the ESP-IDF driver keep inside their own frames is theirs.)
// The wipe has no host test: it is of locals, and reading a returned frame is
// undefined behaviour. Read off the code.
inline bool ctrXorInPlace(BlockEncrypt encrypt, void* ctx, const uint8_t iv[kAssetIvLen], uint32_t offset,
                          uint8_t* data, size_t len) {
  // Nothing to do is success, whatever the pointer: an empty buffer's data() may
  // be null, and that must not read as a failed block.
  if (len == 0) return true;
  if (encrypt == nullptr || data == nullptr) return false;
  const CtrStart start = ctrStartForOffset(offset);
  uint8_t counter[kAesBlockLen];
  advanceCounter(iv, start.block, counter);

  uint8_t keystream[kAesBlockLen];
  size_t at = 0;
  size_t skip = start.skip;
  bool ok = true;
  while (at < len) {
    if (!encrypt(ctx, counter, keystream)) {
      ok = false;
      break;
    }
    for (size_t i = skip; i < kAesBlockLen && at < len; ++i) data[at++] ^= keystream[i];
    skip = 0;
    // Increment the counter block, big-endian, exactly as CTR does.
    for (int i = static_cast<int>(kAesBlockLen) - 1; i >= 0; --i) {
      if (++counter[i] != 0) break;
    }
  }
  secureWipe(keystream, sizeof(keystream));
  secureWipe(counter, sizeof(counter));
  return ok;
}

// ---------------------------------------------------------------------------
// Manifest v3: a root, list pages and chunks, each one GCM seal (T-2124)
// ---------------------------------------------------------------------------
//
// Parent repo docs/wallet-format.md, sections 8 and 11, is the contract. The old
// single-file EWM1 container is gone, readers included: the wallet was never
// published, so v3 is the only format (docs/tasks/T-2124.md, decision 1).

inline constexpr uint8_t kManifestMagic[4] = {'E', 'W', 'M', '3'};
inline constexpr size_t kGcmNonceLen = 12;
inline constexpr size_t kGcmTagLen = 16;
// magic(4) | kind(1) | flags(1) | nonce(12) | plaintextLen(4) | walletVersion(4)
inline constexpr size_t kManifestEnvelopeLen = 26;
// A list page's or chunk's id: sha256(plaintext)[0:8], 16 hex on the card.
inline constexpr size_t kManifestFileIdLen = 8;
// The same id as text: 16 hex characters and the terminator.
inline constexpr size_t kFileIdBufBytes = kManifestFileIdLen * 2 + 1;
// The associated data GCM authenticates without encrypting: the whole header,
// then the file id (zeros for the root).
inline constexpr size_t kManifestAadLen = kManifestEnvelopeLen + kManifestFileIdLen;

enum class ManifestKind : uint8_t { Root = 1, List = 2, Chunk = 3 };

inline constexpr const char* kWalletIndexPath = "/explorink/wallet/index.enc";
// The previous root. A FAT rename cannot replace an existing name, so an install
// is two renames, and a power cut between them leaves this as the only root on
// the card (WalletStore.cpp, rootPath()).
inline constexpr const char* kWalletIndexBakPath = "/explorink/wallet/index.bak";
inline constexpr const char* kWalletListDir = "/explorink/wallet/l";
inline constexpr const char* kWalletChunkDir = "/explorink/wallet/m";

// Every sealed manifest file -- root, list page, chunk -- is at most this many
// bytes on the card, on every board.
//
// **Why it is a cap at all.** GCM authenticates only once it has seen the whole
// ciphertext, and parsing unauthenticated JSON is the mistake this design exists
// to avoid, so each file is read whole into RAM before a byte of it is parsed.
// **Why 8 KB, and one number for every board.** A C3 with BLE up refused a
// manifest allocation between 20,480 and 22,528 B, and the AES driver takes its
// own memory on top (../../../docs/wallet-crypto.md, "The manifest has to fit in
// RAM"). A card moves between boards, so a file one board writes must open on
// the smallest one. v3 splits a wallet into files this size instead of capping
// the wallet: 50 grey photos are a 178 B root, 2 list pages and 25 chunks
// (parent repo docs/wallet-format.md, section 8, "Packing").
inline constexpr size_t kMaxSealedManifestFileBytes = 8u * 1024u;

// The largest plaintext this device may seal or open, derived from the cap above
// and never chosen beside it.
//
// **This is the whole size trap of T-2096, one level down.** mbedtls can stream a
// GCM seal, so a sealer written from the wire would accept a file of any size --
// and the same device then refuses to read anything above the cap. That is a
// wallet written successfully and never openable again. So every sealer buffers,
// bounds by this, and refuses before a byte is taken.
inline constexpr size_t kMaxManifestPlaintextBytes =
    kMaxSealedManifestFileBytes - kManifestEnvelopeLen - kGcmTagLen;  // 8,150

// Reads only the cleartext header of the card's root -- 26 bytes, no key, no
// decryption -- so it answers while the wallet is locked. A hint, never a trust
// anchor for anything destructive: the header is authenticated only when the
// root is opened with the key.
bool readCardWalletVersion(uint32_t& out);

struct ManifestEnvelope {
  bool valid = false;
  ManifestKind kind = ManifestKind::Root;
  uint8_t nonce[kGcmNonceLen] = {0};
  uint32_t plaintextLen = 0;
  // Root only; 0 on a list page or chunk. Readable without the key, covered by
  // the tag through the AAD.
  uint32_t walletVersion = 0;
  size_t ciphertextOffset = 0;
  size_t ciphertextLen = 0;
  size_t tagOffset = 0;
};

// Structural parse of a v3 header, refusing a file of any kind but `expected`.
//
// **The kind is what the reader expects, not what the file says.** The directory
// the file was opened from decides (`index`, `l/`, `m/`); a header naming another
// kind is refused here, and the AAD built below carries the expected kind too, so
// a list page copied into `m/` fails even before its tag is checked.
inline bool parseManifestEnvelope(const uint8_t* bytes, size_t fileLen, ManifestKind expected, ManifestEnvelope& out) {
  out = ManifestEnvelope{};
  if (bytes == nullptr) return false;
  if (fileLen < kManifestEnvelopeLen + kGcmTagLen) return false;
  if (fileLen > kMaxSealedManifestFileBytes) return false;
  if (std::memcmp(bytes, kManifestMagic, sizeof(kManifestMagic)) != 0) return false;
  if (bytes[4] != static_cast<uint8_t>(expected)) return false;
  // bytes[5] is flags; none is defined. The tag covers it, so an unknown bit is
  // not a reason to refuse a file that authenticates.
  out.kind = expected;
  std::memcpy(out.nonce, bytes + 6, kGcmNonceLen);
  out.plaintextLen = readLe32(bytes + 18);
  out.walletVersion = readLe32(bytes + 22);
  out.ciphertextOffset = kManifestEnvelopeLen;
  out.ciphertextLen = fileLen - kManifestEnvelopeLen - kGcmTagLen;
  out.tagOffset = kManifestEnvelopeLen + out.ciphertextLen;
  // The header's promise has to match the file's shape before anything is
  // decrypted -- a mismatch means the file is truncated or spliced.
  if (out.plaintextLen != out.ciphertextLen) return false;
  if (out.plaintextLen == 0) return false;
  if (expected != ManifestKind::Root && out.walletVersion != 0) return false;
  out.valid = true;
  return true;
}

// Builds a v3 header. The mirror of parseManifestEnvelope(), kept in this file so
// a field moved on one side is visibly not moved on the other. **The device is
// one of three writers** of this layout, with walletgen and the phone
// (parent repo docs/wallet-format.md, section 11).
//
// A zero-length or oversized plaintext is refused rather than sealed: the reader
// refuses to open either, so writing it would be writing a file this device
// cannot read -- the exact failure T-2096 exists to design against.
inline bool buildManifestEnvelope(ManifestKind kind, const uint8_t nonce[kGcmNonceLen], uint32_t plaintextLen,
                                  uint32_t walletVersion, uint8_t* out, size_t outLen) {
  if (nonce == nullptr || out == nullptr || outLen < kManifestEnvelopeLen) return false;
  if (plaintextLen == 0 || plaintextLen > kMaxManifestPlaintextBytes) return false;
  std::memcpy(out, kManifestMagic, sizeof(kManifestMagic));
  out[4] = static_cast<uint8_t>(kind);
  out[5] = 0;
  std::memcpy(out + 6, nonce, kGcmNonceLen);
  writeLe32(out + 18, plaintextLen);
  writeLe32(out + 22, kind == ManifestKind::Root ? walletVersion : 0);
  return true;
}

// The AAD for one file: its 26-byte header as it sits on the card, then the
// 8-byte id **from the file name** (null for the root, which has none). Built from
// the name the reader asked for, never from anything inside the file: a file
// renamed to another's name then fails its tag.
inline void buildManifestAad(const uint8_t header[kManifestEnvelopeLen], const uint8_t* fileId,
                             uint8_t out[kManifestAadLen]) {
  std::memcpy(out, header, kManifestEnvelopeLen);
  if (fileId != nullptr) {
    std::memcpy(out + kManifestEnvelopeLen, fileId, kManifestFileIdLen);
  } else {
    std::memset(out + kManifestEnvelopeLen, 0, kManifestFileIdLen);
  }
}

// The sealed size of a file of `plaintextLen` bytes: header, ciphertext (GCM is
// a stream cipher, so ciphertext length == plaintext length), tag.
inline constexpr size_t sealedManifestLen(const size_t plaintextLen) {
  return kManifestEnvelopeLen + plaintextLen + kGcmTagLen;
}

static_assert(sealedManifestLen(kMaxManifestPlaintextBytes) == kMaxSealedManifestFileBytes,
              "the plaintext budget is derived from the sealed cap, not chosen beside it");

// "0123abcd..." -> 8 bytes. False for anything that is not exactly 16 lowercase
// hex characters: the id is a file name and a hash, and both are lowercase.
inline bool parseManifestFileId(const char* hex, uint8_t out[kManifestFileIdLen]) {
  if (hex == nullptr) return false;
  for (size_t i = 0; i < kManifestFileIdLen * 2; ++i) {
    const char c = hex[i];
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
  }
  if (hex[kManifestFileIdLen * 2] != '\0') return false;
  for (size_t i = 0; i < kManifestFileIdLen; ++i) {
    auto nib = [](char c) -> uint8_t {
      return c <= '9' ? static_cast<uint8_t>(c - '0') : static_cast<uint8_t>(c - 'a' + 10);
    };
    out[i] = static_cast<uint8_t>((nib(hex[2 * i]) << 4) | nib(hex[2 * i + 1]));
  }
  return true;
}

// Card path of a list page or chunk: "/explorink/wallet/l/<id>.enc". False when
// the id is not a valid file id or the buffer is too small.
inline bool buildManifestFilePath(ManifestKind kind, const char* idHex, char* out, size_t outLen) {
  uint8_t raw[kManifestFileIdLen];
  if (kind == ManifestKind::Root || !parseManifestFileId(idHex, raw)) return false;
  const int n =
      snprintf(out, outLen, "%s/%s.enc", kind == ManifestKind::List ? kWalletListDir : kWalletChunkDir, idHex);
  return n > 0 && static_cast<size_t>(n) < outLen;
}

// ---------------------------------------------------------------------------
// The unlock pattern
// ---------------------------------------------------------------------------

// A path walked on the gate's 4x4 grid (`components/lock/PatternLock.h`), 8 to 12
// cells counting the start, encoded one character per cell: '0'..'9' then
// 'a'..'f'.
//
// **The encoded path IS the password.** `PatternLockActivity` hands its verifier
// exactly this string, so nothing translates between what a rider walks and what
// PBKDF2 hashes -- a translation step is a place for the two sides to disagree,
// and a disagreement here is an unopenable wallet.
//
// ## Why 8 to 12 and not the gate's own 4 to 8
//
// This replaced a 6-to-10-symbol directional PIN worth 12.0 to 20.0 bits. A
// pattern buys about 1.7 bits per point, so the gate's default floor of 4 points
// is 46 walks -- 5.5 bits -- and accepting it would have dropped the floor by
// six and a half bits while the docs still promised the old number. 8 to 12
// points is 7 to 11 presses, one more than the old PIN at each end, for 12.3 to
// 19.6 bits: the same strength for the same effort.
//
//   8 to 12 points, interior start   806,270 walks   19.6 bits
//
// Counted by `scripts/pattern_space.py`, not estimated.
//
// **The pattern is still not the strength**, exactly as the PIN was not. What
// makes the wrap hard to attack is the 32-byte device secret mixed into the KDF
// password, and what makes guessing impractical is the rate limiter below
// (../../../docs/wallet-crypto.md, "What the pattern is for").
inline constexpr size_t kPatternMinPoints = 8;
inline constexpr size_t kPatternMaxPoints = 12;
inline constexpr size_t kPatternBufBytes = kPatternMaxPoints + 1;

// The start cell a stored pattern was provisioned on. Kept next to the salt in
// NVS rather than derived, because the wrap is all the device stores and a wrap
// says nothing about the path that produced it. It is **not a secret**: the gate
// draws the cursor on it before the first press, so a shoulder has it anyway, and
// NVS is plaintext flash to anyone with a cable (../../../docs/wallet-crypto.md,
// "The threat boundary").
//
// It still has to be stored, because a gate opened on the wrong start cell is a
// permanent lockout: every path a rider can walk begins with that cell's
// character and the stored one begins with another.
inline constexpr uint8_t kPatternNoStart = 0xFF;

// Lower-case hex digit for a cell, matching `patternlock::Entry::encode()`.
inline bool patternCharIsLegal(const char c) {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

inline char patternCharFold(const char c) { return (c >= 'A' && c <= 'F') ? static_cast<char>(c - 'A' + 'a') : c; }

// Normalises a pattern string to lower-case hex of a legal length. False for
// anything else -- a pattern that is not exactly what was provisioned cannot
// unwrap the key anyway, and refusing it here gives a message instead of a failed
// attempt against the rate limiter.
//
// It checks the alphabet and the length and **not the geometry**: at unlock time
// the path came from the gate, which cannot produce an illegal step, and a
// host-side typo that happens to be legal hex is a wrong pattern rather than a
// malformed one. Provisioning is where geometry is checked, with
// `patternlock::isWellFormed()` against the start cell being stored -- that is
// the call that prevents an unopenable wallet, and it needs the start cell, which
// this function does not have.
inline bool normalisePattern(const char* text, char* out, size_t outLen, size_t& length) {
  length = 0;
  if (text == nullptr || out == nullptr || outLen < kPatternBufBytes) return false;
  size_t at = 0;
  for (; text[at] != '\0'; ++at) {
    if (at >= kPatternMaxPoints) return false;
    if (!patternCharIsLegal(text[at])) return false;
    out[at] = patternCharFold(text[at]);
  }
  out[at] = '\0';
  if (at < kPatternMinPoints) return false;
  length = at;
  return true;
}

// ---------------------------------------------------------------------------
// Rate limiting (brief section 44)
// ---------------------------------------------------------------------------

// After this many failures the wrap is locked until the device is provisioned
// again. There is no unlock-by-waiting past it: a pattern is 2^12 to 2^20
// guesses, so an attacker with unlimited tries wins, and the only defence that
// actually holds is a hard stop.
inline constexpr uint8_t kMaxUnlockFailures = 10;
// Failures below this cost nothing: a rider fat-fingering one press should not be
// punished.
inline constexpr uint8_t kFreeUnlockFailures = 3;

// How long the next attempt has to wait, in milliseconds. Doubles per failure
// past the free ones, capped so the screen never looks hung.
//
// **This is a UX defence, not a cryptographic one.** It slows a person at the
// device. It does nothing against somebody who dumps NVS over USB and attacks the
// wrap offline -- that case is out of scope and the doc says so.
inline uint32_t unlockFailureDelayMs(uint8_t failures) {
  if (failures <= kFreeUnlockFailures) return 0;
  const uint8_t over = static_cast<uint8_t>(failures - kFreeUnlockFailures);
  uint32_t delay = 1000;
  for (uint8_t i = 1; i < over && delay < 30000; ++i) delay *= 2;
  return delay > 30000 ? 30000 : delay;
}

inline bool isLockedOut(uint8_t failures) { return failures >= kMaxUnlockFailures; }

// The rate limiter's deadline, as arithmetic with the clock passed in.
//
// It lives here rather than inside `Session` because the part that was wrong was
// never the delay table -- that is a pure function and the host tests had it
// right from the start. What was wrong was **when the deadline is armed**, and
// that was unreachable from a host because it sat next to `millis()`. Pulling it
// out is the whole lesson of the 2026-11-26 X3 run: a tested table and an
// untested interaction add up to a wallet that locks its owner out for ever
// after four typos.
struct RetryGate {
  // 0 means no deadline. Wrap-safe against a 49-day `millis()` rollover through
  // the signed difference below.
  uint32_t retryAtMs = 0;
  // The failure count the deadline was armed for. 0xFF is "nothing armed yet",
  // which no live count reaches -- the hard stop is kMaxUnlockFailures.
  uint8_t armedForFailures = 0xFF;

  // Arms the delay `failures` has earned, **once per count**. A caller arms on
  // every unlock attempt so a reboot cannot skip a delay the persisted count
  // already earned; arming again for a count already armed would push the
  // deadline forward on an attempt that is itself being refused, and the wait
  // could then never be served.
  void arm(const uint8_t failures, const uint32_t nowMs) {
    if (armedForFailures == failures) return;
    armedForFailures = failures;
    const uint32_t delay = unlockFailureDelayMs(failures);
    retryAtMs = delay > 0 ? nowMs + delay : 0;
  }

  uint32_t waitMs(const uint32_t nowMs) const {
    if (retryAtMs == 0) return 0;
    const int32_t left = static_cast<int32_t>(retryAtMs - nowMs);
    return left > 0 ? static_cast<uint32_t>(left) : 0;
  }
};

// What one unlock attempt did. Shared by the gate screen and by
// CMD:WALLETUNLOCK, because they run the same attempt through the same code
// (KeyStore::tryUnlock).
enum class UnlockResult : uint8_t {
  Ok = 0,
  NotProvisioned,  // no wrap in NVS: provision first
  Malformed,       // not 8..12 hex cells, so not spent against the limiter
  Waiting,         // the rate limiter's delay has not run out
  LockedOut,       // ten failures: the wrap is refused until re-provisioning
  BadPattern,      // the unwrap did not authenticate
};

// A stable one-word token per outcome, for the serial reply and the log. Stable on
// purpose: a host script greps these, so they are part of the command's contract
// and renaming one breaks a caller.
//
// Two were renamed once, with the gate: `malformed_pin` and `wrong_pin` became
// `malformed_pattern` and `wrong_pattern` when the directional PIN was replaced,
// because the command's argument changed in the same pass and a token naming a
// PIN that no longer exists is worse than a break nobody can have shipped
// against. `CMD:WALLETUNLOCK` is `env:default` only (`ENABLE_WALLET_TEST_CMDS`
// in platformio.ini), so these tokens have never reached a release image and the
// only callers are this tree's own scripts. The wider flag, `ENABLE_WALLET`,
// was in `base` until 2026-12-06, so the wallet SCREENS did reach release
// images; it is dev-env only since then. The narrower flag is still the one that
// makes this rename free.
inline const char* unlockResultName(UnlockResult result) {
  switch (result) {
    case UnlockResult::Ok:
      return "ok";
    case UnlockResult::NotProvisioned:
      return "not_provisioned";
    case UnlockResult::Malformed:
      return "malformed_pattern";
    case UnlockResult::Waiting:
      return "rate_limited";
    case UnlockResult::LockedOut:
      return "locked_out";
    case UnlockResult::BadPattern:
      return "wrong_pattern";
  }
  return "?";
}

// ---------------------------------------------------------------------------
// The wrapped key, as it sits in NVS
// ---------------------------------------------------------------------------

// nonce(12) | ciphertext(32) | tag(16). AES-256-GCM over K under the KEK, which
// is PBKDF2-HMAC-SHA256(pattern bytes || deviceSecret, salt, iters). K itself never
// touches the card and never touches NVS unwrapped.
inline constexpr size_t kWrappedKeyLen = kGcmNonceLen + kWalletKeyLen + kGcmTagLen;
inline constexpr size_t kDeviceSecretLen = 32;
inline constexpr size_t kPbkdf2SaltLen = 16;
inline constexpr size_t kKekPasswordBufBytes = kPatternMaxPoints + kDeviceSecretLen;

// What an enrollment on the device provisions with.
//
// Not a guess and not the format doc's 50,000 placeholder: it is the count every
// measurement in `../../../docs/wallet-crypto.md` was taken against -- **903 ms
// on the C3** (X3, `env:default`, 2026-11-26) and **1,047 ms on the S3** (X4 Pro
// and T5 S3 Pro, 2026-11-23). It is also `tools/walletgen.py`'s own default, so
// a wallet made on the device and one made on the laptop cost the same unlock.
//
// Changing it changes nothing about an existing wallet: the count is stored
// beside the wrap it was used for, and an unwrap reads it back
// (`WalletKeyStore.cpp`, `kKeyIters`). It only decides what the *next*
// enrollment costs.
inline constexpr uint32_t kProvisionIterations = 18000u;

// The most PBKDF2 iterations a serial command will run in one go.
//
// mbedtls's PBKDF2 is one blocking call and the serial commands run on the main
// loop, where the task watchdog panics after 5 s (`sdkconfig.defaults`,
// `CONFIG_ESP_TASK_WDT_TIMEOUT_S=5`). 200,000 is well inside that at any rate that
// makes the format doc's 50,000 placeholder plausible, and the number anybody is
// looking for is the largest count under **1 s** -- so this cap cannot get in the
// way of the measurement it exists to make safe.
inline constexpr uint32_t kMaxProvisionIterations = 200000u;

// The KDF's password: the encoded pattern then the device secret, in that order
// and with nothing between them.
//
// The pattern bytes are the gate's own encoding, lower-case, start cell included
// -- the same string `patternlock::Entry::encode()` produces. **The start cell is
// part of the password even though it is stored in the clear**, which costs
// nothing: an attacker who can read `pstart` out of plaintext NVS can also read
// the salt and the wrap, so the only question is whether a second implementation
// agrees about the bytes. Including it keeps that answer short.
//
// Separate from the derivation itself so the concatenation -- the part a second
// implementation gets wrong, and the part the laptop's `provision.json` describes
// in prose ("pattern bytes || deviceSecret") -- is host-testable. The PBKDF2 call
// over it is mbedtls on the device and OpenSSL in the tests.
inline bool buildKekPassword(const char* pattern, size_t patternLen, const uint8_t* secret, size_t secretLen,
                             uint8_t* out, size_t outLen, size_t& length) {
  length = 0;
  if (pattern == nullptr || secret == nullptr || out == nullptr) return false;
  if (patternLen < kPatternMinPoints || patternLen > kPatternMaxPoints) return false;
  if (secretLen != kDeviceSecretLen) return false;
  if (outLen < patternLen + secretLen) return false;
  std::memcpy(out, pattern, patternLen);
  std::memcpy(out + patternLen, secret, secretLen);
  length = patternLen + secretLen;
  return true;
}

// Overwrites a buffer and stops the compiler removing the write. `memset` on a
// buffer that is about to die is a dead store and a release build is entitled to
// drop it, which is exactly how a key stays in RAM after a "zeroize".
inline void secureWipe(void* data, size_t len) {
  volatile uint8_t* p = static_cast<volatile uint8_t*>(data);
  while (len-- > 0) *p++ = 0;
}

}  // namespace wallet
