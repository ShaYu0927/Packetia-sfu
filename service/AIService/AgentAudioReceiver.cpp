#include "AgentAudioReceiver.h"
#include <opus.h>
#include <rtc/rtc.hpp>
#include <array>
#include <chrono>
#include <cstdint>
#include <deque>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace service::ai
{
namespace
{
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;
constexpr int kOpusPayload = 111;
constexpr int kSampleRate = 16000;
constexpr int kMaxFrameSamples = kSampleRate * 120 / 1000;
constexpr std::size_t kMaxPendingPackets = 25;
constexpr std::size_t kPacketsPerWrite = 5;
constexpr auto kNegotiationTimeout = std::chrono::seconds(10);

class OpusInput
{
public:
    OpusInput()
    {
        decoder_.reset(opus_decoder_create(kSampleRate, 1, nullptr));
        if (!decoder_) throw std::runtime_error("cannot initialize Agent Opus decoder");
    }

    void Push(rtc::message_variant message)
    {
        auto* packet = std::get_if<rtc::binary>(&message);
        if (!packet || packet->size() < 12 || packet->size() > 2048) return;
        std::lock_guard<std::mutex> lock(mutex_);
        if (packets_.size() == kMaxPendingPackets) packets_.pop_front();
        packets_.push_back(std::move(*packet));
    }

    bool HasAudio() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return !packets_.empty();
    }

    void Read(std::vector<float>& samples)
    {
        std::array<rtc::binary, kPacketsPerWrite> batch;
        std::size_t count = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            while (count < batch.size() && !packets_.empty())
            {
                batch[count++] = std::move(packets_.front());
                packets_.pop_front();
            }
        }
        for (std::size_t index = 0; index < count; ++index) Decode(batch[index], samples);
    }

private:
    void Decode(const rtc::binary& packet, std::vector<float>& samples)
    {
        const auto* bytes = reinterpret_cast<const unsigned char*>(packet.data());
        if ((bytes[0] >> 6) != 2 || (bytes[1] & 0x7f) != kOpusPayload) return;
        std::size_t offset = 12 + 4 * (bytes[0] & 0x0f);
        std::size_t end = packet.size();
        if (bytes[0] & 0x20)
        {
            const auto padding = bytes[end - 1];
            if (padding == 0 || padding > end - 12) return;
            end -= padding;
        }
        if (offset >= end) return;
        if (bytes[0] & 0x10)
        {
            if (end - offset < 4) return;
            offset += 4 + 4 * ((unsigned(bytes[offset + 2]) << 8) | bytes[offset + 3]);
            if (offset >= end) return;
        }
        const auto sequence = uint16_t((unsigned(bytes[2]) << 8) | bytes[3]);
        if (last_sequence_)
        {
            const auto distance = uint16_t(sequence - *last_sequence_);
            if (distance == 0 || distance >= 0x8000) return;
        }
        std::array<float, kMaxFrameSamples> decoded;
        const int length = opus_decode_float(decoder_.get(), bytes + offset, end - offset,
            decoded.data(), decoded.size(), 0);
        if (length <= 0) return;
        last_sequence_ = sequence;
        samples.insert(samples.end(), decoded.begin(), decoded.begin() + length);
    }

    std::unique_ptr<OpusDecoder, decltype(&opus_decoder_destroy)> decoder_{nullptr, opus_decoder_destroy};
    mutable std::mutex mutex_;
    std::deque<rtc::binary> packets_;
    std::optional<uint16_t> last_sequence_;
};

std::string SelectAudio(const Json& tracks, const std::string& participant)
{
    if (!tracks.is_array()) throw std::runtime_error("invalid track list");
    std::string selected;
    for (const auto& track : tracks)
    {
        if (track.at("publisher_id") == participant || track.at("kind") != "audio" || track.at("muted") == true || track.at("mime_type") != "audio/opus") continue;
        if (!selected.empty()) return {};
        selected = track.at("track_id").get<std::string>();
    }
    return selected;
}
}

struct AgentAudioReceiver::Impl
{
    enum class Step { ListTracks, Tracks, Idle, SubscribeOffer, SubscribeAnswer, Unsubscribe };

    explicit Impl(std::string id) : participant(std::move(id)) {}

    void SetStep(Step next)
    {
        step = next;
        deadline = Clock::now() + kNegotiationTimeout;
    }

