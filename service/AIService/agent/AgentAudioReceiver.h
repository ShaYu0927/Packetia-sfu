#pragma once

#include "third/nlohmann/json.hpp"
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace service::ai
{
class AgentAudioReceiver
{
public:
    explicit AgentAudioReceiver(std::string participant);
    ~AgentAudioReceiver();

    void Receive(const nlohmann::json& message);
    std::optional<nlohmann::json> NextRequest();
    std::string_view ActiveTrack() const;
    bool HasAudio() const;
    void ReadAudio(std::vector<float>& samples);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}
