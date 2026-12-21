#pragma once

#include "AgentWorker.h"
#include <cstddef>
#include <memory>

namespace service::ai
{
class AgentWorkerRegistry : public AgentWorker
{
public:
    virtual void RenewWorker(const std::string& address, std::size_t capacity) = 0;
};

std::shared_ptr<AgentWorker> MakeGrpcAgentWorkerClient(std::string address);
std::shared_ptr<AgentWorkerRegistry> MakeGrpcAgentWorkerRegistry(std::string token);
}
