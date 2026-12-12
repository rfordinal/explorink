add_executable(TempReadingTest
  TempReadingTest.cpp
)

target_include_directories(TempReadingTest PRIVATE
  ${REPO_ROOT}/src
)

target_link_libraries(TempReadingTest PRIVATE GTest::gtest_main)
gtest_discover_tests(TempReadingTest)
