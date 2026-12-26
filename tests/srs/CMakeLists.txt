add_executable(test_srs_protocol
    test_rtcp.cpp
    test_rtp.cpp
    test_sdp.cpp
)
target_include_directories(test_srs_protocol PRIVATE
    "${PROJECT_SOURCE_DIR}/protocol/Rtsp" "${PROJECT_SOURCE_DIR}/protocol/Rtcp")
target_link_libraries(test_srs_protocol PRIVATE Rtcp Interleaved GTest::gtest_main)
add_test(NAME test_srs_protocol COMMAND test_srs_protocol)
set_tests_properties(test_srs_protocol PROPERTIES TIMEOUT 30 LABELS "srs;protocol")
add_custom_target(check_srs
    COMMAND "${CMAKE_CTEST_COMMAND}" -C "$<CONFIG>" -L "^srs$" --output-on-failure
    WORKING_DIRECTORY "${CMAKE_BINARY_DIR}"
    DEPENDS test_srs_protocol test_srs_webrtc
    USES_TERMINAL VERBATIM)
