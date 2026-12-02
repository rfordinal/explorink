#pragma once

#include <cstddef>
#include <cstdint>

#include "StreamingJsonParser.h"
#include "WalletAsset.h"
#include "WalletCrypto.h"

// Reads one manifest v3 file -- a root, a list page or a chunk -- as it is fed,
// without holding it.
//
// v3 splits the wallet's list into files of at most 8 KB (parent repo
// docs/wallet-format.md, section 8): the root names the list pages, a list page
// names, per document, the chunks that hold its pages, and a chunk holds page
// records. Every question the screens ask is answered by walking that chain one
// file at a time; WalletManifestReader.h does the walking, this class answers
// "what does this one file say about what I am looking for".
//
// The viewer re-runs a lookup on every tile step rather than caching the whole
// answer. A chunk read is at most 8 KB off the card; a FAST refresh is 500 ms
// (../../../docs/refresh-modes.md). The store caches only which chunk holds the
// open page (WalletStore.cpp), so a tile step opens one file.
//
// Pure: no Storage, no renderer, no globals. test/wallet drives it off strings.
namespace wallet {

// A title long enough for "Vehicle registration certificate" and no longer.
inline constexpr size_t kTitleBufBytes = 48;

struct ItemEntry {
  char title[kTitleBufBytes] = {0};
  uint16_t pageCount = 0;
  // Machine-readable codes across all the item's pages, straight off the list
  // page, so the browse row can say "1 code" without opening a chunk.
  uint16_t codeCount = 0;
};

struct LevelGrid {
  uint8_t cols = 0;
  uint8_t rows = 0;
  // The generator's focal tile for this level ("defaultTileX"/"defaultTileY"):
  // the centre biased top-left, so a 4x4 grid points at 1,1 where a page's text
  // starts rather than at the top-left margin. A hint, not a constraint.
  uint8_t defaultCol = 0;
  uint8_t defaultRow = 0;
};

struct PageLookup {
  // The document's own answer to "show me in grey", read off its list entry.
  // Grey is a per-document property (docs/wallet-grey.md).
  bool wantsGrey = false;
  bool itemFound = false;
  bool pageFound = false;
  bool assetFound = false;
  char assetId[kAssetIdBufBytes] = {0};
  // The requested level's whole-page image, when it has one.
  PageImageSpec pageImage;
  // The same level in grey: `greyPlanes` is the baked one-screen form drawn at
  // FIT, `greyImage` the 2bpp whole page drawn at DETAIL and 1:1 (T-196).
  PageImageSpec greyPlanes;
  PageImageSpec greyImage;
  LevelGrid grid[kLevelCount] = {};
  uint16_t pageCount = 0;
  char title[kTitleBufBytes] = {0};
};

// One item's machine-readable codes. Codes belong to a page, but a rider walks
// the codes of a document, so the walk is item-wide: pages in order, each page's
// `codes` array in order.
struct CodeLookup {
  bool itemFound = false;
  uint16_t codeCount = 0;
  char title[kTitleBufBytes] = {0};
  CodeEntry code;
};

// One list page the root names, with where its items start in display order.
struct ListRef {
  char id[kFileIdBufBytes] = {0};
  uint32_t firstItem = 0;
  uint16_t count = 0;
};

// The most list pages one browse window can touch. A list page always holds at
// least one document, so a window of this many rows touches at most this many.
inline constexpr uint8_t kMaxListRefs = 24;

// What the root says.
struct RootScan {
  uint32_t formatVersion = 0;
  uint32_t walletVersion = 0;
  DeclaredPanel panel;
  // Every document in the wallet, summed over the root's list pages.
  uint32_t totalItems = 0;
  // The list pages overlapping the window the caller asked for, in order.
  uint8_t refCount = 0;
  ListRef refs[kMaxListRefs];
};

// One document's list entry, and the run of it the caller asked about.
struct EntryLookup {
  bool found = false;
  char itemId[kAssetIdBufBytes] = {0};
  char title[kTitleBufBytes] = {0};
  bool grey = false;
  uint16_t pageCount = 0;
  uint16_t codeCount = 0;
  // The run that holds the wanted page (page mode) or the wanted code (code
  // mode). A run is [chunkId, firstPage, pageCount, codeCount].
  bool runFound = false;
  char chunkId[kFileIdBufBytes] = {0};
  uint16_t runFirstPage = 0;
  uint16_t runPageCount = 0;
  // Code mode: the wanted code's index inside that run's pages.
  uint16_t codeInRun = 0;
};

// Every list page or chunk id a file names, in order, for the install's "does
// the card hold everything this root reaches" walk and the sweep's keep set.
// `count` is what the naming file promises about it: the item count of a list
// page (from the root's pair), the page count of a run (from the list entry), so
// the install can hold each file to its promise the way the browse path does.
struct RefSink {
  void* ctx = nullptr;
  void (*fn)(void* ctx, ManifestKind kind, const char* id, uint32_t count) = nullptr;
};

// Every asset id a chunk names, wanted or not: page images, grey planes, grey
// page images, tiles and codes. For the device's report of what it holds
// unsealed (WalletUnsealed.h), which counts a bad file only when a document
// still uses it.
struct AssetIdSink {
  void* ctx = nullptr;
  void (*fn)(void* ctx, const char* assetId) = nullptr;
};

class ManifestParser {
 public:
  ManifestParser();

