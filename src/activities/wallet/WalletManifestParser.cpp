#include "WalletManifestParser.h"

#include <cstdlib>
#include <cstring>

namespace wallet {

namespace {

JsonCallbacks makeCallbacks(void* ctx, void (*onKey)(void*, const char*, size_t),
                            void (*onString)(void*, const char*, size_t), void (*onNumber)(void*, const char*, size_t),
                            void (*onBool)(void*, bool), void (*onNull)(void*), void (*onObjectStart)(void*),
                            void (*onObjectEnd)(void*), void (*onArrayStart)(void*), void (*onArrayEnd)(void*)) {
  JsonCallbacks cb{};
  cb.ctx = ctx;
  cb.onKey = onKey;
  cb.onString = onString;
  cb.onNumber = onNumber;
  cb.onBool = onBool;
  cb.onNull = onNull;
  cb.onObjectStart = onObjectStart;
  cb.onObjectEnd = onObjectEnd;
  cb.onArrayStart = onArrayStart;
  cb.onArrayEnd = onArrayEnd;
  return cb;
}

uint32_t toU32(const char* text) {
  if (text == nullptr) return 0;
  const long value = std::strtol(text, nullptr, 10);
  return value < 0 ? 0u : static_cast<uint32_t>(value);
}

}  // namespace

void ManifestParser::sOnKey(void* ctx, const char* k, size_t len) { static_cast<ManifestParser*>(ctx)->onKey(k, len); }
void ManifestParser::sOnString(void* ctx, const char* v, size_t len) {
  static_cast<ManifestParser*>(ctx)->onString(v, len);
}
void ManifestParser::sOnNumber(void* ctx, const char* v, size_t len) {
  static_cast<ManifestParser*>(ctx)->onNumber(v, len);
}
void ManifestParser::sOnBool(void* ctx, bool v) { static_cast<ManifestParser*>(ctx)->onBool(v); }
void ManifestParser::sOnNull(void*) {}
void ManifestParser::sOnObjectStart(void* ctx) { static_cast<ManifestParser*>(ctx)->onContainerStart(true); }
void ManifestParser::sOnObjectEnd(void* ctx) { static_cast<ManifestParser*>(ctx)->onContainerEnd(); }
void ManifestParser::sOnArrayStart(void* ctx) { static_cast<ManifestParser*>(ctx)->onContainerStart(false); }
void ManifestParser::sOnArrayEnd(void* ctx) { static_cast<ManifestParser*>(ctx)->onContainerEnd(); }

ManifestParser::ManifestParser()
    : parser(makeCallbacks(this, sOnKey, sOnString, sOnNumber, sOnBool, sOnNull, sOnObjectStart, sOnObjectEnd,
                           sOnArrayStart, sOnArrayEnd)) {}

void ManifestParser::reset(const Mode m) {
  parser.reset();
  mode = m;
  sink_ = RefSink{};
  assetSink_ = AssetIdSink{};
  depth = 0;
  extraDepth = 0;
  overflowed = false;
  key[0] = '\0';
  tuplePos = 0;
  tupleId[0] = '\0';
  tupleNum[0] = tupleNum[1] = tupleNum[2] = 0;
  wantFirst = 0;
  wantCount = 0;
  root_ = RootScan{};
  out = nullptr;
  lo = 0;
  hi = 0;
  stored = 0;
  seen = 0;
  wantLocal = 0;
  wantPage = 0;
  wantCode = 0;
  entry_ = EntryLookup{};
  itemIndex = -1;
  itemId[0] = '\0';
  itemTitle[0] = '\0';
  itemGrey = false;
  itemPages = 0;
  itemCodes = 0;
  codesBefore = 0;
  wantItemId[0] = '\0';
  wantFirstPage = 0;
  wantPageCount = 0;
  wantCodeInRun = 0;
  result = PageLookup{};
  code_ = CodeEntry{};
  pageRecordFound_ = false;
  pageRecordsSeen_ = 0;
  invalidItemIds_ = 0;
  recordItem[0] = '\0';
  recordItemKnown = false;
  recordPage = -1;
  recordMatches = false;
  codesSeen = 0;
  inWantedCode = false;
  levelKnown = false;
  assetId[0] = '\0';
  assetCol = 0;
  assetRow = 0;
  wantedImage = nullptr;
}

void ManifestParser::beginRoot(const uint32_t first, const uint32_t count, const RefSink sink) {
  reset(Mode::Root);
  wantFirst = first;
  wantCount = count;
  sink_ = sink;
}

void ManifestParser::beginListItems(ItemEntry* dst, const uint16_t from, const uint16_t to) {
  reset(Mode::ListItems);
  out = dst;
  lo = from;
  hi = dst != nullptr ? to : from;
}

void ManifestParser::beginEntryForPage(const uint16_t local, const uint16_t page, const RefSink sink) {
  reset(Mode::EntryPage);
  wantLocal = local;
  wantPage = page;
  sink_ = sink;
}

void ManifestParser::beginEntryForCode(const uint16_t local, const uint16_t code) {
  reset(Mode::EntryCode);
  wantLocal = local;
  wantCode = code;
}

void ManifestParser::beginChunkPage(const char* item, const uint16_t page, const Level level, const uint8_t col,
                                    const uint8_t row) {
  reset(Mode::ChunkPage);
  copyText(wantItemId, sizeof(wantItemId), item, item != nullptr ? std::strlen(item) : 0);
  wantFirstPage = page;
  wantPageCount = 1;
  wantLevel = level;
  wantCol = col;
  wantRow = row;
}

void ManifestParser::beginChunkCode(const char* item, const uint16_t firstPage, const uint16_t pageCount,
                                    const uint16_t codeInRun) {
  reset(Mode::ChunkCode);
  copyText(wantItemId, sizeof(wantItemId), item, item != nullptr ? std::strlen(item) : 0);
  wantFirstPage = firstPage;
  wantPageCount = pageCount;
  wantCodeInRun = codeInRun;
}

void ManifestParser::beginChunkAssets(const AssetIdSink sink) {
  reset(Mode::ChunkAssets);
  assetSink_ = sink;
}

void ManifestParser::feed(const char* data, size_t len) { parser.feed(data, len); }

void ManifestParser::push(Ctx ctx) {
  if (depth < kMaxDepth) {
    stack[depth++] = ctx;
    return;
  }
  ++extraDepth;
  overflowed = true;
}

bool ManifestParser::keyIs(const char* name) const { return std::strcmp(key, name) == 0; }

void ManifestParser::copyText(char* dst, size_t dstLen, const char* src, size_t srcLen) {
  if (dstLen == 0) return;
  size_t take = srcLen < dstLen - 1 ? srcLen : dstLen - 1;
  // Back off a truncation that landed inside a UTF-8 sequence.
  while (take > 0 && take < srcLen && (static_cast<unsigned char>(src[take]) & 0xC0) == 0x80) --take;
  if (take > 0) std::memcpy(dst, src, take);
  dst[take] = '\0';
}

void ManifestParser::onKey(const char* k, size_t len) { copyText(key, sizeof(key), k, len); }

void ManifestParser::decideRecord() {
  // Both halves of the record's identity have to be in hand. The format puts
  // `item` and `page` first in every record (parent repo docs/wallet-format.md,
  // section 8), so by the time `levels` or `codes` open this is settled; a
  // record that puts them later simply never matches.
  recordMatches = false;
  if (!recordItemKnown || recordPage < 0) return;
  if (std::strcmp(recordItem, wantItemId) != 0) return;
  const int32_t first = wantFirstPage;
  if (recordPage < first || recordPage >= first + static_cast<int32_t>(wantPageCount)) return;
  recordMatches = true;
  pageRecordFound_ = true;
  if (mode == Mode::ChunkPage) result.pageFound = true;
}

void ManifestParser::onContainerStart(bool isObject) {
  const Ctx cur = top();
  Ctx next = Ctx::Other;

  if (isObject) {
    if (depth == 0) {
      next = Ctx::Root;
    } else if (cur == Ctx::ItemsArr) {
      next = Ctx::Item;
      ++itemIndex;
      itemId[0] = '\0';
      itemTitle[0] = '\0';
      itemGrey = false;
      itemPages = 0;
      itemCodes = 0;
      codesBefore = 0;
    } else if (cur == Ctx::PagesArr) {
      next = Ctx::Page;
      recordItem[0] = '\0';
      recordItemKnown = false;
      recordPage = -1;
      recordMatches = false;
    } else if (cur == Ctx::Root && keyIs("panel")) {
      next = Ctx::Panel;
      root_.panel.present = true;
    } else if (cur == Ctx::Page && keyIs("levels")) {
      next = Ctx::Levels;
    } else if (cur == Ctx::Levels) {
      Level level = Level::Fit;
      if (levelFromKey(key, level)) {
        next = Ctx::LevelObj;
        levelInPlay = level;
        levelKnown = true;
      } else {
        // A level this firmware does not know. Skipped, not an error.
        levelKnown = false;
      }
    } else if (cur == Ctx::LevelObj && (keyIs("pageImage") || keyIs("greyPlanes") || keyIs("greyPageImage"))) {
      next = Ctx::PageImage;
      if (mode == Mode::ChunkPage && levelKnown && pageWanted() && levelInPlay == wantLevel) {
        PageImageSpec* slot = keyIs("pageImage")    ? &result.pageImage
                              : keyIs("greyPlanes") ? &result.greyPlanes
                                                    : &result.greyImage;
        *slot = PageImageSpec{};
        slot->present = true;
        wantedImage = slot;
      }
    } else if (cur == Ctx::AssetsArr) {
      next = Ctx::Asset;
      assetId[0] = '\0';
      assetCol = 0;
      assetRow = 0;
    } else if (cur == Ctx::CodesArr) {
      next = Ctx::Code;
      // codesSeen is the cursor as well as the count: the object opening here is
      // the codesSeen-th code of the wanted item in this chunk.
      if (mode == Mode::ChunkCode && pageWanted() && codesSeen == wantCodeInRun) {
        code_ = CodeEntry{};
        code_.present = true;
        inWantedCode = true;
      }
    }
  } else {
    if (cur == Ctx::Root && keyIs("lists")) {
      next = Ctx::ListsArr;
    } else if (cur == Ctx::ListsArr) {
      next = Ctx::ListPair;
      tuplePos = 0;
      tupleId[0] = '\0';
    } else if (cur == Ctx::Root && keyIs("items")) {
      next = Ctx::ItemsArr;
      itemIndex = -1;
    } else if (cur == Ctx::Item && keyIs("runs")) {
      next = Ctx::RunsArr;
    } else if (cur == Ctx::RunsArr) {
      next = Ctx::Run;
      tuplePos = 0;
      tupleId[0] = '\0';
      tupleNum[0] = tupleNum[1] = tupleNum[2] = 0;
    } else if (cur == Ctx::Root && keyIs("pages")) {
      next = Ctx::PagesArr;
    } else if (cur == Ctx::LevelObj && keyIs("assets")) {
      next = Ctx::AssetsArr;
    } else if (cur == Ctx::Page && keyIs("codes")) {
      next = Ctx::CodesArr;
    }
  }

  push(next);
  key[0] = '\0';
}

void ManifestParser::onContainerEnd() {
  if (extraDepth > 0) {
    --extraDepth;
    return;
  }
  if (depth == 0) return;

  const Ctx closing = stack[--depth];
  switch (closing) {
    case Ctx::ListPair:
      commitPair();
      break;
    case Ctx::Run:
      commitRun();
      break;
    case Ctx::Item:
      commitItem();
      break;
    case Ctx::Page:
      ++pageRecordsSeen_;
      break;
    case Ctx::Asset:
      commitAsset();
      break;
    case Ctx::PageImage:
      // A page image whose assetId is not 16 hex characters is no page image:
      // the id is what becomes a path, and buildAssetPath refuses it anyway.
      if (wantedImage != nullptr && !isValidAssetId(wantedImage->assetId)) *wantedImage = PageImageSpec{};
      wantedImage = nullptr;
      break;
    case Ctx::Code:
      commitCode();
      break;
    default:
      break;
  }
  key[0] = '\0';
}

void ManifestParser::commitPair() {
  // [listId, itemCount]. A pair whose id is not a file id is a broken root, not
  // a list page to skip: skipping would renumber every later document.
  uint8_t raw[kManifestFileIdLen];
  if (tuplePos < 2 || !parseManifestFileId(tupleId, raw)) {
    overflowed = true;
    return;
  }
  const uint32_t start = root_.totalItems;
  const uint32_t n = tupleNum[0];
  root_.totalItems += n;
  if (sink_.fn != nullptr) sink_.fn(sink_.ctx, ManifestKind::List, tupleId, n);
  // Overlaps [wantFirst, wantFirst + wantCount)?
  if (wantCount == 0 || n == 0) return;
  if (start + n <= wantFirst || start >= wantFirst + wantCount) return;
  if (root_.refCount >= kMaxListRefs) return;
  ListRef& ref = root_.refs[root_.refCount++];
  std::memcpy(ref.id, tupleId, sizeof(ref.id));
  ref.firstItem = start;
  ref.count = n > 0xFFFFu ? 0xFFFFu : static_cast<uint16_t>(n);
}

void ManifestParser::commitRun() {
  // [chunkId, firstPage, pageCount, codeCount]
  uint8_t raw[kManifestFileIdLen];
  if (tuplePos < 4 || !parseManifestFileId(tupleId, raw)) {
    overflowed = true;
    return;
  }
  if (sink_.fn != nullptr) sink_.fn(sink_.ctx, ManifestKind::Chunk, tupleId, tupleNum[1]);
  if (itemIndex != static_cast<int>(wantLocal)) return;
  const uint32_t first = tupleNum[0];
  const uint32_t pages = tupleNum[1];
  const uint32_t codes = tupleNum[2];
  if (mode == Mode::EntryPage && !entry_.runFound && wantPage >= first && wantPage < first + pages) {
    entry_.runFound = true;
    std::memcpy(entry_.chunkId, tupleId, sizeof(entry_.chunkId));
    entry_.runFirstPage = static_cast<uint16_t>(first);
    entry_.runPageCount = static_cast<uint16_t>(pages);
  }
  if (mode == Mode::EntryCode && !entry_.runFound && wantCode >= codesBefore && wantCode < codesBefore + codes) {
    entry_.runFound = true;
    std::memcpy(entry_.chunkId, tupleId, sizeof(entry_.chunkId));
    entry_.runFirstPage = static_cast<uint16_t>(first);
    entry_.runPageCount = static_cast<uint16_t>(pages);
    entry_.codeInRun = static_cast<uint16_t>(wantCode - codesBefore);
  }
  codesBefore += codes;
}

void ManifestParser::commitItem() {
  ++seen;
  if (!isValidAssetId(itemId)) ++invalidItemIds_;
  const uint16_t local = static_cast<uint16_t>(itemIndex);
  if (mode == Mode::ListItems) {
    if (out != nullptr && local >= lo && local < hi) {
      ItemEntry& row = out[local - lo];
      std::memcpy(row.title, itemTitle, sizeof(itemTitle));
      row.pageCount = itemPages;
      row.codeCount = itemCodes;
      ++stored;
    }
    return;
  }
  if ((mode == Mode::EntryPage || mode == Mode::EntryCode) && local == wantLocal) {
    entry_.found = isValidAssetId(itemId);
    std::memcpy(entry_.itemId, itemId, sizeof(itemId));
    std::memcpy(entry_.title, itemTitle, sizeof(itemTitle));
    entry_.grey = itemGrey;
    entry_.pageCount = itemPages;
    entry_.codeCount = itemCodes;
  }
}

void ManifestParser::commitAsset() {
  if (mode != Mode::ChunkPage || !levelKnown || !pageWanted()) return;
  if (levelInPlay != wantLevel) return;
  if (assetCol != wantCol || assetRow != wantRow) return;
  if (!isValidAssetId(assetId)) return;
  std::memcpy(result.assetId, assetId, sizeof(result.assetId));
  result.assetFound = true;
}

void ManifestParser::commitCode() {
  if (inWantedCode) {
    // The id becomes a path. Same 16-hex rule as everywhere else, and a code that
    // fails it is no code at all rather than one that fails to open later.
    if (!isValidAssetId(code_.assetId)) code_ = CodeEntry{};
    inWantedCode = false;
  }
  if (mode == Mode::ChunkCode && pageWanted() && codesSeen < 0xFFFFu) ++codesSeen;
}

void ManifestParser::onBool(const bool value) {
  // A document's own "grey". Absent means false: a document that asks for no
  // grey gets none (docs/wallet-grey.md).
  if (top() == Ctx::Item && keyIs("grey")) {
    itemGrey = value;
    return;
  }
  if (top() != Ctx::Code || !inWantedCode) return;
  // `verified` is the generator's decode round-trip result. Absent means false.
  if (keyIs("verified")) code_.verified = value;
}

void ManifestParser::onString(const char* value, size_t len) {
  // Every place an asset id can sit, whatever the record: the report of
  // unsealed files must see the ids no browse lookup ever asks for. Exact
  // length first -- copyText cuts a longer string to a valid-looking 16.
  if (mode == Mode::ChunkAssets && assetSink_.fn != nullptr && keyIs("assetId") && len == kAssetIdLen &&
      (top() == Ctx::Asset || top() == Ctx::PageImage || top() == Ctx::Code)) {
    char id[kAssetIdBufBytes];
    std::memcpy(id, value, kAssetIdLen);
    id[kAssetIdLen] = '\0';
    if (isValidAssetId(id)) assetSink_.fn(assetSink_.ctx, id);
  }
  switch (top()) {
    case Ctx::ListPair:
    case Ctx::Run:
      if (tuplePos == 0) copyText(tupleId, sizeof(tupleId), value, len);
      ++tuplePos;
      break;
    case Ctx::Item:
      if (keyIs("title")) copyText(itemTitle, sizeof(itemTitle), value, len);
      if (keyIs("id")) copyText(itemId, sizeof(itemId), value, len);
      break;
    case Ctx::Page:
      if (keyIs("item")) {
        copyText(recordItem, sizeof(recordItem), value, len);
        recordItemKnown = true;
        decideRecord();
      }
      break;
    case Ctx::Panel:
      if (keyIs("name")) copyText(root_.panel.name, sizeof(root_.panel.name), value, len);
      break;
    case Ctx::Asset:
      if (keyIs("assetId")) copyText(assetId, sizeof(assetId), value, len);
      break;
    case Ctx::PageImage:
      if (wantedImage != nullptr && keyIs("assetId")) {
        copyText(wantedImage->assetId, sizeof(wantedImage->assetId), value, len);
      }
      break;
    case Ctx::Code:
      // `payload` is read by nobody on purpose (WalletAsset.h, CodeEntry). It is
      // also the one field here that can be longer than the parser's 512-byte
      // token buffer, and an overlong string is dropped without a callback
      // (StreamingJsonParser.cpp:226-249) -- so a 700-character boarding-pass
      // payload costs this parser nothing and breaks nothing.
      if (!inWantedCode) break;
      if (keyIs("id")) copyText(code_.id, sizeof(code_.id), value, len);
      if (keyIs("symbology")) copyText(code_.symbology, sizeof(code_.symbology), value, len);
      if (keyIs("assetId")) copyText(code_.assetId, sizeof(code_.assetId), value, len);
      if (keyIs("sha256")) copyText(code_.sha256, sizeof(code_.sha256), value, len);
      break;
    default:
      break;
  }
}

void ManifestParser::onNumber(const char* value, size_t len) {
  (void)len;
  switch (top()) {
    case Ctx::ListPair:
    case Ctx::Run:
      if (tuplePos >= 1 && tuplePos <= 3) tupleNum[tuplePos - 1] = toU32(value);
      ++tuplePos;
      break;
    case Ctx::Root:
      if (keyIs("formatVersion")) root_.formatVersion = toU32(value);
      if (keyIs("walletVersion")) root_.walletVersion = toU32(value);
      break;
    case Ctx::Panel: {
      const uint32_t n = toU32(value);
      if (keyIs("width")) root_.panel.width = static_cast<uint16_t>(n);
      if (keyIs("height")) root_.panel.height = static_cast<uint16_t>(n);
      if (keyIs("rowBytes")) root_.panel.rowBytes = static_cast<uint16_t>(n);
      if (keyIs("assetBytes")) root_.panel.assetBytes = n;
      break;
    }
    case Ctx::Item: {
      const uint32_t n = toU32(value);
      const uint16_t small = n > 0xFFFFu ? 0xFFFFu : static_cast<uint16_t>(n);
      if (keyIs("pageCount")) itemPages = small;
      if (keyIs("codeCount")) itemCodes = small;
      break;
    }
    case Ctx::Page:
      if (keyIs("page")) {
        const uint32_t n = toU32(value);
        recordPage = n > 0x7FFFFFFFu ? -1 : static_cast<int32_t>(n);
        decideRecord();
      }
      break;
    case Ctx::LevelObj:
      // Grids are read for the requested page only.
      if (mode == Mode::ChunkPage && levelKnown && pageWanted()) {
        const uint8_t slot = static_cast<uint8_t>(levelInPlay);
        if (slot < kLevelCount) {
          const uint32_t n = toU32(value);
          const uint8_t clamped = n > 255 ? 255 : static_cast<uint8_t>(n);
          if (keyIs("cols")) result.grid[slot].cols = clamped;
          if (keyIs("rows")) result.grid[slot].rows = clamped;
          if (keyIs("defaultTileX")) result.grid[slot].defaultCol = clamped;
          if (keyIs("defaultTileY")) result.grid[slot].defaultRow = clamped;
        }
      }
      break;
    case Ctx::Asset:
      if (keyIs("col")) assetCol = static_cast<uint16_t>(toU32(value));
      if (keyIs("row")) assetRow = static_cast<uint16_t>(toU32(value));
      break;
    case Ctx::Code: {
      if (!inWantedCode) break;
      const uint32_t n = toU32(value);
      const uint16_t small = n > 0xFFFFu ? 0xFFFFu : static_cast<uint16_t>(n);
      if (keyIs("moduleSize")) code_.moduleSize = small;
      if (keyIs("quietZone")) code_.quietZone = small;
      if (keyIs("codeWidthPx")) code_.codeWidthPx = small;
      if (keyIs("codeHeightPx")) code_.codeHeightPx = small;
      break;
    }
    case Ctx::PageImage: {
      if (wantedImage == nullptr) break;
      const uint32_t n = toU32(value);
      const uint16_t small = n > 0xFFFFu ? 0xFFFFu : static_cast<uint16_t>(n);
      if (keyIs("nativeWidth")) wantedImage->nativeWidth = small;
      if (keyIs("nativeHeight")) wantedImage->nativeHeight = small;
      if (keyIs("rowBytes")) wantedImage->rowBytes = small;
      if (keyIs("rawLen")) wantedImage->rawLen = n;
      if (keyIs("windowStepX")) wantedImage->windowStepX = small;
      if (keyIs("windowStepY")) wantedImage->windowStepY = small;
      if (keyIs("focalX")) wantedImage->focalX = small;
      if (keyIs("focalY")) wantedImage->focalY = small;
      break;
    }
    default:
      break;
  }
}

}  // namespace wallet
