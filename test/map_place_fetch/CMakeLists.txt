add_executable(MapPlaceFetchTest
  MapPlaceFetchTest.cpp
)

target_include_directories(MapPlaceFetchTest PRIVATE
  ${REPO_ROOT}/src/activities/map
)

target_link_libraries(MapPlaceFetchTest PRIVATE
  crosspoint_test_common
  GTest::gtest_main
)

gtest_discover_tests(MapPlaceFetchTest)
