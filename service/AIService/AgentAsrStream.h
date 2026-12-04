#pragma once

#include <libwebsockets.h>
#include <functional>
#include <string>
#include <vector>

namespace service::ai
{
class AgentAudioReceiver;

class AgentAsrStream final
{
public:
    using Transcript = std::function<void(std::string)>;
    AgentAsrStream(lws_context* context, int port, AgentAudioReceiver& audio, Transcript transcript);
    ~AgentAsrStream();

    static int OnSocket(lws* socket, lws_callback_reasons reason, void*, void* data, std::size_t size);
    void Pump();

private:
    int Write();
    int Receive(const void* data, std::size_t size);

    AgentAudioReceiver& audio_;
    Transcript transcript_;
    lws* socket_ = nullptr;
    bool connected_ = false;
    std::string message_;
    std::vector<float> samples_;
    std::vector<unsigned char> output_;
};
}
