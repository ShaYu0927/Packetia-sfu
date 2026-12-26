add_library(packetia_rtmp_egress STATIC RtmpEgress.cpp RtmpH264Output.cpp)
target_compile_features(packetia_rtmp_egress PUBLIC cxx_std_17)
target_include_directories(packetia_rtmp_egress PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/utils)
target_link_libraries(packetia_rtmp_egress PUBLIC packetia_media_core Rtmp)

if(BUILD_TESTING)
    add_executable(test_rtmp_egress Test/test_rtmp_egress.cpp Test/test_rtmp_wire.cpp)
    target_link_libraries(test_rtmp_egress PRIVATE packetia_rtmp_egress GTest::gtest_main)
    add_test(NAME rtmp_egress COMMAND test_rtmp_egress)
endif()
