#pragma once

#include "AgentRoomClient.h"
#include "agent/AgentJobSession.h"
#include <memory>

struct lws_context;
struct lws_protocols;

namespace service::ai
{
using AgentEntryPoint = std::function<std::unique_ptr<AgentJobSession>(AgentJobContext, lws_context*)>;

// An empty entry point joins the room for signaling only.
std::shared_ptr<AgentRoomClient> MakeAgentRoomClient(
    AgentEntryPoint entry = {}, const lws_protocols* session_protocol = nullptr);
}
