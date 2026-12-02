#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "WalletAsset.h"
#include "WalletCrypto.h"
#include "WalletError.h"
#include "WalletSha256.h"

// Does this asset's whole payload decrypt to the plaintext its header names?
//
// The page readers ask this once per open, before any window reaches the panel
// (WalletStore.h, verifyPagePayload, has the why: an X3 drew a wallet of noise
// because nothing asked). Pulled out of the device glue so the host suite
// drives the same loop with an in-memory file and OpenSSL's CTR -- the device
// binds it to HalFile and mbedtls and nothing else changes.
//
// The 8-byte prefix is not a MAC: someone who can rewrite the card can rewrite
// it too. What it catches is the case that matters here -- bytes this device
// cannot open, whether a wrong key or damage -- which would otherwise draw as
// static that reads like a dead panel.

namespace wallet {

// Decrypts `len` bytes in place, `offset` bytes into the payload. Error::None,
// or the reason it could not (Locked when the key went away between chunks).
using PayloadDecryptFn = Error (*)(void* ctx, const uint8_t iv[kAssetIvLen], uint32_t offset, uint8_t* data,
                                   size_t len);

// Called after every chunk, so the caller can hand the CPU back. A 1:1 grey page
// is up to three 585 KB planes, several seconds of card, AES and SHA at the
// 352 kB/s an X4 Pro measured -- longer than the 5 s task watchdog, and on a C3
// the loop task shares its only core with the idle task the watchdog watches
// (review, 2026-12-02). Null for the host.
using PayloadYieldFn = void (*)(void* ctx);

// `File` needs seekSet(uint32_t) -> bool and read(void*, size_t) -> int, which
// is HalFile's shape. The scratch is the caller's, so the device decides how
// much heap this costs; it is wiped before return because it held plaintext.
//
// Returns Error::None when the hash matches, AssetDecrypt when it does not,
// ShortRead when the file ends before `rawLen`, NoMemory with no scratch, or
// whatever `decrypt` said.
template <typename File>
Error checkPayloadAgainstHeader(File& file, const AssetHeader& header, const bool encrypted,
                                const uint8_t iv[kAssetIvLen], uint8_t* scratch, const size_t scratchLen,
                                const PayloadDecryptFn decrypt, void* const decryptCtx,
                                const PayloadYieldFn yield = nullptr, void* const yieldCtx = nullptr) {
  if (scratch == nullptr || scratchLen == 0) return Error::NoMemory;
  if (encrypted && decrypt == nullptr) return Error::AssetDecrypt;
  if (!file.seekSet(static_cast<uint32_t>(header.payloadOffset()))) return Error::ShortRead;
  Sha256 sha;
  Error result = Error::None;
  for (uint32_t done = 0; done < header.rawLen;) {
    const size_t want = std::min<size_t>(scratchLen, header.rawLen - done);
    if (file.read(scratch, want) != static_cast<int>(want)) {
      result = Error::ShortRead;
      break;
    }
    if (encrypted) {
      result = decrypt(decryptCtx, iv, done, scratch, want);
      if (result != Error::None) break;
    }
    sha.update(scratch, want);
    done += static_cast<uint32_t>(want);
    if (yield != nullptr) yield(yieldCtx);
  }
  secureWipe(scratch, scratchLen);
  if (result != Error::None) return result;
  uint8_t digest[kSha256Bytes];
  sha.finish(digest);
  return std::memcmp(digest, header.sha256Prefix, kSha256PrefixBytes) == 0 ? Error::None : Error::AssetDecrypt;
}

}  // namespace wallet
