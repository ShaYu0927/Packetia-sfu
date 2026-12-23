get_filename_component(PACKETIA_SDP_TEST_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
add_executable(test_sdp_parser test_sdp_parser.cpp
    "${PACKETIA_SDP_TEST_ROOT}/src/sdp/Sdp.cpp"
    "${PACKETIA_SDP_TEST_ROOT}/src/sdp/SdpMode.cpp"
    "${PACKETIA_SDP_TEST_ROOT}/src/sdp/SdpUtil.cpp"
    "${PACKETIA_SDP_TEST_ROOT}/src/sdp/SdpWebRtc.cpp")
target_compile_features(test_sdp_parser PRIVATE cxx_std_17)
target_include_directories(test_sdp_parser PRIVATE
    "${PACKETIA_SDP_TEST_ROOT}/src/sdp")
add_test(NAME test_sdp_parser COMMAND test_sdp_parser)
set_tests_properties(test_sdp_parser PROPERTIES TIMEOUT 20)

add_executable(test_sdp_codec test_sdp_codec.cpp
    "${PACKETIA_SDP_TEST_ROOT}/src/sdp/Sdp.cpp"
    "${PACKETIA_SDP_TEST_ROOT}/src/sdp/SdpMode.cpp"
    "${PACKETIA_SDP_TEST_ROOT}/src/sdp/SdpUtil.cpp"
    "${PACKETIA_SDP_TEST_ROOT}/src/sdp/SdpWebRtc.cpp"
    "${PACKETIA_SDP_TEST_ROOT}/src/sdp/SdpCodec.cpp")
target_compile_features(test_sdp_codec PRIVATE cxx_std_17)
target_include_directories(test_sdp_codec PRIVATE
    "${PACKETIA_SDP_TEST_ROOT}/src/sdp")
add_test(NAME test_sdp_codec COMMAND test_sdp_codec)
set_tests_properties(test_sdp_codec PROPERTIES TIMEOUT 20)

add_executable(test_sdp_negotiator test_sdp_negotiator.cpp
    "${PACKETIA_SDP_TEST_ROOT}/src/sdp/Sdp.cpp"
    "${PACKETIA_SDP_TEST_ROOT}/src/sdp/SdpMode.cpp"
    "${PACKETIA_SDP_TEST_ROOT}/src/sdp/SdpUtil.cpp"
    "${PACKETIA_SDP_TEST_ROOT}/src/sdp/SdpWebRtc.cpp"
    "${PACKETIA_SDP_TEST_ROOT}/src/sdp/SdpCodec.cpp"
    "${PACKETIA_SDP_TEST_ROOT}/src/sdp/SdpNegotiator.cpp"
    "${PACKETIA_SDP_TEST_ROOT}/src/sdp/MediaProcessUnit.cpp"
    "${PACKETIA_SDP_TEST_ROOT}/src/sdp/RtpCodecUnit.cpp"
    "${PACKETIA_SDP_TEST_ROOT}/src/sdp/RtpExtensionUnit.cpp"
    "${PACKETIA_SDP_TEST_ROOT}/src/sdp/SdpSessionNegotiation.cpp"
    "${PACKETIA_SDP_TEST_ROOT}/src/sdp/SdpMediaNegotiation.cpp")
target_compile_features(test_sdp_negotiator PRIVATE cxx_std_17)
target_include_directories(test_sdp_negotiator PRIVATE "${PACKETIA_SDP_TEST_ROOT}/src/sdp")
add_test(NAME test_sdp_negotiator COMMAND test_sdp_negotiator)
set_tests_properties(test_sdp_negotiator PROPERTIES TIMEOUT 20)

add_executable(test_sdp_media_process test_sdp_media_process.cpp)
target_link_libraries(test_sdp_media_process PRIVATE Interleaved GTest::gtest_main)
add_test(NAME test_sdp_media_process COMMAND test_sdp_media_process)

add_executable(test_datagram_transport
    test_datagram_protocol_classifier.cpp
    test_rtmp_transport.cpp
    test_webrtc_transport.cpp
    test_webrtc_udp_mux.cpp
    test_udp_send_queue.cpp
    test_network_lifecycle.cpp
)

target_link_libraries(test_datagram_transport
    PRIVATE
        "$<$<PLATFORM_ID:Linux>:-Wl,--start-group>"
        network
        WebRtc
        Rtmp
        utils
        LOGGER
        "$<$<PLATFORM_ID:Linux>:-Wl,--end-group>"
        GTest::gtest
        GTest::gtest_main
)

add_test(NAME test_datagram_transport COMMAND test_datagram_transport)
set_tests_properties(test_datagram_transport PROPERTIES TIMEOUT 30)

add_executable(test_tls_transport test_tls_transport.cpp)
target_link_libraries(test_tls_transport PRIVATE
    "$<$<PLATFORM_ID:Linux>:-Wl,--start-group>"
    network utils LOGGER
    "$<$<PLATFORM_ID:Linux>:-Wl,--end-group>"
    OpenSSL::SSL GTest::gtest GTest::gtest_main)
add_test(NAME test_tls_transport COMMAND test_tls_transport)
set_tests_properties(test_tls_transport PROPERTIES TIMEOUT 30)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux" OR APPLE)
    add_subdirectory(Posix)
endif()

add_executable(test_webrtc_session test_webrtc_session.cpp)
target_link_libraries(test_webrtc_session PRIVATE WebRtc Interleaved)
add_test(NAME test_webrtc_session COMMAND test_webrtc_session)
set_tests_properties(test_webrtc_session PROPERTIES TIMEOUT 30)

add_executable(test_srs_webrtc test_srs_webrtc.cpp)
target_link_libraries(test_srs_webrtc PRIVATE WebRtc Interleaved GTest::gtest_main)
add_test(NAME test_srs_webrtc COMMAND test_srs_webrtc)
set_tests_properties(test_srs_webrtc PROPERTIES TIMEOUT 30 LABELS "srs;webrtc")

if(PACKETIA_SRTP_AVAILABLE)
    add_executable(test_webrtc_crypto test_webrtc_crypto.cpp)
    target_link_libraries(test_webrtc_crypto PRIVATE WebRtc)
    add_test(NAME test_webrtc_crypto COMMAND test_webrtc_crypto)
    set_tests_properties(test_webrtc_crypto PROPERTIES TIMEOUT 30)
endif()

add_executable(test_webrtc_sdp test_webrtc_sdp.cpp)
target_link_libraries(test_webrtc_sdp PRIVATE WebRtc)
add_test(NAME test_webrtc_sdp COMMAND test_webrtc_sdp)
set_tests_properties(test_webrtc_sdp PROPERTIES TIMEOUT 30)

add_executable(test_webrtc_codec test_webrtc_codec.cpp
    "${CMAKE_CURRENT_SOURCE_DIR}/../../protocol/WebRtc/WebRtcCodec.cpp"
    "${PACKETIA_SDP_TEST_ROOT}/src/sdp/SdpCodec.cpp")
target_compile_features(test_webrtc_codec PRIVATE cxx_std_17)
target_include_directories(test_webrtc_codec PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../protocol/WebRtc"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../src/sdp")
add_test(NAME test_webrtc_codec COMMAND test_webrtc_codec)
set_tests_properties(test_webrtc_codec PROPERTIES TIMEOUT 20)

if(PACKETIA_WITH_LIBWEBSOCKETS)
    add_subdirectory(../websocket/Test websocket)
endif()
