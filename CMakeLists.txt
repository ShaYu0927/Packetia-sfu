cmake_minimum_required(VERSION 3.16)
project(Packetia)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

include(CTest)
if(BUILD_TESTING)
  find_package(GTest REQUIRED)
endif()
find_package(OpenSSL REQUIRED)
set(THREADS_PREFER_PTHREAD_FLAG TRUE)
find_package(Threads REQUIRED)

option(PACKETIA_WITH_GRPC "Enable gRPC support for the Agent service" OFF)
if(PACKETIA_WITH_GRPC)
  include(cmake/grpc/PacketiaGrpc.cmake)
  if(BUILD_TESTING)
    add_subdirectory(cmake/grpc/test)
  endif()
endif()

add_subdirectory(monitoring)
add_subdirectory(utils/threading)
add_subdirectory(config)
add_subdirectory(Common/memory)
add_subdirectory(media/types)

option(PACKETIA_WITH_LIBWEBSOCKETS "Build the libwebsockets signaling server" ON)
if(PACKETIA_WITH_LIBWEBSOCKETS)
  add_subdirectory(cmake/libwebsockets)
  add_subdirectory(network/websocket)
endif()

add_compile_definitions(RTP_DEBUG=0)

add_subdirectory(cmake/ffmpeg)

if (NOT WIN32)
  add_compile_options(-fno-omit-frame-pointer)
  add_compile_options(-fno-optimize-sibling-calls)
else()

endif()


include_directories(
    # Project headers use their file names; list module search paths explicitly.
    ${CMAKE_SOURCE_DIR}/config
    ${CMAKE_SOURCE_DIR}/utils
    ${CMAKE_SOURCE_DIR}/monitoring/core
    ${CMAKE_SOURCE_DIR}/log
    ${CMAKE_SOURCE_DIR}/network
    ${CMAKE_SOURCE_DIR}/network/transport
    ${CMAKE_SOURCE_DIR}/network/websocket
    ${CMAKE_SOURCE_DIR}/protocol/Rtsp
    ${CMAKE_SOURCE_DIR}/protocol/Rtsp/Rtp
    ${CMAKE_SOURCE_DIR}/Common
    ${CMAKE_SOURCE_DIR}/src/net
    ${CMAKE_SOURCE_DIR}/protocol/sip
    ${CMAKE_SOURCE_DIR}/protocol/Rtcp
    ${CMAKE_SOURCE_DIR}/protocol/ice
    ${CMAKE_SOURCE_DIR}/protocol/ice/stun
    ${CMAKE_SOURCE_DIR}/protocol/WebRtc
    ${CMAKE_SOURCE_DIR}/protocol/http
    ${CMAKE_SOURCE_DIR}/protocol/turn
    ${CMAKE_SOURCE_DIR}/src/interleaved
    ${CMAKE_SOURCE_DIR}/src/net
    ${CMAKE_SOURCE_DIR}/src/sdp
    ${CMAKE_SOURCE_DIR}/Room
    ${CMAKE_SOURCE_DIR}/Common/CallbackEmitter
    ${CMAKE_SOURCE_DIR}/Common/Depacketizer
    ${CMAKE_SOURCE_DIR}/Common/memory
    ${CMAKE_SOURCE_DIR}/media/endpoint
    ${CMAKE_SOURCE_DIR}/media/core
    ${CMAKE_SOURCE_DIR}/media/track
    ${CMAKE_SOURCE_DIR}/media/types
    ${CMAKE_SOURCE_DIR}/media/routing
    ${CMAKE_SOURCE_DIR}/media/transport
    ${CMAKE_SOURCE_DIR}/media/quality
    ${CMAKE_SOURCE_DIR}/media/quality/bwe
    ${CMAKE_SOURCE_DIR}/media/stats
    ${CMAKE_SOURCE_DIR}/service/core
    ${CMAKE_SOURCE_DIR}/service/Account
    ${CMAKE_SOURCE_DIR}/service/Auth
    ${CMAKE_SOURCE_DIR}/service/Cluster
    ${CMAKE_SOURCE_DIR}/server
    ${CMAKE_SOURCE_DIR}/server/api
    ${CMAKE_SOURCE_DIR}/server/cluster
    ${CMAKE_SOURCE_DIR}/server/Moudle
    ${CMAKE_SOURCE_DIR}/third
)

add_library(network STATIC
    network/TcpSocket.cpp
    network/SocketUtil.cpp
    network/BufferRead.cpp
    network/BufferWrite.cpp
    network/TcpServer.cpp
    network/TcpSession.cpp
    network/TcpConnection.cpp
    utils/Acceptor.cpp
    network/UdpSocket.cpp
    network/UdpServer.cpp
    network/UdpSession.cpp
    network/transport/DatagramProtocolClassifier.cpp
    network/transport/UdpDatagramTransport.cpp
    network/transport/UdpSendQueue.cpp
    network/transport/TlsContext.cpp
    network/transport/TlsTransport.cpp
)

