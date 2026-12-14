#pragma once

#include <cstddef>
#include <cstdint>

#include "WalletError.h"
#include "WalletManifestParser.h"

// Walks a manifest v3 wallet one file at a time: root -> list page -> chunk
// (parent repo docs/wallet-format.md, section 8; docs/tasks/T-2124.md).
//
// **One file in RAM at a time, and never two.** The source opens, authenticates
// and feeds one file, then lets go of it before the next is asked for. That is
// the whole point of v3: a read costs one 8 KB file whatever the wallet holds.
// Nothing here nests a read inside another file's feed, so ids a pass needs later
// are copied out into small fixed windows first (verifyTree below).
//
// Pure: the source is the only door to the card. The device binds it to Storage
// and GCM (WalletStore.cpp); the host test binds it to strings.
namespace wallet {

// v3 is the only format a reader knows (T-2124, decision 1).
inline constexpr uint32_t kSupportedFormatVersion = 3;

struct ManifestSource {
  void* ctx = nullptr;
  // Feed the authenticated plaintext of one file into `parser`. `id` is null for
  // the root. False with `error` set when the file is absent, unreadable or
  // fails its checks -- a list page or chunk the card does not hold is
  // Error::ManifestPartMissing, not NoManifest, because the root said it would
  // be there.
  bool (*feed)(void* ctx, ManifestKind kind, const char* id, ManifestParser& parser, Error& error) = nullptr;
};

// Opens the root and answers what it says, with the list pages overlapping rows
// [first, first + count). Checks formatVersion: anything but 3 is refused.
bool readRoot(const ManifestSource& source, ManifestParser& parser, uint32_t first, uint32_t count, RootScan& out,
              Error& error);

// Browse: up to `max` rows starting at display row `first`. `total` is every
// document in the wallet, so the screen can page and say how many there are.
bool listItems(const ManifestSource& source, ManifestParser& parser, uint32_t first, ItemEntry* out, uint16_t max,
               uint16_t& stored, uint32_t& total, RootScan& root, Error& error);

// One document's list entry and the run holding page `pageIndex`.
bool findEntryForPage(const ManifestSource& source, ManifestParser& parser, uint32_t itemIndex, uint16_t pageIndex,
                      EntryLookup& out, Error& error);

// The chunk half of a page lookup, for a caller that already holds the entry
// (the store's cache): one file opened.
bool lookupPageInChunk(const ManifestSource& source, ManifestParser& parser, const EntryLookup& entry,
                       uint16_t pageIndex, Level level, uint8_t col, uint8_t row, PageLookup& out, Error& error);

// One document, one page: grids, the tile at col,row and the level's images.
// `entryOut`, when set, receives the entry so a caller can cache it.
bool lookupPage(const ManifestSource& source, ManifestParser& parser, uint32_t itemIndex, uint16_t pageIndex,
                Level level, uint8_t col, uint8_t row, PageLookup& out, EntryLookup* entryOut, Error& error);

// One document's codes: the count, the title, and the code at `codeIndex` when
// there is one. `codeIndex` out of range is not an error for the count.
bool lookupCode(const ManifestSource& source, ManifestParser& parser, uint32_t itemIndex, uint16_t codeIndex,
                CodeLookup& out, Error& error);

// Opens every list page and every chunk the root reaches, and the root. True only
// when every one of them authenticates and parses: the install's proof that the
// card now holds a wallet that opens (docs/tasks/T-2124.md, "Install and sweep").
// `missingId` gets the first file that failed, for the phone's `ERR missing <id>`.
bool verifyTree(const ManifestSource& source, ManifestParser& parser, char missingId[kFileIdBufBytes], Error& error);

// Calls `visit` once per list page and chunk id the root reaches (a chunk named
// by several runs is visited once per run). False on any failure: the sweep
// must never run on a partial picture (T-2124, "Install and sweep").
// `rootFailed`, when set, says the failure was the root itself (absent, failed
// its tag, wrong version), as opposed to a file further down the tree.
bool forEachReachable(const ManifestSource& source, ManifestParser& parser, RefSink visit, Error& error,
                      bool* rootFailed = nullptr);

}  // namespace wallet
