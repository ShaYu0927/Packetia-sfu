add_subdirectory(agent)

# 语音会话控制属于 AI 模块，单独构建供 Control 使用。
add_library(packetia_agent_service STATIC control/VoiceAgentService.cpp control/AgentExecutor.cpp)
target_compile_features(packetia_agent_service PUBLIC cxx_std_17)
target_include_directories(packetia_agent_service PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/control)
target_link_libraries(packetia_agent_service PUBLIC packetia_meeting packetia_threads packetia_agent_worker_api PRIVATE LOGGER)
