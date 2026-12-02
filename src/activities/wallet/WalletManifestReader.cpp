#include "WalletManifestReader.h"

#include <cstring>
#include <memory>
#include <new>

namespace wallet {

namespace {

// A small window of ids copied out of one file's feed, so the next file can be
// opened after this one is let go. Never nested: one file in RAM at a time.
//
// Eight because the walk below re-reads the file the ids came from once per
// window, and a wallet of fifty grey photos has two list pages and 25 chunks
// (parent repo docs/wallet-format.md, section 8): three passes over a list page,
// one over the root.
//
// **On the heap, never the stack.** The root's install runs this walk on the
// NimBLE host task inside the write that delivers the root, and that stack is
// 5,120 B on an S3. Two windows nested on it, with the file read and the parser
// underneath, overflowed it on an X4 Pro: `nimble_host 5056/52` in the core
// (parent repo docs/crashes/2026-12-01-x4pro-root-install-crash/).
constexpr uint8_t kIdWindow = 8;

struct IdWindow {
  ManifestKind kind = ManifestKind::List;
  uint32_t skip = 0;  // ids before this ordinal belong to an earlier window
  uint32_t seen = 0;  // distinct-in-a-row ids of `kind` met in this feed
  uint8_t count = 0;
  char last[kFileIdBufBytes] = {0};
  char ids[kIdWindow][kFileIdBufBytes] = {};
  // A root that names one list page twice in a row. Content-addressed list pages
  // make that a sender bug, and the browse path would map the second run of rows
  // onto the first page's entries; the install refuses it.
  bool repeatedList = false;
  // The previous id met was stored in this window (so counts[count - 1] is its).
  bool lastStored = false;
  // What the naming file promised about each id (RefSink::fn's `count`).
  uint32_t counts[kIdWindow] = {};
  // Passed through for forEachReachable(): called for an id on the one pass
  // whose window holds it. Adjacent repeats are reported once; an id a file names
  // twice apart is reported twice. Harmless for the one caller, the sweep, whose
  // marking is idempotent -- and a reason no caller may count visits.
  RefSink visit;
};

void collect(void* ctx, const ManifestKind kind, const char* id, const uint32_t promised) {
  auto* w = static_cast<IdWindow*>(ctx);
  if (kind != w->kind) return;
  // Consecutive runs of one document, and of neighbouring documents, usually
  // share a chunk. Counting a repeat once keeps the walk to one open per chunk
  // where the packing allows it; a chunk that recurs non-adjacently is merely
  // opened twice.
  if (std::strcmp(id, w->last) == 0) {
    if (kind == ManifestKind::List) w->repeatedList = true;
    // Two runs sharing a chunk: the chunk owes the larger page count.
    if (w->lastStored && promised > w->counts[w->count - 1]) w->counts[w->count - 1] = promised;
    return;
  }
  std::memcpy(w->last, id, sizeof(w->last));
  const uint32_t ordinal = w->seen++;
  w->lastStored = false;
  if (ordinal < w->skip || w->count >= kIdWindow) return;
  w->lastStored = true;
  if (w->visit.fn != nullptr) w->visit.fn(w->visit.ctx, kind, id, promised);
  w->counts[w->count] = promised;
  std::memcpy(w->ids[w->count++], id, kFileIdBufBytes);
}

bool feedChecked(const ManifestSource& source, const ManifestKind kind, const char* id, ManifestParser& parser,
                 Error& error) {
  if (source.feed == nullptr) {
    error = Error::NoManifest;
    return false;
  }
  if (!source.feed(source.ctx, kind, id, parser, error)) return false;
  if (parser.hasError()) {
    error = Error::ManifestUnreadable;
    return false;
  }
  error = Error::None;
  return true;
}

bool checkRoot(const ManifestParser& parser, Error& error) {
  const uint32_t version = parser.root().formatVersion;
  if (version == 0) {
    // Parsed as JSON but carries no formatVersion: not a wallet root.
    error = Error::ManifestUnreadable;
    return false;
  }
  if (version != kSupportedFormatVersion) {
    error = Error::ManifestVersion;
    return false;
  }
  return true;
}

// The list page holding display row `itemIndex`, and the row's index inside it.
bool locateItem(const ManifestSource& source, ManifestParser& parser, const uint32_t itemIndex, ListRef& ref,
                uint16_t& local, Error& error) {
  parser.beginRoot(itemIndex, 1);
  if (!feedChecked(source, ManifestKind::Root, nullptr, parser, error)) return false;
  if (!checkRoot(parser, error)) return false;
  if (itemIndex >= parser.root().totalItems || parser.root().refCount == 0) {
    error = Error::NotInManifest;
    return false;
  }
  ref = parser.root().refs[0];
  local = static_cast<uint16_t>(itemIndex - ref.firstItem);
  return true;
}

// Walks every list page the root names, window by window. For each one,
// `onList` runs after that list page's own feed is over.
std::unique_ptr<IdWindow> newWindow(const ManifestKind kind, Error& error) {
  std::unique_ptr<IdWindow> w(new (std::nothrow) IdWindow);
  if (!w) {
    // ManifestTooBig: the receiver maps it to `ERR oom`, which is the truth.
    error = Error::ManifestTooBig;
    return w;
  }
  w->kind = kind;
  return w;
}

template <typename OnList>
bool walkLists(const ManifestSource& source, ManifestParser& parser, RefSink visit, OnList onList, Error& error,
               bool* rootFailed = nullptr) {
  std::unique_ptr<IdWindow> window = newWindow(ManifestKind::List, error);
  if (!window) return false;
  IdWindow& lists = *window;
  lists.visit = visit;
  for (;;) {
    lists.seen = 0;
    lists.count = 0;
    lists.last[0] = '\0';
    lists.lastStored = false;
    parser.beginRoot(0, 0, RefSink{&lists, collect});
    if (!feedChecked(source, ManifestKind::Root, nullptr, parser, error) || !checkRoot(parser, error)) {
      // Said apart from a failure further down the tree: the sweep may forget a
      // backup only when the backup's own root fails, never because one of its
      // files did (WalletManifestInstall.cpp, sweep()).
      if (rootFailed != nullptr) *rootFailed = true;
      return false;
    }
    if (lists.repeatedList) {
      error = Error::ManifestUnreadable;
      return false;
    }
    for (uint8_t i = 0; i < lists.count; ++i) {
      if (!onList(lists.ids[i], lists.counts[i])) return false;
    }
    if (lists.skip + lists.count >= lists.seen) return true;
    lists.skip += lists.count;
  }
}

}  // namespace

bool readRoot(const ManifestSource& source, ManifestParser& parser, const uint32_t first, const uint32_t count,
              RootScan& out, Error& error) {
  parser.beginRoot(first, count);
  if (!feedChecked(source, ManifestKind::Root, nullptr, parser, error)) return false;
  if (!checkRoot(parser, error)) return false;
  out = parser.root();
  return true;
}

bool listItems(const ManifestSource& source, ManifestParser& parser, const uint32_t first, ItemEntry* out,
               const uint16_t max, uint16_t& stored, uint32_t& total, RootScan& root, Error& error) {
  stored = 0;
  total = 0;
  if (!readRoot(source, parser, first, max, root, error)) return false;
  total = root.totalItems;
  for (uint8_t i = 0; i < root.refCount; ++i) {
    const ListRef& ref = root.refs[i];
    const uint32_t from = first > ref.firstItem ? first : ref.firstItem;
    const uint32_t refEnd = ref.firstItem + ref.count;
    const uint32_t winEnd = first + max;
    const uint32_t to = refEnd < winEnd ? refEnd : winEnd;
    if (to <= from) continue;
    parser.beginListItems(out + (from - first), static_cast<uint16_t>(from - ref.firstItem),
                          static_cast<uint16_t>(to - ref.firstItem));
    if (!feedChecked(source, ManifestKind::List, ref.id, parser, error)) return false;
    // The root's count is a promise about this file. A list page holding a
    // different number would shift every later row onto the wrong document.
    if (parser.itemsSeen() != ref.count) {
      error = Error::ManifestUnreadable;
      return false;
    }
    stored = static_cast<uint16_t>(stored + parser.itemsStored());
  }
  error = Error::None;
  return true;
}

bool findEntryForPage(const ManifestSource& source, ManifestParser& parser, const uint32_t itemIndex,
                      const uint16_t pageIndex, EntryLookup& out, Error& error) {
  out = EntryLookup{};
  ListRef ref;
  uint16_t local = 0;
  if (!locateItem(source, parser, itemIndex, ref, local, error)) return false;
  parser.beginEntryForPage(local, pageIndex);
  if (!feedChecked(source, ManifestKind::List, ref.id, parser, error)) return false;
  out = parser.entry();
  if (!out.found) {
    error = Error::ManifestUnreadable;
    return false;
  }
  return true;
}

bool lookupPageInChunk(const ManifestSource& source, ManifestParser& parser, const EntryLookup& entry,
                       const uint16_t pageIndex, const Level level, const uint8_t col, const uint8_t row,
                       PageLookup& out, Error& error) {
  if (!entry.runFound) {
    // The entry says the document has this page and no run holds it: the list
    // page contradicts itself.
    error = Error::ManifestUnreadable;
    return false;
  }
  parser.beginChunkPage(entry.itemId, pageIndex, level, col, row);
  if (!feedChecked(source, ManifestKind::Chunk, entry.chunkId, parser, error)) return false;
  if (!parser.pageRecordFound()) {
    // The list promised this chunk holds the page. A chunk that does not is a
    // broken wallet, not a missing tile.
    error = Error::ManifestUnreadable;
    return false;
  }
  const PageLookup& got = parser.lookup();
  out.pageFound = true;
  out.assetFound = got.assetFound;
  std::memcpy(out.assetId, got.assetId, sizeof(out.assetId));
  out.pageImage = got.pageImage;
  out.greyPlanes = got.greyPlanes;
  out.greyImage = got.greyImage;
  std::memcpy(out.grid, got.grid, sizeof(out.grid));
  error = Error::None;
  return true;
}

bool lookupPage(const ManifestSource& source, ManifestParser& parser, const uint32_t itemIndex,
                const uint16_t pageIndex, const Level level, const uint8_t col, const uint8_t row, PageLookup& out,
                EntryLookup* entryOut, Error& error) {
  out = PageLookup{};
  EntryLookup entry;
  if (!findEntryForPage(source, parser, itemIndex, pageIndex, entry, error)) return false;
  out.itemFound = true;
  out.wantsGrey = entry.grey;
  out.pageCount = entry.pageCount;
  std::memcpy(out.title, entry.title, sizeof(out.title));
  if (entryOut != nullptr) *entryOut = entry;
  if (pageIndex >= entry.pageCount) {
    // Asked past the document's last page: answered, not failed.
    error = Error::None;
    return true;
  }
  return lookupPageInChunk(source, parser, entry, pageIndex, level, col, row, out, error);
}

bool lookupCode(const ManifestSource& source, ManifestParser& parser, const uint32_t itemIndex,
                const uint16_t codeIndex, CodeLookup& out, Error& error) {
  out = CodeLookup{};
  ListRef ref;
  uint16_t local = 0;
  if (!locateItem(source, parser, itemIndex, ref, local, error)) return false;
  parser.beginEntryForCode(local, codeIndex);
  if (!feedChecked(source, ManifestKind::List, ref.id, parser, error)) return false;
  const EntryLookup entry = parser.entry();
  if (!entry.found) {
    error = Error::ManifestUnreadable;
    return false;
  }
  out.itemFound = true;
  out.codeCount = entry.codeCount;
  std::memcpy(out.title, entry.title, sizeof(out.title));
  if (codeIndex >= entry.codeCount) {
    error = Error::None;
    return true;
  }
  if (!entry.runFound) {
    error = Error::ManifestUnreadable;
    return false;
  }
  parser.beginChunkCode(entry.itemId, entry.runFirstPage, entry.runPageCount, entry.codeInRun);
  if (!feedChecked(source, ManifestKind::Chunk, entry.chunkId, parser, error)) return false;
  out.code = parser.code();
  if (!out.code.present) {
    // The run said this chunk holds the code; the chunk disagrees.
    error = Error::ManifestUnreadable;
    return false;
  }
  return true;
}

bool verifyTree(const ManifestSource& source, ManifestParser& parser, char missingId[kFileIdBufBytes], Error& error) {
  missingId[0] = '\0';
  return walkLists(
      source, parser, RefSink{},
      [&](const char* listId, const uint32_t promisedItems) {
        // The list page itself, and its chunks, window by window.
        std::unique_ptr<IdWindow> window = newWindow(ManifestKind::Chunk, error);
        if (!window) return false;
        IdWindow& chunks = *window;
        for (;;) {
          chunks.seen = 0;
          chunks.count = 0;
          chunks.last[0] = '\0';
          chunks.lastStored = false;
          // No entry wanted (0xFFFF is never a local index): the pass only walks.
          parser.beginEntryForPage(0xFFFF, 0, RefSink{&chunks, collect});
          if (!feedChecked(source, ManifestKind::List, listId, parser, error)) {
            std::memcpy(missingId, listId, kFileIdBufBytes);
            return false;
          }
          // Held to the root's promise the way the browse path is (listItems()):
          // a list page that opens but disagrees with the root would install and
          // then make the whole wallet unreadable. An item whose id can never open
          // would cost only that document on the browse path, and is refused here
          // on purpose: the device installs no list it cannot fully open, and only
          // a sender bug writes one. No id: the file is the sender's bytes, and
          // sending it again changes nothing (T-2124 firmware review, MAJOR 2).
          if (parser.itemsSeen() != promisedItems || parser.invalidItemIds() != 0) {
            missingId[0] = '\0';
            error = Error::ManifestUnreadable;
            return false;
          }
          for (uint8_t i = 0; i < chunks.count; ++i) {
            // Opened and parsed whole; the item it is asked for is none of them.
            parser.beginChunkPage("", 0, Level::Fit, 0, 0);
            if (!feedChecked(source, ManifestKind::Chunk, chunks.ids[i], parser, error)) {
              std::memcpy(missingId, chunks.ids[i], kFileIdBufBytes);
              return false;
            }
            // A run promised pages; a chunk with none cannot hold them.
            if (chunks.counts[i] > 0 && parser.pageRecordsSeen() == 0) {
              missingId[0] = '\0';
              error = Error::ManifestUnreadable;
              return false;
            }
          }
          if (chunks.skip + chunks.count >= chunks.seen) return true;
          chunks.skip += chunks.count;
        }
      },
      error);
}

bool forEachReachable(const ManifestSource& source, ManifestParser& parser, const RefSink visit, Error& error,
                      bool* rootFailed) {
  if (rootFailed != nullptr) *rootFailed = false;
  return walkLists(
      source, parser, visit,
      [&](const char* listId, uint32_t) {
        // Chunk ids are reported straight from the list page's feed: `visit`
        // does no I/O, so nothing nests.
        parser.beginEntryForPage(0xFFFF, 0, visit);
        return feedChecked(source, ManifestKind::List, listId, parser, error);
      },
      error, rootFailed);
}

}  // namespace wallet
