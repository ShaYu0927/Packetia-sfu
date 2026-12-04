#pragma once

#include "AgentRoomClient.h"
#include <memory>
#include <cstdint>

namespace service::ai
{
std::shared_ptr<AgentRoomClient> MakeAgentRoomClient();

#ifdef PACKETIA_AGENT_ASR
using AgentTranscript = std::function<void(const std::string&, uint64_t, std::string)>;
std::shared_ptr<AgentRoomClient> MakeAgentRoomClient(int asr_port, AgentTranscript transcript);
#endif
}
