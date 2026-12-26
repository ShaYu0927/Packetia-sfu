cmake_minimum_required(VERSION 3.16)
add_subdirectory(api)

# Keep the lifecycle controller independent of concrete network/media services.
add_library(server STATIC
    ServerLauncher.cpp
    ServerConfig.cpp
    StartupConfig.cpp
)

target_include_directories(server
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/..
)

target_compile_features(server PUBLIC cxx_std_17)
target_link_libraries(server PUBLIC LOGGER packetia_config)

# 信令实现只编译一次，运行入口和集成测试共用同一接入链路。
if(PACKETIA_WITH_LIBWEBSOCKETS)
    add_library(packetia_signaling STATIC
        WebRtcService.cpp
        signaling/SignalMessages.cpp
        signaling/ParticipantMessages.cpp
        signaling/AdmissionValidator.cpp
        signaling/RoomSignalHandler.cpp
        signaling/SignalSessionCoordinator.cpp
        signaling/WsSignalGateway.cpp)
    target_include_directories(packetia_signaling PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_features(packetia_signaling PUBLIC cxx_std_17)
    target_link_libraries(packetia_signaling PUBLIC
        ROOM_LIB media network utils WebRtc LOGGER packetia_auth packetia_config packetia_room_recording)
endif()

# Reuse the same application runtime in the executable and integration tests.
# Local processing is selected by the executable, not by this runtime library.
add_library(packetia_server_app STATIC ServerApp.cpp SipRegistrar.cpp WorkerSetup.cpp)
target_compile_features(packetia_server_app PUBLIC cxx_std_17)
target_link_libraries(packetia_server_app
    PUBLIC server packetia_processing_api utils packetia_monitoring
    PRIVATE
        "$<$<PLATFORM_ID:Linux>:-Wl,--start-group>"
        media rtsp rtp sip Rtmp network Rtcp LOGGER ROOM_LIB COMMON ICE WebRtc TURN Interleaved
        packetia_auth packetia_account_api packetia_monitoring_api packetia_room_recording
        "$<$<PLATFORM_ID:Linux>:-Wl,--end-group>"
        OpenSSL::Crypto Threads::Threads)
if(PACKETIA_WITH_LIBWEBSOCKETS)
    target_link_libraries(packetia_server_app PRIVATE packetia_signaling)
endif()

add_executable(Packetia main.cpp)
target_link_libraries(Packetia PRIVATE packetia_server_app packetia_local_processing)
set_target_properties(Packetia PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}")

if(BUILD_TESTING AND (NOT PACKETIA_WITH_LIBWEBSOCKETS OR PACKETIA_SRTP_AVAILABLE))
    add_executable(test_server_app Test/test_server_app.cpp)
    target_link_libraries(test_server_app PRIVATE
        packetia_server_app packetia_local_processing GTest::gtest_main)
    set_target_properties(test_server_app PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}")
    add_test(NAME server_app COMMAND test_server_app)
    set_tests_properties(server_app PROPERTIES TIMEOUT 30)
endif()

# Local browser demo shares the production signaling and forwarding path.
if(PACKETIA_WITH_LIBWEBSOCKETS AND PACKETIA_SRTP_AVAILABLE)
    add_executable(PacketiaRoomDemo examples/WebRtcRoomDemo.cpp)
    target_link_libraries(PacketiaRoomDemo PRIVATE
        "$<$<PLATFORM_ID:Linux>:-Wl,--start-group>"
        server packetia_signaling ROOM_LIB media network utils WebRtc TURN LOGGER packetia_auth
        "$<$<PLATFORM_ID:Linux>:-Wl,--end-group>")
endif()

if(PACKETIA_WITH_LIBWEBSOCKETS)
    find_package(CURL REQUIRED)
    add_library(packetia_control_http STATIC cluster/ControlHttpClient.cpp)
    target_include_directories(packetia_control_http PUBLIC ${PROJECT_SOURCE_DIR})
    target_link_libraries(packetia_control_http PUBLIC CURL::libcurl)
    add_library(packetia_cluster_api STATIC cluster/NodeController.cpp cluster/NodeCommandClient.cpp meeting/RoomController.cpp)
    target_include_directories(packetia_cluster_api PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/meeting ${CMAKE_CURRENT_SOURCE_DIR}/cluster)
    target_link_libraries(packetia_cluster_api PUBLIC packetia_account_api packetia_cluster packetia_auth packetia_meeting packetia_control_http)
    target_link_libraries(packetia_cluster_api PRIVATE packetia_agent_service)
    if(BUILD_TESTING)
        add_executable(test_cluster_api cluster/test/test_cluster_api.cpp)
        target_link_libraries(test_cluster_api PRIVATE packetia_cluster_api GTest::gtest_main)
        add_test(NAME ClusterApiUnitTest COMMAND test_cluster_api)
    endif()
    add_executable(PacketiaControl cluster/ProcessMain.cpp cluster/ControlApp.cpp)
    target_compile_definitions(PacketiaControl PRIVATE PACKETIA_CONTROL_PROCESS=1)
    target_link_libraries(PacketiaControl PRIVATE packetia_cluster_api packetia_monitoring_api packetia_agent_api
        packetia_agent_worker packetia_agent_room_websocket)
    if(TARGET packetia_agent_rpc)
        target_compile_definitions(PacketiaControl PRIVATE PACKETIA_AGENT_RPC=1)
        target_link_libraries(PacketiaControl PRIVATE packetia_agent_rpc)
        add_executable(PacketiaAgentWorker cluster/AgentWorkerMain.cpp)
        target_link_libraries(PacketiaAgentWorker PRIVATE packetia_agent_rpc packetia_agent_worker
            packetia_agent_room_websocket packetia_control_http OpenSSL::Crypto LOGGER)
        if(TARGET packetia_agent_voice)
            target_link_libraries(PacketiaAgentWorker PRIVATE packetia_agent_voice)
        endif()
        if(BUILD_TESTING)
            add_executable(test_agent_worker_lifecycle cluster/test/test_agent_worker_lifecycle.cpp)
            target_link_libraries(test_agent_worker_lifecycle PRIVATE packetia_agent_rpc OpenSSL::Crypto LOGGER)
            add_test(NAME AgentWorkerLifecycleTest COMMAND test_agent_worker_lifecycle)
            set_tests_properties(AgentWorkerLifecycleTest PROPERTIES TIMEOUT 20)

            add_executable(test_agent_transcripts cluster/test/test_agent_transcripts.cpp)
            target_link_libraries(test_agent_transcripts PRIVATE packetia_agent_rpc)
            add_test(NAME AgentTranscriptIntegrationTest COMMAND test_agent_transcripts)
            set_tests_properties(AgentTranscriptIntegrationTest PROPERTIES TIMEOUT 20)
        endif()
    endif()
    if(PACKETIA_SRTP_AVAILABLE)
        find_package(CURL REQUIRED)
        add_executable(PacketiaSfu cluster/ProcessMain.cpp cluster/SfuApp.cpp cluster/NodeClient.cpp meeting/RoomControlController.cpp)
        target_include_directories(PacketiaSfu PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/meeting)
        target_link_libraries(PacketiaSfu PRIVATE
            "$<$<PLATFORM_ID:Linux>:-Wl,--start-group>"
            server packetia_signaling ROOM_LIB media network utils WebRtc LOGGER packetia_auth packetia_cluster packetia_meeting packetia_control_http packetia_monitoring_api CURL::libcurl
            packetia_recording_service
            "$<$<PLATFORM_ID:Linux>:-Wl,--end-group>")
        if(BUILD_TESTING)
            find_package(Python3 COMPONENTS Interpreter)
            if(Python3_Interpreter_FOUND)
                add_test(NAME ClusterDeploymentConfigTest COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/scripts/test_cluster_deploy.py)
                add_test(NAME MeetingControlIntegrationTest COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/scripts/test_meeting_control.py
                    --control $<TARGET_FILE:PacketiaControl> --sfu $<TARGET_FILE:PacketiaSfu>)
                set_tests_properties(MeetingControlIntegrationTest PROPERTIES TIMEOUT 90)
                if(TARGET PacketiaAgentWorker)
                    set(agent_test_command ${Python3_EXECUTABLE}
                        ${PROJECT_SOURCE_DIR}/scripts/test_meeting_control.py
                        --control $<TARGET_FILE:PacketiaControl> --sfu $<TARGET_FILE:PacketiaSfu>
                        --agent-worker $<TARGET_FILE:PacketiaAgentWorker>)
                    add_test(NAME AgentWorkerRpcIntegrationTest COMMAND ${agent_test_command})
                    set_tests_properties(AgentWorkerRpcIntegrationTest PROPERTIES TIMEOUT 90)
                    if(TARGET packetia_agent_voice)
                        add_test(NAME AgentVoiceSessionIntegrationTest COMMAND ${agent_test_command} --agent-voice)
                        set_tests_properties(AgentVoiceSessionIntegrationTest PROPERTIES TIMEOUT 90)
                    endif()
                    add_test(NAME AgentWorkerRegistryIntegrationTest COMMAND ${agent_test_command} --agent-worker-registry)
                    set_tests_properties(AgentWorkerRegistryIntegrationTest PROPERTIES TIMEOUT 45)
                endif()
            endif()
        endif()
    endif()
endif()
