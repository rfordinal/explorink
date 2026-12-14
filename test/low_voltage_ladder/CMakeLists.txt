add_executable(LowVoltageLadderTest
  LowVoltageLadderTest.cpp
)

target_include_directories(LowVoltageLadderTest PRIVATE
  ${REPO_ROOT}/src
)

target_link_libraries(LowVoltageLadderTest PRIVATE
  crosspoint_test_common
  GTest::gtest_main
)

gtest_discover_tests(LowVoltageLadderTest)