if(PACKETIA_WITH_LIBWEBSOCKETS)
  target_link_libraries(network PUBLIC packetia_websocket)
endif()

add_library(LOGGER STATIC
    log/logger.h
    log/logger.cpp
)

# logger.h starts and joins its worker thread in inline code. Consumers such
# as ICE need the thread dependency as well as LOGGER itself.
target_link_libraries(LOGGER PUBLIC packetia_threads)

add_library(COMMON STATIC
    Common/CallbackEmitter/CallbackEmitter.h
    Common/CallbackEmitter/CallbackEmitter.cpp
    Common/CallbackEmitter/SourceBase.cpp
    Common/CallbackEmitter/SourceBase.h

    Common/Depacketizer/Depacketizer.h
    Common/Depacketizer/H264Depacketizer.h
    Common/Depacketizer/H264Depacketizer.cpp
    Common/Depacketizer/VideoRtpDepacketizer.h
    Common/Depacketizer/VideoRtpDepacketizerFactory.h
    Common/Depacketizer/VideoRtpDepacketizerFactory.cpp
    Common/Depacketizer/H264RtpDepacketizer.h
    Common/Depacketizer/H264RtpDepacketizer.cpp

    Common/Depacketizer/H264Payload.h
    Common/Depacketizer/H264RtpPayloadParser.h
    Common/Depacketizer/H264RtpPayloadParser.cpp
    Common/Depacketizer/H264ParameterSetTracker.h
    Common/Depacketizer/H264ParameterSetTracker.cpp
    Common/Depacketizer/H26xPacketBuffer.h
    Common/Depacketizer/H26xPacketBuffer.cpp
    Common/Depacketizer/RtpFrameAssembler.h
    Common/Depacketizer/RtpFrameAssembler.cpp

    Common/Depacketizer/AudioDepacketizer.h
    Common/Depacketizer/AudioDepacketizer.cpp
    Common/Depacketizer/AudioRtpDepacketizerFactory.h
    Common/Depacketizer/AudioRtpDepacketizerFactory.cpp
)

if(APPLE)
  set(PACKETIA_SCHEDULER_SOURCE utils/KqueueTaskScheduler.cpp)
else()
  set(PACKETIA_SCHEDULER_SOURCE utils/EpollTaskScheduler.cpp)
endif()

add_library(utils STATIC
    utils/BoundedChannel.h
    utils/StringUtil.h
    utils/HttpUtil.h
    utils/CryptoUtil.cpp
    utils/CryptoUtil.h
    utils/TimeUtil.cpp
    utils/TaskScheduler.cpp
    utils/SelectTaskScheduler.cpp
    ${PACKETIA_SCHEDULER_SOURCE}
    utils/ShardedWorkerPool.cpp
    utils/MediaLatency.cpp
    utils/ShardedWorkerPool.h
    utils/MediaStreamAffinity.h
    utils/EventLoop.cpp
    utils/Acceptor.cpp
    utils/Pip.cpp
    utils/EndpointBase.cpp
    utils/WorkerRegistry.cpp
    utils/ThreadSafeQueue.cpp
    utils/utils.cpp

)

target_link_libraries(utils PUBLIC LOGGER Threads::Threads packetia_memory packetia_monitoring PRIVATE OpenSSL::Crypto)
target_link_libraries(COMMON PUBLIC packetia_memory)
target_link_libraries(network PUBLIC packetia_memory packetia_monitoring PRIVATE OpenSSL::SSL)

add_library(rtp STATIC
    protocol/Rtsp/Rtp.cpp
    protocol/Rtsp/Rtp.h
    protocol/Rtsp/Rtp/NackRequester.cpp
    protocol/Rtsp/Rtp/NackRequester.h
    protocol/Rtsp/Rtp/RtpRetransmissionCache.cpp
    protocol/Rtsp/Rtp/RtpRetransmissionCache.h
    protocol/Rtsp/Rtp/RtpForwardingState.h
    protocol/Rtsp/Rtp/RtpSenderFeedback.h
    protocol/Rtsp/Rtp/RtpHeaderExtensions.h
    protocol/Rtsp/RtpReceiver.cpp
    protocol/Rtsp/RtpReceiver.h
    protocol/Rtsp/TrackClock.cpp
    protocol/Rtsp/TrackClock.h
    protocol/Rtsp/RtpSenderTrack.cpp
    protocol/Rtsp/Rtp/VideoResumeBuffer.cpp
    protocol/Rtsp/RtpSenderTrack.h
    protocol/Rtsp/RtpTransportCcExtension.cpp
    protocol/Rtsp/RtpTransportCcExtension.h
    protocol/Rtsp/RtpTypes.h
    protocol/Rtsp/RtpTrackAdapter.cpp
    protocol/Rtsp/RtspUtil.cpp
    protocol/Rtsp/RtspUtil.h
)

