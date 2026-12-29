#include "MapPlaceSearch.h"

#include <cmath>
#include <cstring>

#include "MapProjection.h"
#include "PinGeo.h"

namespace {

// The same settlement sits in the z11 tile and the z12 tile over it, each
// rounded to whole metres from its own tile corner. Anything closer than this
// under one name is that settlement again and not a second one.
constexpr int32_t kSamePlaceMercM = 100;

// Between a tile and a name list the reach is longer: a mapper moves a village node
// now and then, and the two were not made on one day (160 m for Žlkovce on
// 2026-12-29). Never inside one kind of file: the lists around Bratislava hold nine
// pairs of one name less than 1,000 m apart, some of them two villages.
constexpr int32_t kSameSettlementMercM = 1000;

// Importance across the three sources, one scale: settlements in their own order,
// then landmarks, then useful places, then the landmark categories that are only
// a name (guideposts, localities). A guidepost repeats the name of whatever it
// points at, so above the hut it would hide the hut. Not the .tip format's own
// `rank`, which orders records inside one category and means nothing across them
// (docs/point-file-spec.md in the parent repo, "rank is writer-defined").
uint8_t importance(const MapPlaceSearch::Hit& hit) {
  switch (hit.source) {
    case MapPlaceSearch::Source::Settlement:
      return hit.rank < 9 ? hit.rank : 9;
    case MapPlaceSearch::Source::Landmark:
      return hit.category < kLandmarkCategoryCount && kLandmarkTextOnly[hit.category] ? 12 : 10;
    case MapPlaceSearch::Source::Useful:
      return 11;
  }
  return 255;
}

// Which point records a name search looks at. Transport is left out: a stop is
// named after its town, so "pezin" listed Pezinok once and fifteen bus stops
// under it (measured on the local mirror, 2026-12-28). `Useful places` is where
// a rider looks for a stop.
bool searchable(const MapPointReader::Record& record) {
  if (record.nameLen == 0) return false;
  if (record.kind == MapPointKind::Landmark) return true;
  return record.kind == MapPointKind::Safety && record.category != static_cast<uint8_t>(MapSafetyCategory::Transport);
}

// Strictly better, so equal hits keep the order they were found in.
bool betterThan(const MapPlaceSearch::Hit& a, const MapPlaceSearch::Hit& b) {
  if (a.match != b.match) return a.match < b.match;
  const uint8_t ia = importance(a);
  const uint8_t ib = importance(b);
  if (ia != ib) return ia < ib;
  if (a.metres != b.metres) return a.metres < b.metres;
  return std::strcmp(a.name, b.name) < 0;
}

bool samePlace(const MapPlaceSearch::Hit& a, const MapPlaceSearch::Hit& b) {
  if (a.source != b.source || a.category != b.category) return false;
  const bool twoBuilds = a.source == MapPlaceSearch::Source::Settlement && a.rank == b.rank && a.listed != b.listed;
  const int64_t near = twoBuilds ? kSameSettlementMercM : kSamePlaceMercM;
  const int64_t dx = static_cast<int64_t>(a.mercX) - b.mercX;
  const int64_t dy = static_cast<int64_t>(a.mercY) - b.mercY;
  if (dx > near || dx < -near || dy > near || dy < -near) return false;
  return std::strcmp(a.name, b.name) == 0;
}

// Copies a name, cutting on a code point boundary: half of a UTF-8 letter draws
// as a replacement glyph at the end of the row.
void copyName(char* out, size_t cap, const char* in) {
  size_t len = std::strlen(in);
  if (len >= cap) {
    len = cap - 1;
    while (len > 0 && (static_cast<uint8_t>(in[len]) & 0xC0) == 0x80) --len;
  }
  std::memcpy(out, in, len);
  out[len] = '\0';
}

}  // namespace

MapPlaceSearch::MapPlaceSearch(IFileSource& file) : file_(file) {}

bool MapPlaceSearch::begin(const Config& config) {
  char folded[kMaxQueryBytes];
  if (MapNameFold::fold(config.query, folded, sizeof(folded)) < kMinQueryBytes) return false;
  std::memcpy(query_, folded, sizeof(query_));
  // A search may be dropped in the middle of a file and begun again.
  if (shard_.isOpen()) endShard(true);
  if (list_.isOpen()) endList(true);
  hasOrigin_ = config.hasOrigin;
  originLatE7_ = config.originLatE7;
  originLonE7_ = config.originLonE7;
  hitCount_ = 0;
  truncated_ = false;
  filesRead_ = 0;
  filesFailed_ = 0;
  namesRead_ = 0;
  bytesRead_ = 0;
  return true;
}

