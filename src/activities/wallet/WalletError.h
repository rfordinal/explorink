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
  // An EWA1 asset on the card: written past this device's sealer, so there is no
  // key it opens under (WalletAsset.h, AssetSource). Its own error rather than
  // BadAsset because the remedy is different and the rider can act on it: the
  // file is not damaged, it has to be sent again over Bluetooth (T-2103).
  AssetNotSealed,
  // No heap for the whole-page check, not even its 512-byte floor. Its own
  // error so the panel says what happened -- it used to borrow NoFrameBuffer
  // and blame a framebuffer nobody had lent out (review, 2026-12-02).
  NoMemory,
};

// The manifest file itself is at fault -- absent, failed its tag or name, does
// not parse, or the card would not hand its bytes over -- as opposed to this
// board failing for its own reasons (locked, no heap). One predicate for both
// install decisions that depend on it: the root's `ERR missing <id>` and whether
// an existing same-name file may be replaced. Two lists drifted once and asked
// the phone for a file the device then refused to replace, every session
// (T-2124 firmware review, round 2).
inline bool manifestFileAtFault(const Error e) {
  return e == Error::ManifestPartMissing || e == Error::ManifestAuth || e == Error::ManifestUnreadable;
}

// The sweep may forget index.bak's files only when the backup's **own root**
// fails its tag: it protects nothing then. Anything else is not knowledge of what
// the backup reaches, and a later half-swap must still fall back to a whole list.
inline bool sweepMayDropBackup(const bool backupRootFailed, const Error e) {
  return backupRootFailed && e == Error::ManifestAuth;
}

}  // namespace wallet
