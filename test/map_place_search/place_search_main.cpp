// place_search <card root> <query> [lat lon] -- the device's own search over a
// whole tree of tiles, on the host. Prints the list a rider would see and what
// it cost to read.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>

#include "MapPlaceSearch.h"
#include "StdioFileSource.h"

int main(int argc, char** argv) {
  if (argc < 3) {
    std::fprintf(stderr, "usage: %s <card root> <query> [lat lon]\n", argv[0]);
    return 2;
  }
  namespace fs = std::filesystem;
  const fs::path root = argv[1];
  StdioFileSource file;
  auto search = std::make_unique<MapPlaceSearch>(file);
  MapPlaceSearch::Config config;
  config.query = argv[2];
  if (argc >= 5) {
    config.hasOrigin = true;
    config.originLatE7 = static_cast<int32_t>(std::atof(argv[3]) * 1e7);
    config.originLonE7 = static_cast<int32_t>(std::atof(argv[4]) * 1e7);
  }
  if (!search->begin(config)) {
    std::fprintf(stderr, "query too short\n");
    return 1;
  }
  const auto started = std::chrono::steady_clock::now();
  for (const char* dir : {"names/7", "base/11", "base/12", "points/10"}) {
    if (!fs::exists(root / dir)) continue;
    for (const auto& entry : fs::recursive_directory_iterator(root / dir)) {
      if (entry.path().extension() == ".tin") search->scanList(entry.path().c_str());
      if (entry.path().extension() == ".tib") search->scanTile(entry.path().c_str());
      if (entry.path().extension() == ".tip") search->scanShard(entry.path().c_str());
    }
  }
  const auto ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
  for (size_t i = 0; i < search->hitCount(); ++i) {
    const auto& hit = search->hit(i);
    std::printf("%2zu  %-34s source %d rank %d category %d  %.4f %.4f  %.1f km\n", i, hit.name,
                static_cast<int>(hit.source), hit.rank, hit.category, hit.latE7 / 1e7, hit.lonE7 / 1e7,
                hit.metres == MapPlaceSearch::kNoDistance ? -1.0 : hit.metres / 1000.0);
  }
  std::printf("%zu hits%s, %u files (%u failed), %u names, %u bytes, %lld ms, object %zu bytes\n", search->hitCount(),
              search->truncated() ? " and more" : "", search->filesRead(), search->filesFailed(), search->namesRead(),
              search->bytesRead(), static_cast<long long>(ms), sizeof(MapPlaceSearch));
  return 0;
}
