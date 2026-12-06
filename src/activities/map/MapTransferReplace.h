#pragma once

#include <cstdint>

// Putting a finished `.part` in place of the file it replaces, without ever
// leaving the card with neither (T-2113 item 2). Pulled out of
// MapTransferReceiver.cpp so the host can make a rename fail on purpose
// (test/map_transfer/MapTransferReplaceTest.cpp); a board cannot be asked to.
//
// **Why three steps and not two.** SdFat's rename fails onto an existing name,
// so the old file has to get out of the way first. Until T-2113 it got out of
// the way by being deleted: `remove(final)` then `rename(part, final)`. A rename
// that failed after the remove lost the previous good document for good -- for
// a wallet asset, a passport page the rider had and now does not, answered with
// `ERR rename failed`.
//
// Now the old file is renamed aside, the new one is renamed into place, and only
// then is the aside deleted. A failed second rename puts the aside back. The
// same shape the sealed manifest install already had
// (WalletManifestInstall.cpp, `finishManifestInstall()`), minus its read path's
// fallback to the backup: an asset or a tile has no reader that looks for an
// aside, so the aside lives only for the length of these calls.
//
// **What it still cannot close.** A power cut between the two renames leaves the
// old file under the aside name and nothing under the real one. The document is
// not lost -- its bytes are on the card under `<final>.old` -- but nothing reads
// it there until the next push of the same path, which puts it back first (step
// 0 below). Before T-2113 the same cut, in the same window, left nothing at all.
//
// **Step 0 settles an aside left from before.** Two cases, and they must not be
// treated alike:
// - **No live file, an aside**: the cut above. The aside is the only copy of the
//   previous document, so it is renamed back to its own name first, and the swap
//   then runs as for any replace -- a step 2 that fails restores it again. An
//   earlier version deleted it here, which brought back the delete-first loss
//   for exactly this card: a re-push after the cut whose rename then failed left
//   nothing for that path (review, 2026-11-29).
// - **A live file and an aside**: a step-3 delete that failed last time. The
//   live file is the newer one, so the aside is stale and is deleted.
// A sender can also have pushed a file whose name happens to end in `.old`
// (relPathIsSafe() does not refuse it, and a `.part` name is not refused
// either); a later push of the shorter name renames or deletes it as above.
// Outside the wallet that is a sender's file handled by the same sender;
// inside it, only `<id>.dat` and the manifest are accepted at all.
namespace transferreplace {

// The suffix of the aside. Four characters, shorter than ".part", so every path
// buffer already sized for the `.part` name holds it
// (MapTransferReceiver.cpp asserts that size).
inline constexpr const char* kAsideSuffix = ".old";

enum class Outcome : uint8_t {
  // The new file is in place; the old one, if any, is gone.
  Replaced,
  // The new file is in place, but the aside could not be deleted. Not a failed
  // transfer: the next replace of this path deletes it (step 0).
  ReplacedAsideLeft,
  // An aside left from before could not be settled (put back or deleted), or the
  // live file could not be moved aside. Nothing was lost: every file that was
  // on the card is still there under the name it had.
  AsideFailed,
  // The new file could not be renamed into place; the old one is back under its
  // own name. The card is as it was before the transfer.
  RenameFailedRestored,
  // The new file could not be renamed into place AND the old one could not be
  // put back. Its bytes survive under the aside name; nothing reads them there.
  // The one outcome that changes what the rider sees, and it needs two failed
  // renames in a row.
  RenameFailedStranded,
};

// True when the new file is in place.
inline bool landed(const Outcome o) { return o == Outcome::Replaced || o == Outcome::ReplacedAsideLeft; }

// `Fs` is anything with `exists(path)`, `remove(path)` and `rename(from, to)`
// returning bool, which is HalStorage's shape. A template, not a virtual
// interface, so the device pays for no vtable and the host test hands in a fake
// card whose rename fails when told to.
template <class Fs>
Outcome replaceWithPart(Fs& fs, const char* partPath, const char* finalPath, const char* asidePath) {
  // Step 0.
  if (fs.exists(asidePath)) {
    if (fs.exists(finalPath)) {
      if (!fs.remove(asidePath)) return Outcome::AsideFailed;
    } else if (!fs.rename(asidePath, finalPath)) {
      return Outcome::AsideFailed;
    }
  }

  // Step 1. A first push of this path has nothing to move.
  const bool hadOld = fs.exists(finalPath);
  if (hadOld && !fs.rename(finalPath, asidePath)) return Outcome::AsideFailed;

  // Step 2.
  if (!fs.rename(partPath, finalPath)) {
    if (!hadOld) return Outcome::RenameFailedRestored;  // nothing was moved, nothing to restore
    return fs.rename(asidePath, finalPath) ? Outcome::RenameFailedRestored : Outcome::RenameFailedStranded;
  }

  // Step 3.
  if (hadOld && !fs.remove(asidePath)) return Outcome::ReplacedAsideLeft;
  return Outcome::Replaced;
}

// The status word the phone gets for a failure, same spelling as before T-2113
// so no sender has to learn a new one. `replace failed` is the old file not
// getting out of the way; `rename failed` is the new one not getting in.
inline const char* failureReason(const Outcome o) {
  switch (o) {
    case Outcome::AsideFailed:
      return "replace failed";
    case Outcome::RenameFailedRestored:
    case Outcome::RenameFailedStranded:
      return "rename failed";
    case Outcome::Replaced:
    case Outcome::ReplacedAsideLeft:
      break;
  }
  return nullptr;
}

}  // namespace transferreplace