  ManifestParser(const ManifestParser&) = delete;
  ManifestParser& operator=(const ManifestParser&) = delete;

  // Root: version, panel, total item count, and the list pages overlapping
  // display rows [first, first + count). `sink`, when set, hears every list id.
  void beginRoot(uint32_t first, uint32_t count, RefSink sink = {});
  // List page, browse mode: entries with local index in [lo, hi) are written to
  // out[local - lo]. `itemsSeen()` counts every entry in the file.
  void beginListItems(ItemEntry* out, uint16_t lo, uint16_t hi);
  // List page, one entry: the run holding page `page`. `sink` hears every chunk.
  void beginEntryForPage(uint16_t local, uint16_t page, RefSink sink = {});
  // List page, one entry: the run holding the item's code number `code`.
  void beginEntryForCode(uint16_t local, uint16_t code);
  // Chunk: page `page` of item `itemId`, the grids, the tile at col,row and the
  // requested level's images.
  void beginChunkPage(const char* itemId, uint16_t page, Level level, uint8_t col, uint8_t row);
  // Chunk: code number `codeInRun` across item `itemId`'s pages
  // [firstPage, firstPage + pageCount), in page order.
  void beginChunkCode(const char* itemId, uint16_t firstPage, uint16_t pageCount, uint16_t codeInRun);
  // Chunk: every asset id in the file, in file order, to `sink`. Nothing else is
  // kept. Ids that are not 16 hex characters are not passed on.
  void beginChunkAssets(AssetIdSink sink);

  void feed(const char* data, size_t len);

  bool hasError() const { return parser.hasError() || overflowed; }

  const RootScan& root() const { return root_; }
  uint16_t itemsStored() const { return stored; }
  uint32_t itemsSeen() const { return seen; }
  const EntryLookup& entry() const { return entry_; }
  const PageLookup& lookup() const { return result; }
  const CodeEntry& code() const { return code_; }
  // Chunk modes: the item's page records seen in this chunk, so a reader can
  // tell "the chunk does not hold the page the list promised" from a miss.
  bool pageRecordFound() const { return pageRecordFound_; }
  // List modes: entries whose `id` is not a 16-hex asset id. Such an entry can be
  // listed but never opened (WalletManifestReader.cpp, findEntryForPage), so the
  // install refuses a list page that has one.
  uint32_t invalidItemIds() const { return invalidItemIds_; }
  // Chunk modes: every page record in the file, wanted or not. The receiver's
  // inspection refuses a chunk with none, so a list page or a root sent under an
  // `m/` name is not sealed as a chunk (T-2124 test port review).
  uint32_t pageRecordsSeen() const { return pageRecordsSeen_; }

 private:
  enum class Mode : uint8_t { Root, ListItems, EntryPage, EntryCode, ChunkPage, ChunkCode, ChunkAssets };

  // Where in the document we are. One entry per open object/array, so the
  // meaning of a key never depends on guessing a depth number.
  enum class Ctx : uint8_t {
    Other,
    Root,
    Panel,
    ListsArr,
    ListPair,
    ItemsArr,
    Item,
    RunsArr,
    Run,
    PagesArr,
    Page,
    Levels,
    LevelObj,
    AssetsArr,
    Asset,
    PageImage,
    CodesArr,
    Code
  };

  static constexpr uint8_t kMaxDepth = StreamingJsonParser::MAX_NESTING;
  static constexpr size_t kKeyBufBytes = 24;

