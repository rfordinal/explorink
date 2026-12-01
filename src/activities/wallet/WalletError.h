#pragma once

#include <cstdint>

namespace wallet {

// Every way reading the wallet off the card can fail. Its own header so the pure
// manifest reader (WalletManifestReader.h) and the card glue (WalletStore.h)
// share one list without the reader pulling in Storage.
enum class Error : uint8_t {
  None = 0,
  NoManifest,           // no index.enc and no index.bak on the card
  ManifestUnreadable,   // opened and authenticated, but the JSON did not parse
  OldFormat,            // a pre-v3 manifest.enc / manifest.json, which no reader opens any more
  ManifestPartMissing,  // the root names a list page or chunk the card does not hold
  ManifestVersion,      // formatVersion this firmware does not know
  PanelMismatch,        // built for another panel, and the manifest says so
  NoItems,              // parsed fine, carries nothing
  NoAsset,              // the manifest names an assetId with no file behind it
  BadAsset,             // wrong magic, wrong bit depth, header short
  AssetEncrypted,       // flags bit 0 set -- a later phase's job
  AssetWrongSize,       // rawLen is not this panel's framebuffer
  ShortRead,            // the payload ended early
  NoFrameBuffer,        // the framebuffer is lent out
  NotInManifest,        // no such item / page / tile
  Locked,               // the tree is encrypted and no key is held: unlock first
  ManifestTooBig,       // a manifest file above the 8 KB cap, or no heap for it
  ManifestAuth,         // the GCM tag did not verify: wrong key, or an altered file
  AssetDecrypt,         // the payload did not decrypt to its plaintext
  NoCodes,              // the item carries no machine-readable codes
  CodeNotACode,         // the manifest called it a code, the header disagrees
  CodeHashMismatch,     // the payload does not hash to what the manifest promised
  CodeUnmarked,         // unverified, and the marker had nowhere to go
};

}  // namespace wallet
