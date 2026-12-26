#include "rtmp_session.h"

namespace protocol::rtmp
{

RtmpSession::RtmpSession(TcpConnection::Ptr connection, EndpointRole role)
    : RtmpSession(std::make_shared<RtmpTcpTransport>(std::move(connection)), role)
{
}

RtmpSession::RtmpSession(std::shared_ptr<IRtmpTransport> transport,
                         EndpointRole role)
    : transport_(std::move(transport)), role_(role), protocol_(role)
{
}

bool RtmpSession::Start()
{
    if (closed_ || !transport_ || weak_from_this().expired()) return false;
    if (started_) return true;
    if (!transport_->Start(weak_from_this())) return false;
    started_ = true;

    if (role_ == EndpointRole::kClient) {
        return SendBytes(protocol_.StartHandshake());
    }
    return true;
}

bool RtmpSession::OnRtmpBytes(const uint8_t* data, size_t size)
{
    std::vector<RtmpMessage> messages;
    const auto previous = protocol_.state();
    protocol_.Feed(data, size, messages);

    if (protocol_.state() == ProtocolState::kFailed || !SendBytes(protocol_.TakeOutboundData())) return false;
    const auto handler = handler_;
    if (handler && previous == ProtocolState::kHandshake && protocol_.state() == ProtocolState::kChunkStream)
        handler->OnReady(*this);

    for (const auto& message : messages)
    {
        if (closed_) break;
        if (handler) handler->OnMessage(*this, message);
    }

    return !closed_;
}

void RtmpSession::OnRtmpTransportClosed(int reason)
{
    closed_ = true;
    if (const auto handler = handler_) handler->OnClosed(*this, reason);
}


bool RtmpSession::Send(const RtmpMessage& message)
{
    if (closed_ || protocol_.state() != ProtocolState::kChunkStream) return false;
    std::vector<uint8_t> bytes;
    protocol_.Encode(message, bytes);
    return !bytes.empty() && SendBytes(bytes);
}


void RtmpSession::SetHandler(const std::shared_ptr<IRtmpMessageHandler>& handler)
{
    handler_ = handler;
}

void RtmpSession::Close()
{
    if (closed_) return;
    closed_ = true;
    if (transport_) transport_->Close();
}

bool RtmpSession::SendBytes(const std::vector<uint8_t>& bytes)
{
    if (closed_ || !transport_) return false;
    if (bytes.empty() || transport_->Send(bytes.data(), bytes.size()) == RtmpTransportSendResult::Ok) return true;
    Close();
    return false;
}
}  // namespace protocol::rtmp
