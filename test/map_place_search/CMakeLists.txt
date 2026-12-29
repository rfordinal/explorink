add_executable(MapPlaceSearchTest
  MapPlaceSearchTest.cpp
  ${REPO_ROOT}/src/activities/map/MapNameListReader.cpp
  ${REPO_ROOT}/src/activities/map/MapPlaceSearch.cpp
  ${REPO_ROOT}/src/activities/map/MapPointReader.cpp
  ${REPO_ROOT}/src/activities/map/MapProjection.cpp
  ${REPO_ROOT}/src/activities/map/MapTileReader.cpp
  ${REPO_ROOT}/src/activities/map/PinGeo.cpp
)

target_include_directories(MapPlaceSearchTest PRIVATE
  ${REPO_ROOT}/src/activities/map
  ${REPO_ROOT}/test/map_preview
)

# Rewritten by fixtures/make_fixtures.py, from the tile generator's own writer.
target_compile_definitions(MapPlaceSearchTest PRIVATE
  PLACE_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures"
)

target_link_libraries(MapPlaceSearchTest PRIVATE
  crosspoint_test_common
  GTest::gtest_main
)

gtest_discover_tests(MapPlaceSearchTest)

# Host tool, not a test: the same search over a whole card tree, for timing and
# for reading what a query really returns (docs/place-search.md).
add_executable(place_search
  place_search_main.cpp
  ${REPO_ROOT}/src/activities/map/MapNameListReader.cpp
  ${REPO_ROOT}/src/activities/map/MapPlaceSearch.cpp
  ${REPO_ROOT}/src/activities/map/MapPointReader.cpp
  ${REPO_ROOT}/src/activities/map/MapProjection.cpp
  ${REPO_ROOT}/src/activities/map/MapTileReader.cpp
  ${REPO_ROOT}/src/activities/map/PinGeo.cpp
)
target_include_directories(place_search PRIVATE
  ${REPO_ROOT}/src/activities/map
  ${REPO_ROOT}/test/map_preview
)

add_executable(MapCardWalkTest
  MapCardWalkTest.cpp
  ${REPO_ROOT}/src/activities/map/HalFileSource.cpp
  ${REPO_ROOT}/src/activities/map/MapCardWalk.cpp
)
# The stub stands in for lib/hal's HalStorage.h.
target_include_directories(MapCardWalkTest BEFORE PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/stub
  ${REPO_ROOT}/src/activities/map
)
target_link_libraries(MapCardWalkTest PRIVATE
  crosspoint_test_common
  GTest::gtest_main
)
gtest_discover_tests(MapCardWalkTest)