  static void sOnKey(void* ctx, const char* key, size_t len);
  static void sOnString(void* ctx, const char* value, size_t len);
  static void sOnNumber(void* ctx, const char* value, size_t len);
  static void sOnBool(void* ctx, bool value);
  static void sOnNull(void* ctx);
  static void sOnObjectStart(void* ctx);
  static void sOnObjectEnd(void* ctx);
  static void sOnArrayStart(void* ctx);
  static void sOnArrayEnd(void* ctx);

  void reset(Mode mode);
  void onKey(const char* key, size_t len);
  void onString(const char* value, size_t len);
  void onNumber(const char* value, size_t len);
  void onBool(bool value);
  void onContainerStart(bool isObject);
  void onContainerEnd();

  Ctx top() const { return depth > 0 ? stack[depth - 1] : Ctx::Other; }
  void push(Ctx ctx);
  bool keyIs(const char* name) const;
  void commitPair();
  void commitRun();
  void commitItem();
  void commitAsset();
  void commitCode();
  // The page record in play is the one asked for: its item and page are known
  // and match. Decided when both have arrived, which the format puts first.
  bool pageWanted() const { return recordMatches; }
  void decideRecord();
  // Copies a UTF-8 string into a fixed buffer, cutting on a codepoint boundary
  // rather than mid-sequence -- half a glyph draws as a replacement box.
  static void copyText(char* dst, size_t dstLen, const char* src, size_t srcLen);

  StreamingJsonParser parser;
  Mode mode = Mode::Root;
  RefSink sink_;
  AssetIdSink assetSink_;

  Ctx stack[kMaxDepth] = {};
  uint8_t depth = 0;
  // Containers we could not push because the document nests deeper than the
  // parser allows. Counted so the pops stay balanced.
  uint16_t extraDepth = 0;
  bool overflowed = false;

  char key[kKeyBufBytes] = {0};

  // Tuples ([id, n, ...]) have no keys, so their fields are read by position.
  uint8_t tuplePos = 0;
  char tupleId[kFileIdBufBytes] = {0};
  uint32_t tupleNum[3] = {0, 0, 0};

  // Root mode
  uint32_t wantFirst = 0;
  uint32_t wantCount = 0;
  RootScan root_;

  // List modes
  ItemEntry* out = nullptr;
  uint16_t lo = 0;
  uint16_t hi = 0;
  uint16_t stored = 0;
  uint32_t seen = 0;
  uint16_t wantLocal = 0;
  uint16_t wantPage = 0;
  uint16_t wantCode = 0;
  EntryLookup entry_;
  // The entry being read
  int itemIndex = -1;
  char itemId[kAssetIdBufBytes] = {0};
  char itemTitle[kTitleBufBytes] = {0};
  bool itemGrey = false;
  uint16_t itemPages = 0;
  uint16_t itemCodes = 0;
  // Codes in the runs closed so far in the wanted entry: the cursor the code
  // lookup matches its index against.
  uint32_t codesBefore = 0;

  // Chunk modes
  char wantItemId[kAssetIdBufBytes] = {0};
  uint16_t wantFirstPage = 0;
  uint16_t wantPageCount = 0;
  uint16_t wantCodeInRun = 0;
  Level wantLevel = Level::Fit;
  uint8_t wantCol = 0;
  uint8_t wantRow = 0;
  PageLookup result;
  CodeEntry code_;
  bool pageRecordFound_ = false;
  uint32_t pageRecordsSeen_ = 0;
  uint32_t invalidItemIds_ = 0;
  // The page record being read
  char recordItem[kAssetIdBufBytes] = {0};
  bool recordItemKnown = false;
  int32_t recordPage = -1;
  bool recordMatches = false;
  // Codes counted so far across the wanted item's pages in this chunk.
  uint16_t codesSeen = 0;
  bool inWantedCode = false;

  Level levelInPlay = Level::Fit;
  bool levelKnown = false;

  // The asset object currently being read
  char assetId[kAssetIdBufBytes] = {0};
  uint16_t assetCol = 0;
  uint16_t assetRow = 0;
  // The image spec being filled while inside a `pageImage` / `greyPlanes` /
  // `greyPageImage` object of the wanted level, or null otherwise.
  PageImageSpec* wantedImage = nullptr;
};

}  // namespace wallet
