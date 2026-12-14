add_executable(HomeKeyRecogniserTest
  HomeKeyRecogniserTest.cpp
)

target_include_directories(HomeKeyRecogniserTest PRIVATE
  ${REPO_ROOT}/src
)

target_link_libraries(HomeKeyRecogniserTest PRIVATE
  GTest::gtest_main
)

gtest_discover_tests(HomeKeyRecogniserTest)
