add_executable(MapTransferTest
  MapTransferDecideTest.cpp
  # The host-task/activity-task handshake (T-2104). Header-only, two real
  # threads; the device binds the same gate to millis() and vTaskDelay.
  MapTransferGateTest.cpp
  # The finished file swapped in without a moment of neither (T-2113). A fake
  # card, because a failed rename is not something a board can be asked for.
  MapTransferReplaceTest.cpp
)

# MapTransferDecide.h and MapTransferPath.h only. Both are header-only and pure
# -- no Arduino, no NimBLE, no HalStorage, no renderer -- which is the whole
# point of T-2106: the receiver's decisions had to leave the .cpp before
# anything on the host could ask them a question.
target_include_directories(MapTransferTest PRIVATE
  ${REPO_ROOT}/src/activities/map
)

target_link_libraries(MapTransferTest PRIVATE
  crosspoint_test_common
  GTest::gtest_main
)

gtest_discover_tests(MapTransferTest)
