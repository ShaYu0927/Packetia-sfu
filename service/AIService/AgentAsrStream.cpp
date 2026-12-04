#include "AgentAsrStream.h"
#include "AgentAudioReceiver.h"
#include <cstring>
#include <stdexcept>
#include <utility>

namespace service::ai
{
AgentAsrStream::AgentAsrStream(lws_context* context, int port, AgentAudioReceiver& audio, Transcript transcript)
    : audio_(audio), transcript_(std::move(transcript))
{
    lws_client_connect_info info{};
    info.context = context;
    info.address = "127.0.0.1";
    info.host = info.address;
    info.port = port;
    info.path = "/";
    info.local_protocol_name = "packetia-asr";
    info.ssl_connection = LCCSCF_HTTP_NO_FOLLOW_REDIRECT;
    info.opaque_user_data = this;
    socket_ = lws_client_connect_via_info(&info);
    if (socket_) lws_set_timer_usecs(socket_, 5 * LWS_US_PER_SEC);
}

AgentAsrStream::~AgentAsrStream()
{
    if (!socket_) return;
    lws_set_opaque_user_data(socket_, nullptr);
    lws_set_timeout(socket_, PENDING_TIMEOUT_USER_OK, LWS_TO_KILL_ASYNC);
}

void AgentAsrStream::Pump()
{
    if (!socket_) throw std::runtime_error("Agent ASR connection failed");
    if (connected_ && audio_.HasAudio()) lws_callback_on_writable(socket_);
}

int AgentAsrStream::Write()
{
    samples_.clear();
    audio_.ReadAudio(samples_);
    if (samples_.empty()) return 0;
    const auto size = samples_.size() * sizeof(float);
    output_.resize(LWS_PRE + size);
    auto* payload = output_.data() + LWS_PRE;
    std::memcpy(payload, samples_.data(), size);
    return lws_write(socket_, payload, size, LWS_WRITE_BINARY) < static_cast<int>(size) ? -1 : 0;
}

int AgentAsrStream::Receive(const void* data, std::size_t size)
{
    constexpr std::size_t max_message_bytes = 64 * 1024;
    if (lws_frame_is_binary(socket_) || size > max_message_bytes - message_.size()) return -1;
    message_.append(static_cast<const char*>(data), size);
    if (!lws_is_final_fragment(socket_) || lws_remaining_packet_payload(socket_) != 0) return 0;
    const auto result = nlohmann::json::parse(message_, nullptr, false);
    message_.clear();
    if (!result.is_object() || !result.contains("is_final") || !result["is_final"].is_boolean()) return -1;
    if (!result["is_final"].get<bool>()) return 0;
    const auto text = result.find("text");
    if (text == result.end() || !text->is_string()) return -1;
    const auto& value = text->get_ref<const std::string&>();
    if (value.find_first_not_of(" \t\r\n") != std::string::npos) transcript_(value);
    return 0;
}

int AgentAsrStream::OnSocket(lws* socket, lws_callback_reasons reason, void*, void* data, std::size_t size)
{
    auto* stream = socket ? static_cast<AgentAsrStream*>(lws_get_opaque_user_data(socket)) : nullptr;
    if (!stream) return 0;
    try
    {
        switch (reason)
        {
        case LWS_CALLBACK_CLIENT_ESTABLISHED:
            stream->socket_ = socket;
            stream->connected_ = true;
            lws_set_timer_usecs(socket, LWS_SET_TIMER_USEC_CANCEL);
            return 0;
        case LWS_CALLBACK_CLIENT_WRITEABLE: return stream->Write();
        case LWS_CALLBACK_CLIENT_RECEIVE: return stream->Receive(data, size);
        case LWS_CALLBACK_TIMER: return -1;
        case LWS_CALLBACK_WSI_DESTROY:
            stream->socket_ = nullptr;
            return 0;
        default: return 0;
        }
    }
    catch (...) { return -1; }
}
}
