#pragma once

#include "rtmp_session.h"

#include <string>

namespace protocol::rtmp {

struct RtmpPublishTarget
{
    std::string app;
    std::string stream;
    std::string tc_url;
};


class RtmpPublisher final : public IRtmpMessageHandler
{
public:
    enum class State { Handshake, Connecting, CreatingStream, Publishing, Live, Closed, Failed };

    explicit RtmpPublisher(RtmpPublishTarget target);
    State GetState() const noexcept { return state_; }
    const char* LastError() const noexcept { return error_; }

    bool SendVideo(uint32_t timestamp_ms, std::vector<uint8_t> payload);

    void OnReady(RtmpSession& session) override;
    void OnMessage(RtmpSession& session, const RtmpMessage& message) override;
    void OnClosed(RtmpSession& session, int reason) override;

private:
    void SendCommand(RtmpSession& session, uint32_t stream_id, std::vector<uint8_t> payload);
    void Fail(RtmpSession& session, const char* error);

    const RtmpPublishTarget target_;
    std::weak_ptr<RtmpSession> session_;
    State state_ = State::Handshake;
    uint32_t stream_id_ = 0;
    const char* error_ = nullptr;
};

} // namespace protocol::rtmp
