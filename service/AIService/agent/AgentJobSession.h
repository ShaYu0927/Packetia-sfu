#pragma once

#include "third/nlohmann/json.hpp"
#include <optional>
#include <string>

namespace service::ai
{
struct AgentJobContext
{
    std::string session_id;
    std::string room_id;
    std::string agent_id;
    std::string participant_id;
};

// One instance per joined job. Calls and destruction run on the room event loop.
class AgentJobSession
{
public:
    virtual ~AgentJobSession() = default;
    virtual void Receive(const nlohmann::json& message) = 0;
    virtual std::optional<nlohmann::json> NextRequest() = 0;
    virtual void Pump() = 0;
};
}