target_link_libraries(rtp PUBLIC packetia_memory packetia_media_types)

add_library(rtsp STATIC
    protocol/Rtsp/Rtsp.h
    protocol/Rtsp/RtspMessage.cpp
    protocol/Rtsp/RtspMessage.h
    protocol/Rtsp/RtspServer.cpp
    protocol/Rtsp/RtspServer.h
    protocol/Rtsp/RtspMediaSession.cpp
    protocol/Rtsp/RtspMediaSession.h
    protocol/Rtsp/RtspConnection.cpp
    protocol/Rtsp/RtspConnection.h
    protocol/Rtsp/RtspSession.cpp
    protocol/Rtsp/RtspUtil.cpp
)

# RtspMessage/RtspMediaSession consume media endpoint headers.  The media
# target cannot propagate these paths back to rtsp because media itself links
# rtsp, so expose the required header root explicitly at this boundary.
target_include_directories(rtsp PRIVATE
    ${CMAKE_SOURCE_DIR}/media
)

file(GLOB INTERLEAVED_SRCS
    ${CMAKE_CURRENT_SOURCE_DIR}/src/interleaved/*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/net/*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/sdp/*.cpp
)

file(GLOB ROOM_SRC
    ${CMAKE_CURRENT_SOURCE_DIR}/Room/*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/Room/Transports/*.cpp
)

add_library(Interleaved STATIC
    ${INTERLEAVED_SRCS}
)

add_library(ROOM_LIB STATIC
    ${ROOM_SRC}
)
add_subdirectory(protocol/Rtsp/Rtp)
add_subdirectory(protocol)
add_subdirectory(third/webrtc_trendline)
add_subdirectory(media)
add_subdirectory(service)
target_link_libraries(rtsp PUBLIC packetia_auth)
add_subdirectory(server)

option(PACKETIA_BUILD_RECORDING_TESTS "Build FFmpeg recording integration tests" OFF)
if(BUILD_TESTING)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/log/Test/CMakeLists.txt")
        add_subdirectory(log/Test)
    else()
        message(STATUS "Skipping absent optional logger tests: log/Test")
    endif()
    add_subdirectory(Common/memory/Test)
    add_subdirectory(service/ConferenceMixService/Test)
    add_subdirectory(service/TranscodeService/Test)
    add_subdirectory(Common/CallbackEmitter/Test)
    if(PACKETIA_BUILD_RECORDING_TESTS)
        add_subdirectory(service/RecordService/Test)
    endif()
    add_subdirectory(network/Test)
    add_subdirectory(tests/srs)
    add_subdirectory(Common/Depacketizer/Test)
    add_subdirectory(media/quality/tests)
    add_subdirectory(protocol/Rtsp/Test)
    add_subdirectory(utils/test)
    add_subdirectory(utils/test/latency)
    add_subdirectory(monitoring/test)
    add_subdirectory(server/Test)

    add_executable(ice_unit_tests
        protocol/ice/test/test_IceChecklist.cpp
        protocol/ice/test/test_IceAgent.cpp
    )
    target_link_libraries(ice_unit_tests PRIVATE
        ICE LOGGER GTest::gtest GTest::gtest_main pthread Interleaved OpenSSL::Crypto
    )
    target_include_directories(ice_unit_tests PRIVATE
        ${CMAKE_SOURCE_DIR}/protocol/ice
        ${CMAKE_SOURCE_DIR}/protocol/ice/stun
    )
    add_test(NAME IceChecklistUnitTest COMMAND ice_unit_tests)

    add_executable(turn_unit_tests
        protocol/turn/test/test_TurnCodec.cpp
        protocol/turn/test/test_TurnAuth.cpp
        protocol/turn/test/test_TurnAuthRateLimiter.cpp
        protocol/turn/test/test_TurnServer.cpp
    )
    target_link_libraries(turn_unit_tests PRIVATE TURN GTest::gtest GTest::gtest_main)
    add_test(NAME TurnUnitTest COMMAND turn_unit_tests)
    set_tests_properties(TurnUnitTest PROPERTIES TIMEOUT 30)
endif()
# Seed the runtime configuration once; rebuilding preserves local edits.
if(NOT EXISTS "${CMAKE_CURRENT_BINARY_DIR}/packetia.json")
    configure_file(config/packetia.json packetia.json COPYONLY)
endif()


# cmake -S . -B build -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
# cmake --build build