MapNameFold::Match MapPlaceSearch::matchName(const char* name) {
  MapNameFold::fold(name, folded_, sizeof(folded_));
  return MapNameFold::match(folded_, query_);
}

void MapPlaceSearch::offer(Hit& candidate, const char* name) {
  copyName(candidate.name, sizeof(candidate.name), name);

  size_t same = 0;
  while (same < hitCount_ && !samePlace(hits_[same], candidate)) ++same;
  if (same == hitCount_ && hitCount_ == kMaxHits) {
    // Two letters match thousands of names in the lists, and a position costs
    // software floating point on a C3. A name that loses on the first two rules
    // loses wherever it is.
    const Hit& last = hits_[kMaxHits - 1];
    if (candidate.match > last.match || (candidate.match == last.match && importance(candidate) > importance(last))) {
      truncated_ = true;
      return;
    }
  }

  double lat = 0.0;
  double lon = 0.0;
  MapProjection::mercToLonLat(candidate.mercX, candidate.mercY, lat, lon);
  candidate.latE7 = static_cast<int32_t>(std::lround(lat * 1e7));
  candidate.lonE7 = static_cast<int32_t>(std::lround(lon * 1e7));
  candidate.metres =
      hasOrigin_ ? PinGeo::distanceM(originLatE7_, originLonE7_, candidate.latE7, candidate.lonE7) : kNoDistance;

  if (same < hitCount_) {
    // OSM may carry a town node and a district node of one name on one spot.
    // The list wants the more important reading of it, once.
    if (!betterThan(candidate, hits_[same])) return;
    for (size_t j = same + 1; j < hitCount_; ++j) hits_[j - 1] = hits_[j];
    --hitCount_;
  }

  size_t at = hitCount_;
  while (at > 0 && betterThan(candidate, hits_[at - 1])) --at;
  if (hitCount_ == kMaxHits) {
    truncated_ = true;
    if (at == kMaxHits) return;
    --hitCount_;
  }
  for (size_t j = hitCount_; j > at; --j) hits_[j] = hits_[j - 1];
  hits_[at] = candidate;
  ++hitCount_;
}

bool MapPlaceSearch::scanPlaces(bool collect, bool& matched) {
  matched = false;
  // The second pass may skip the sum: it is only ever run on a layer the first
  // pass read to the end and passed.
  if (!tile_.beginLayer(MapTileReader::Layer::Places, /*skipCrc32=*/collect)) return true;  // no names here

  char name[kReadNameBytes];
  MapTileReader::PlaceHeader header;
  while (tile_.readPlaceHeader(header)) {
    if (!tile_.readPlaceName(header, name, sizeof(name))) return false;
    if (!collect) ++namesRead_;
    const MapNameFold::Match match = matchName(name);
    if (match == MapNameFold::Match::None) continue;
    matched = true;
    if (!collect) continue;

    Hit hit;
    hit.source = Source::Settlement;
    hit.rank = header.rank;
    hit.match = match;
    // Tile-local y grows south from the tile's north edge, Mercator y grows
    // north (MapProjection::projectTileLocal).
    const int32_t unit = static_cast<int32_t>(1) << tile_.coordShift();
    hit.mercX = tile_.originX() + header.x * unit;
    hit.mercY = tile_.originY() - header.y * unit;
    offer(hit, name);
  }
  return collect || tile_.layerCheck() == MapTileReader::LayerCheck::Passed;
}

bool MapPlaceSearch::scanTile(const char* path) {
  ++filesRead_;
  if (!tile_.open(file_, path)) {
    ++filesFailed_;
    return false;
  }
  bool matched = false;
  bool ok = scanPlaces(/*collect=*/false, matched);
  if (ok && matched) ok = scanPlaces(/*collect=*/true, matched);
  bytesRead_ += tile_.takeBytesRead();
  tile_.close();
  if (!ok) ++filesFailed_;
  return ok;
}

bool MapPlaceSearch::beginShard(const char* path) {
  ++filesRead_;
  if (!shard_.open(file_, path)) {
    ++filesFailed_;
    return false;
  }
  if (!shard_.beginBody()) {
    endShard(false);
    return false;
  }
  poolScan_.begin(query_, shard_.namesLen());
  inBody_ = true;
  return true;
}

MapPlaceSearch::FileStep MapPlaceSearch::endShard(bool ok) {
  bytesRead_ += shard_.bytesRead();
  shard_.close();
  inBody_ = false;
  if (ok) return FileStep::Done;
  ++filesFailed_;
  return FileStep::Failed;
}

MapPlaceSearch::FileStep MapPlaceSearch::step() {
  if (list_.isOpen()) return stepList();
  if (shard_.isOpen()) return stepShard();
  return FileStep::Failed;
}

