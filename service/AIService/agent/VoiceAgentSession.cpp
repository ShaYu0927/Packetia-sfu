#include "VoiceAgentSession.h"
#include "AgentAsrStream.h"
#include "AgentAudioReceiver.h"
#include "WebSocketAgentRoomClient.h"
#include <stdexcept>
#include <utility>

namespace service::ai
{
namespace
{
class VoiceAgentSession final : public AgentJobSession
{
public:
    VoiceAgentSession(AgentJobContext job, lws_context* context, int port, AgentTranscript transcript)
        : session_id_(std::move(job.session_id)), context_(context), port_(port),
          transcript_(std::move(transcript)), audio_(std::move(job.participant_id)) {}

    void Receive(const nlohmann::json& message) override { audio_.Receive(message); }
    std::optional<nlohmann::json> NextRequest() override { return audio_.NextRequest(); }

    void Pump() override
    {
        const auto track = audio_.ActiveTrack();
        if (track != track_)
        {
            asr_.reset();
            track_ = track;
            if (!track.empty())
                asr_ = std::make_unique<AgentAsrStream>(context_, port_, audio_,
                    [this](std::string text) { transcript_(session_id_, ++turn_id_, std::move(text)); });
        }
        if (asr_) asr_->Pump();
    }

private:
    const std::string session_id_;
    lws_context* const context_;
    const int port_;
    const AgentTranscript transcript_;
    uint64_t turn_id_ = 0;
    std::string track_;
    AgentAudioReceiver audio_;
    // The stream borrows audio_ and must close before the receiver.
    std::unique_ptr<AgentAsrStream> asr_;
};
}

std::shared_ptr<AgentRoomClient> MakeVoiceAgentRoomClient(int asr_port, AgentTranscript transcript)
{
    if (asr_port < 1 || asr_port > 65535 || !transcript)
        throw std::invalid_argument("Voice Agent requires an ASR port and transcript handler");
    static const lws_protocols protocol{"packetia-asr", AgentAsrStream::OnSocket, 0, 0, 0, nullptr, 0};
    return MakeAgentRoomClient(
        [asr_port, transcript = std::move(transcript)](AgentJobContext job, lws_context* context) {
            return std::make_unique<VoiceAgentSession>(std::move(job), context, asr_port, transcript);
        }, &protocol);
}
}