    void StartSubscription()
    {
        rtc::Configuration config;
        config.disableAutoNegotiation = true;
        subscriber = std::make_shared<rtc::PeerConnection>(config);
        rtc::Description::Audio audio("customer", rtc::Description::Direction::RecvOnly);
        audio.addOpusCodec(kOpusPayload);
        incoming = subscriber->addTrack(audio);
        input = std::make_shared<OpusInput>();
        incoming->onMessage([input = input](rtc::message_variant message) { input->Push(std::move(message)); });
        subscriber->setLocalDescription(rtc::Description::Type::Offer);
        SetStep(Step::SubscribeOffer);
    }

    void CloseSubscription()
    {
        if (subscriber) subscriber->close();
        subscriber.reset();
        incoming.reset();
        input.reset();
        selected.clear();
    }

    void Receive(const Json& body)
    {
        const auto& type = body.at("type");
        if (type == "tracks" || type == "tracks_changed")
        {
            desired = SelectAudio(body.at("tracks"), participant);
            if (type == "tracks" && step == Step::Tracks) SetStep(Step::Idle);
        }
        else if (type == "answer" && step == Step::SubscribeAnswer)
        {
            const auto id = body.at("session_id").get<uint64_t>();
            if (id == 0) throw std::runtime_error("missing Agent media session id");
            subscriber->setRemoteDescription(rtc::Description(body.at("sdp").get<std::string>(), rtc::Description::Type::Answer));
            subscribe_id = id;
            SetStep(Step::Idle);
        }
        else if (type == "unsubscribed" && step == Step::Unsubscribe && body.at("session_id") == subscribe_id)
        {
            subscribe_id = 0;
            SetStep(Step::Idle);
        }
        else if (type == "media_closed" && subscribe_id && body.at("session_id") == subscribe_id)
        {
            if (step == Step::Unsubscribe) return;
            subscribe_id = 0;
            if (desired == selected) desired.clear();
            CloseSubscription();
            SetStep(Step::Idle);
        }
        else if (type == "error")
            throw std::runtime_error("Agent media signaling failed");
    }

    std::optional<Json> NextRequest()
    {
        if (step != Step::Idle && Clock::now() >= deadline) throw std::runtime_error("Agent media signaling timed out");
        if (subscriber && subscriber->state() == rtc::PeerConnection::State::Failed)
            throw std::runtime_error("Agent WebRTC connection failed");
        if (step == Step::ListTracks)
        {
            SetStep(Step::Tracks);
            return Json{{"type", "tracks"}};
        }
        if (step == Step::Idle && desired != selected)
        {
            if (subscriber)
            {
                CloseSubscription();
                SetStep(Step::Unsubscribe);
                return Json{{"type", "unsubscribe"}, {"session_id", subscribe_id}};
            }
            selected = desired;
            if (!selected.empty()) StartSubscription();
        }
        if (step != Step::SubscribeOffer ||
            subscriber->gatheringState() != rtc::PeerConnection::GatheringState::Complete) return {};
        const auto sdp = subscriber->localDescription();
        if (!sdp) throw std::runtime_error("missing Agent SDP offer");
        SetStep(Step::SubscribeAnswer);
        return Json{{"type", "subscribe"}, {"sdp", std::string(*sdp)},
            {"tracks", Json::array({{{"track_id", selected}, {"mid", incoming->mid()}}})}};
    }

    const std::string participant;
    Step step = Step::ListTracks;
    Clock::time_point deadline = Clock::now() + kNegotiationTimeout;
    std::shared_ptr<rtc::PeerConnection> subscriber;
    std::shared_ptr<rtc::Track> incoming;
    std::shared_ptr<OpusInput> input;
    std::string desired, selected;
    uint64_t subscribe_id = 0;
};

AgentAudioReceiver::AgentAudioReceiver(std::string participant) : impl_(std::make_unique<Impl>(std::move(participant))) {}
AgentAudioReceiver::~AgentAudioReceiver() = default;
void AgentAudioReceiver::Receive(const Json& message) { impl_->Receive(message); }
std::optional<Json> AgentAudioReceiver::NextRequest() { return impl_->NextRequest(); }
std::string_view AgentAudioReceiver::ActiveTrack() const
{
    if (impl_->subscribe_id) return impl_->selected;
    return {};
}

bool AgentAudioReceiver::HasAudio() const { return impl_->input && impl_->input->HasAudio(); }

void AgentAudioReceiver::ReadAudio(std::vector<float>& samples)
{
    if (impl_->input) impl_->input->Read(samples);
}
}