MapPlaceSearch::FileStep MapPlaceSearch::stepShard() {
  if (!inBody_) return stepRecords();

  MapPointReader::PoolBytes pool;
  const MapPointReader::BodyStep step = shard_.nextBody(pool);
  if (pool.len > 0) poolScan_.feed(pool.bytes, pool.len, pool.offset);
  switch (step) {
    case MapPointReader::BodyStep::More:
      return FileStep::More;
    case MapPointReader::BodyStep::Failed:
      return endShard(false);
    case MapPointReader::BodyStep::Passed:
      break;
  }
  // The checksum holds, so what the records say from here on may be offered.
  inBody_ = false;
  poolScan_.finish();
  if (!poolScan_.any()) return endShard(true);
  if (!shard_.beginRecords()) return endShard(false);
  return FileStep::More;
}

MapPlaceSearch::FileStep MapPlaceSearch::stepRecords() {
  // Records first, their names after: readName() drops the record buffer, so a
  // name read in the middle of it would cost the buffer once per name.
  MapPointReader::Record wanted[kStepNames];
  size_t count = 0;
  bool more = true;
  for (size_t i = 0; more && i < kStepRecords && count < kStepNames; ++i) {
    MapPointReader::Record& record = wanted[count];
    more = shard_.nextRecord(record);
    if (more && searchable(record) && poolScan_.mayMatch(record.nameOffset, record.nameLen)) ++count;
  }

  char name[kReadNameBytes];
  for (size_t i = 0; i < count; ++i) {
    const MapPointReader::Record& record = wanted[i];
    if (!shard_.readName(record, name, sizeof(name))) return endShard(false);
    ++namesRead_;
    const MapNameFold::Match match = matchName(name);
    if (match == MapNameFold::Match::None) continue;

    Hit hit;
    hit.source = record.kind == MapPointKind::Landmark ? Source::Landmark : Source::Useful;
    hit.category = record.category;
    hit.flags = record.flags;
    hit.match = match;
    hit.mercX = record.x;
    hit.mercY = record.y;
    offer(hit, name);
  }
  if (more) return FileStep::More;
  return endShard(shard_.recordsRead() == shard_.pointCount());
}

bool MapPlaceSearch::scanShard(const char* path) {
  if (!beginShard(path)) return false;
  FileStep last = FileStep::More;
  while (last == FileStep::More) last = step();
  return last == FileStep::Done;
}

bool MapPlaceSearch::beginList(const char* path) {
  ++filesRead_;
  if (!list_.open(file_, path)) {
    ++filesFailed_;
    return false;
  }
  for (size_t i = 0; i < hitCount_; ++i) hitsBefore_[i] = hits_[i];
  hitCountBefore_ = hitCount_;
  truncatedBefore_ = truncated_;
  return true;
}

MapPlaceSearch::FileStep MapPlaceSearch::endList(bool ok) {
  bytesRead_ += list_.bytesRead();
  list_.close();
  if (ok) return FileStep::Done;
  for (size_t i = 0; i < hitCountBefore_; ++i) hits_[i] = hitsBefore_[i];
  hitCount_ = hitCountBefore_;
  truncated_ = truncatedBefore_;
  ++filesFailed_;
  return FileStep::Failed;
}

// One read of the card and the names in it, about fifty.
MapPlaceSearch::FileStep MapPlaceSearch::stepList() {
  char name[kReadNameBytes];
  MapNameListReader::Record record;
  for (;;) {
    switch (list_.next(record)) {
      case MapNameListReader::Step::Refill:
        return FileStep::More;
      case MapNameListReader::Step::Passed:
        return endList(true);
      case MapNameListReader::Step::Failed:
        return endList(false);
      case MapNameListReader::Step::Record:
        break;
    }
    const size_t len = record.nameLen < sizeof(name) - 1 ? record.nameLen : sizeof(name) - 1;
    std::memcpy(name, record.name, len);
    name[len] = '\0';
    ++namesRead_;
    const MapNameFold::Match match = matchName(name);
    if (match == MapNameFold::Match::None) continue;

    Hit hit;
    hit.source = Source::Settlement;
    // 4 is a place of no rank, and so is every kind this build does not know.
    hit.rank = record.kind < 4 ? record.kind : 4;
    hit.listed = true;
    hit.match = match;
    hit.mercX = record.x;
    hit.mercY = record.y;
    offer(hit, name);
  }
}

bool MapPlaceSearch::scanList(const char* path) {
  if (!beginList(path)) return false;
  FileStep last = FileStep::More;
  while (last == FileStep::More) last = step();
  return last == FileStep::Done;
}
