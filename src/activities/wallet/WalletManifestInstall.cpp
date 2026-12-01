#include "WalletManifestInstall.h"

#include <HalStorage.h>
#include <Logging.h>
#include <Memory.h>

#include <cstdio>
#include <cstring>

#include "WalletCryptoDevice.h"
#include "WalletStore.h"

namespace wallet {

namespace {

constexpr const char* kLogTag = "WALLETMAN";

// Written in bites rather than one call so a short write names where it stopped.
constexpr size_t kWriteChunk = 1024;

constexpr const char* kIndexPartPath = "/explorink/wallet/index.enc.part";

bool writeFile(const char* path, const uint8_t* sealed, const size_t len) {
  HalFile file;
  if (!Storage.openFileForWrite(kLogTag, path, file)) {
    LOG_ERR(kLogTag, "cannot open %s for write", path);
    return false;
  }
  for (size_t at = 0; at < len;) {
    const size_t take = (len - at) < kWriteChunk ? (len - at) : kWriteChunk;
    if (file.write(sealed + at, take) != take) {
      LOG_ERR(kLogTag, "short write at %u of %u to %s", static_cast<unsigned>(at), static_cast<unsigned>(len), path);
      file.close();
      return false;
    }
    at += take;
  }
  file.close();
  return true;
}

ManifestInstallStatus statusFor(const Error error) {
  if (error == Error::ManifestTooBig) return ManifestInstallStatus::NoMemory;
  if (error == Error::Locked || !Session::instance().hasKey()) return ManifestInstallStatus::Locked;
  return ManifestInstallStatus::Unreadable;
}

ManifestInstallStatus installPart(const ManifestKind kind, const char* idHex, const uint8_t* sealed, const size_t len) {
  char finalPath[64];
  if (!buildManifestFilePath(kind, idHex, finalPath, sizeof(finalPath))) return ManifestInstallStatus::WriteFailed;
  Error error = Error::None;
  // Content-addressed: a name that is already on the card and opens holds
  // these very bytes, so there is nothing to write. A name that does not open
  // is replaced, never trusted -- "skip if present" alone would keep a bad
  // chunk bad for ever (T-2124 review, B2).
  if (Storage.exists(finalPath)) {
    if (verifySealedFileAt(finalPath, kind, idHex, error)) return ManifestInstallStatus::Ok;
    // Replaced only when the file itself is bad. A check that failed for this
    // board's sake -- no heap under BLE, the wallet locked -- says nothing about
    // the file, and replacing it means a remove before a rename: a power cut
    // between them leaves the live root reaching nothing (T-2124 firmware
    // review, MINOR 3).
    if (error != Error::ManifestAuth && error != Error::ManifestUnreadable) return statusFor(error);
  }
  Storage.mkdir(kind == ManifestKind::List ? kWalletListDir : kWalletChunkDir);
  char partPath[72];
  snprintf(partPath, sizeof(partPath), "%s.part", finalPath);
  if (!writeFile(partPath, sealed, len)) {
    Storage.remove(partPath);
    return ManifestInstallStatus::WriteFailed;
  }
  if (!verifySealedFileAt(partPath, kind, idHex, error)) {
    LOG_ERR(kLogTag, "%s did not open after sealing (error %u)", partPath, static_cast<unsigned>(error));
    Storage.remove(partPath);
    return statusFor(error);
  }
  if (Storage.exists(finalPath) && !Storage.remove(finalPath)) {
    LOG_ERR(kLogTag, "cannot remove the unreadable %s", finalPath);
    Storage.remove(partPath);
    return ManifestInstallStatus::SwapFailed;
  }
  if (!Storage.rename(partPath, finalPath)) {
    LOG_ERR(kLogTag, "cannot rename %s into place", partPath);
    Storage.remove(partPath);
    return ManifestInstallStatus::SwapFailed;
  }
  return ManifestInstallStatus::Ok;
}

// One directory entry of l/ or m/, and whether a root reaches it.
struct SweepEntry {
  uint8_t id[kManifestFileIdLen];
  bool isList;
  bool keep;
};

struct SweepSet {
  SweepEntry* entries = nullptr;
  size_t count = 0;
};

void markReachable(void* ctx, const ManifestKind kind, const char* idHex, uint32_t) {
  auto* set = static_cast<SweepSet*>(ctx);
  uint8_t raw[kManifestFileIdLen];
  if (!parseManifestFileId(idHex, raw)) return;
  const bool isList = kind == ManifestKind::List;
  for (size_t i = 0; i < set->count; ++i) {
    SweepEntry& e = set->entries[i];
    if (e.isList == isList && std::memcmp(e.id, raw, sizeof(raw)) == 0) e.keep = true;
  }
}

// Counts the `<16 hex>.enc` names in a directory, or lists them into `out`.
size_t scanDir(const char* dir, const bool isList, SweepEntry* out, const size_t cap) {
  HalFile root;
  if (!Storage.openFileForRead(kLogTag, dir, root) || !root.isDirectory()) return 0;
  size_t n = 0;
  char name[40] = {0};
  for (auto entry = root.openNextFile(); entry; entry = root.openNextFile()) {
    if (entry.isDirectory() || !entry.getName(name, sizeof(name))) continue;
    if (std::strlen(name) != kManifestFileIdLen * 2 + 4 || std::strcmp(name + kManifestFileIdLen * 2, ".enc") != 0) {
      continue;
    }
    char idHex[kFileIdBufBytes];
    std::memcpy(idHex, name, kManifestFileIdLen * 2);
    idHex[kManifestFileIdLen * 2] = '\0';
    uint8_t raw[kManifestFileIdLen];
    if (!parseManifestFileId(idHex, raw)) continue;
    if (out != nullptr && n < cap) {
      std::memcpy(out[n].id, raw, sizeof(raw));
      out[n].isList = isList;
      out[n].keep = false;
    }
    ++n;
  }
  return n;
}

// Every `.part` left in a directory: an install cut short, never read by
// anything, and never the file an install in progress is writing (this runs
// after the install's own part has been renamed into place).
void removeParts(const char* dir) {
  HalFile root;
  if (!Storage.openFileForRead(kLogTag, dir, root) || !root.isDirectory()) return;
  char name[40] = {0};
  char path[80];
  // Collected one at a time and removed after the iterator moves on: deleting
  // under an open directory iterator is not something to lean on on FAT.
  for (;;) {
    bool found = false;
    root.rewindDirectory();
    for (auto entry = root.openNextFile(); entry; entry = root.openNextFile()) {
      if (entry.isDirectory() || !entry.getName(name, sizeof(name))) continue;
      const size_t len = std::strlen(name);
      if (len > 5 && std::strcmp(name + len - 5, ".part") == 0) {
        snprintf(path, sizeof(path), "%s/%s", dir, name);
        found = true;
        break;
      }
    }
    if (!found) return;
    if (!Storage.remove(path)) return;
  }
}

void sweep() {
  removeParts(kWalletListDir);
  removeParts(kWalletChunkDir);

  const size_t lists = scanDir(kWalletListDir, true, nullptr, 0);
  const size_t chunks = scanDir(kWalletChunkDir, false, nullptr, 0);
  const size_t total = lists + chunks;
  if (total == 0) return;
  // About 10 B a file: fifty grey photos are 27 files. Freed before return.
  auto entries = makeUniqueNoThrow<SweepEntry[]>(total);
  if (!entries) {
    LOG_ERR(kLogTag, "sweep skipped: no memory for %u names", static_cast<unsigned>(total));
    return;
  }
  SweepSet set;
  set.entries = entries.get();
  set.count = scanDir(kWalletListDir, true, entries.get(), total);
  if (set.count > total) set.count = total;
  set.count += scanDir(kWalletChunkDir, false, entries.get() + set.count, total - set.count);
  if (set.count > total) set.count = total;

  // The live root must be read completely, or nothing is deleted.
  Error error = Error::None;
  if (!forEachReachableAt(kWalletIndexPath, RefSink{&set, markReachable}, error)) {
    LOG_ERR(kLogTag, "sweep skipped: the live list did not read whole (error %u)", static_cast<unsigned>(error));
    return;
  }
  // The backup too, so it stays whole for the half-swap it exists for. A backup
  // that fails its tag protects nothing and may drop out; any other failure is
  // not knowledge of what it reaches, so the sweep stops.
  bool bakRootFailed = false;
  if (Storage.exists(kWalletIndexBakPath) &&
      !forEachReachableAt(kWalletIndexBakPath, RefSink{&set, markReachable}, error, &bakRootFailed)) {
    // Only a backup whose own root fails its tag protects nothing and may drop
    // out. A file further down its tree that fails, or a read that fails, is
    // not knowledge of what it reaches: the sweep stops and deletes nothing, so
    // a later half-swap still falls back to a whole list (T-2124 firmware review,
    // MINOR 4).
    if (!(bakRootFailed && error == Error::ManifestAuth)) {
      LOG_ERR(kLogTag, "sweep skipped: the backup list did not read whole (error %u)", static_cast<unsigned>(error));
      return;
    }
    LOG_ERR(kLogTag, "index.bak fails its tag; its files are not kept");
  }

  unsigned removed = 0;
  char idHex[kFileIdBufBytes];
  char path[64];
  for (size_t i = 0; i < set.count; ++i) {
    const SweepEntry& e = set.entries[i];
    if (e.keep) continue;
    for (size_t b = 0; b < kManifestFileIdLen; ++b) snprintf(idHex + 2 * b, 3, "%02x", e.id[b]);
    if (!buildManifestFilePath(e.isList ? ManifestKind::List : ManifestKind::Chunk, idHex, path, sizeof(path))) {
      continue;
    }
    if (Storage.remove(path)) ++removed;
  }
  // No log line here: this runs on the NimBLE host task at its deepest, and a
  // formatted log line (a 256 B buffer plus newlib's printf) was the deepest thing
  // on a C3's host stack (T-2124 stack review). `removed` is kept for a debugger.
  (void)removed;
}

ManifestInstallStatus installRoot(const uint8_t* sealed, const size_t len, char missingId[kFileIdBufBytes]) {
  if (!writeFile(kIndexPartPath, sealed, len)) {
    Storage.remove(kIndexPartPath);
    return ManifestInstallStatus::WriteFailed;
  }
  Error error = Error::None;
  if (!verifyTreeAt(kIndexPartPath, missingId, error)) {
    Storage.remove(kIndexPartPath);
    // Absent or unreadable alike: the phone resends that file either way, and
    // installPart() replaces a same-name file that does not verify. Without this
    // a chunk that rotted on the card answered `manifest unreadable` for ever and
    // the phone, which believes it delivered it, never sent it again (T-2124
    // firmware review, MAJOR 1). A board-side failure -- locked, no heap -- keeps
    // its own answer.
    const bool fileAtFault = error == Error::ManifestPartMissing || error == Error::ManifestAuth ||
                             error == Error::ManifestUnreadable || error == Error::ShortRead;
    if (fileAtFault && missingId[0] != '\0') {
      LOG_ERR(kLogTag, "the new list reaches %s, which the card does not hold readable -- keeping the old list",
              missingId);
      return ManifestInstallStatus::Missing;
    }
    LOG_ERR(kLogTag, "the new list did not open (error %u) -- keeping the old list", static_cast<unsigned>(error));
    missingId[0] = '\0';
    return statusFor(error);
  }

  if (Storage.exists(kWalletIndexPath)) {
    if (Storage.exists(kWalletIndexBakPath) && !Storage.remove(kWalletIndexBakPath)) {
      LOG_ERR(kLogTag, "cannot remove the old %s", kWalletIndexBakPath);
      Storage.remove(kIndexPartPath);
      return ManifestInstallStatus::SwapFailed;
    }
    if (!Storage.rename(kWalletIndexPath, kWalletIndexBakPath)) {
      LOG_ERR(kLogTag, "cannot move the live list aside");
      Storage.remove(kIndexPartPath);
      return ManifestInstallStatus::SwapFailed;
    }
  }
  if (!Storage.rename(kIndexPartPath, kWalletIndexPath)) {
    LOG_ERR(kLogTag, "cannot rename the new list into place -- the card is on the backup list");
    Storage.remove(kIndexPartPath);
    return ManifestInstallStatus::SwapFailed;
  }

  sweep();
  // The margin this install leaves is measured by WalletSyncLink::probeHostStack,
  // after the frame returns, so it costs this path nothing. A log line here was
  // itself the deepest thing on the C3's host stack (T-2124 stack review).
  // Pre-v3 files, which nothing reads any more. Their documents' assets stay:
  // orphan assets are out of this task (docs/tasks/T-2124.md).
  for (const char* old :
       {"/explorink/wallet/manifest.enc", "/explorink/wallet/manifest.bak", "/explorink/wallet/manifest.json"}) {
    if (Storage.exists(old) && !Storage.remove(old)) LOG_ERR(kLogTag, "the old %s is still on the card", old);
  }
  return ManifestInstallStatus::Ok;
}

}  // namespace

const char* manifestInstallReason(const ManifestInstallStatus status) {
  switch (status) {
    case ManifestInstallStatus::Ok:
      return "ok";
    case ManifestInstallStatus::WriteFailed:
      return "write failed";
    case ManifestInstallStatus::Unreadable:
      return "manifest unreadable";
    case ManifestInstallStatus::Locked:
      return "wallet locked";
    case ManifestInstallStatus::NoMemory:
      return "oom";
    case ManifestInstallStatus::SwapFailed:
      return "swap failed";
    case ManifestInstallStatus::Missing:
      // The receiver appends the id: `ERR missing <id>`.
      return "missing";
  }
  return "manifest unreadable";
}

ManifestInstallStatus installSealedManifestFile(const ManifestKind kind, const char* idHex, const uint8_t* sealed,
                                                const size_t len, char missingId[kFileIdBufBytes]) {
  missingId[0] = '\0';
  if (sealed == nullptr || len == 0) return ManifestInstallStatus::WriteFailed;
  if (kind == ManifestKind::Root) return installRoot(sealed, len, missingId);
  return installPart(kind, idHex, sealed, len);
}

}  // namespace wallet
