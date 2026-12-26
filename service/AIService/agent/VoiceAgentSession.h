#pragma once

#include "AgentRoomClient.h"
#include <cstdint>
#include <memory>

namespace service::ai
{
using AgentTranscript = std::function<void(const std::string&, uint64_t, std::string)>;
std::shared_ptr<AgentRoomClient> MakeVoiceAgentRoomClient(int asr_port, AgentTranscript transcript);
}
