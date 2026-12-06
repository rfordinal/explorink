#pragma once

#include <cstddef>
#include <cstdint>

#include "WalletCrypto.h"
#include "WalletManifestParser.h"

// Putting freshly sealed manifest v3 files on the card, without ever leaving the
// wallet without a list (T-2096, reshaped by T-2124).
//
// WalletStore is read-only by construction and stays that way -- this is the
// one place in the wallet that writes, renames or deletes manifest files, so the
// rule "the card is the only offline copy" has exactly one file to be checked
// against.
//
// ## A list page or chunk
//
//   1. its name already on the card and that file opens: done. The name is a
//      hash of the content, so the bytes are already there.
//   2. write `<name>.part`, verify it with the read path (tag, name, parse)
//   3. remove an existing `<name>` that did not open, rename the part into place
//
// Nothing live depends on a list page or chunk until a root names it, so none of
// this can break the list on screen.
//
// ## The root -- the commit point
//
//   1. write    `index.enc.part`             -- nothing live is touched yet
//   2. verify   that root **and every list page and chunk it reaches**, with the
//               read path itself. One missing or unreadable file refuses the
//               install with `ERR missing <id>`: the phone's ledger of what the
//               card holds is per wallet, not per board, and is wrong after a
//               sync to another board, a grey toggle or a refused root (T-2124
//               review, B1). The device is the authority on its own card.
//   3. delete   an existing `index.bak` -- FAT will not rename onto a name
//   3b. rename  `index.enc` -> `index.bak`
//   4. rename   `index.enc.part` -> `index.enc`
//   5. sweep    `l/` and `m/`: delete every file neither `index.enc` nor
//               `index.bak` reaches, and every stray `.part`
//   6. delete   pre-v3 `manifest.enc`, `manifest.bak`, `manifest.json`
//
// **Steps 3 and 4 are two renames because FAT has no atomic replace.** A power
// cut between them leaves `index.bak` and no `index.enc`, and the read path
// falls back to the backup (WalletStore.cpp, rootPath()). The sweep keeps the
// backup's files for exactly that.
//
// **The sweep never runs on a partial picture.** It needs the complete set of
// files both roots reach. Any failure to read the live root's tree -- a key
// dropped, an allocation refused under BLE -- aborts it and deletes nothing:
// "could not read" must never mean "reaches nothing". Only a backup that fails
// its tag may drop out of the keep set (T-2124 review by Fable, B1).
namespace wallet {

enum class ManifestInstallStatus : uint8_t {
  Ok = 0,
  WriteFailed,  // the card refused the bytes, or took fewer than offered
  Unreadable,   // the written file did not open: card, or a sealer bug
  NoMemory,     // it sealed and wrote, and this board had no heap to read it back
  Locked,       // the wallet locked between the seal and the read-back
  SwapFailed,   // a rename the card refused -- the previous list is still live
  Missing,      // the root reaches a list page or chunk the card does not hold
};

const char* manifestInstallReason(ManifestInstallStatus status);

// Writes one sealed file and puts it into place, following the steps above for
// its kind. `idHex` is null for the root. For a root refused as Missing,
// `missingId` names the file the phone has to send again.
ManifestInstallStatus installSealedManifestFile(ManifestKind kind, const char* idHex, const uint8_t* sealed, size_t len,
                                                char missingId[kFileIdBufBytes]);

}  // namespace wallet
