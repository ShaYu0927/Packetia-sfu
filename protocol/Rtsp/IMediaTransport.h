#ifndef _I_MEDIA_TRANSPORT_H_
#define _I_MEDIA_TRANSPORT_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include "IMediaPacketSink.h"

namespace media { class SendSideController; }

enum class SendResult
{
    Ok = 0,
    Failed,
    Closed,
    NotWritable
};

enum class MediaTransportProtocol
{
    RtspInterleaved = 0,
    Udp,
    WebRtc
};

enum class MediaTransportState
{
    Created = 0,
    Connecting,
    Connected,
    Closing,
    Closed,
    Failed
};

struct MediaQueueState
{
    std::atomic<uint64_t> generation{0};
};

struct RtpQueueTag
{
    std::shared_ptr<const MediaQueueState> owner;
    uint64_t generation = 0;
};

struct RtpProbePacing
{
    int cluster_id;
    double interval_ms;
};

// SSRC and timestamp identify a video frame within the downstream transport.
struct RtpVideoFrame
{
    uint32_t ssrc;
    uint32_t timestamp;
    bool end_of_frame;
    bool trace_recovery_start = false;
};

/*
 * Protocol-neutral RTP/RTCP byte transport.
 *
 * Implementations own protocol framing, peer addressing and I/O-thread
 * dispatch. RTP/RTCP parsing, packet rewriting, retransmission and room/track
 * routing stay outside this interface.
 */
class IMediaTransport : public IMediaPacketSource
{
public:
    virtual ~IMediaTransport() = default;

    virtual uint64_t Id() const noexcept = 0;
    virtual MediaTransportProtocol Protocol() const noexcept = 0;
    virtual MediaTransportState State() const noexcept = 0;

    virtual SendResult Send(MediaPacketType type, const uint8_t* data, size_t size, bool retransmit = false) = 0;

    virtual SendResult SendRtpWithCompletion(const uint8_t* data, size_t size, bool retransmit, std::function<void()> on_sent)
    {
        const auto result = Send(MediaPacketType::Rtp, data, size, retransmit);
        if (result == SendResult::Ok && on_sent) on_sent();
        return result;
    }

    virtual SendResult SendWithValidity(MediaPacketType type, const uint8_t* data, size_t size,
                                       bool retransmit, std::function<bool()> valid,
                                       std::function<void()> on_sent = {}, std::optional<RtpVideoFrame> = {},
                                       std::optional<RtpQueueTag> media_tag = {})
    {
        if (media_tag && (!media_tag->owner ||
            media_tag->generation != media_tag->owner->generation.load())) return SendResult::NotWritable;
        if (valid && !valid()) return SendResult::NotWritable;
        return type == MediaPacketType::Rtp ?
            SendRtpWithCompletion(data, size, retransmit, std::move(on_sent)) : Send(type, data, size, retransmit);
    }

    virtual SendResult SendProbeRtp(const uint8_t* data, size_t size, RtpProbePacing, std::function<bool()> valid, std::function<void()> on_sent)
    {
        return SendWithValidity(MediaPacketType::Rtp, data, size, false, std::move(valid), std::move(on_sent));
    }

    virtual void Close() = 0;


    virtual std::shared_ptr<media::SendSideController> GetSendSideController()
    { return nullptr; }

    bool IsClosed() const noexcept
    {
        const auto state = State();
        return state == MediaTransportState::Closed ||
               state == MediaTransportState::Failed;
    }

    bool IsWritable() const noexcept
    {
        return State() == MediaTransportState::Connected;
    }

    SendResult SendRtp(const uint8_t* data,
                       size_t size,
                       bool retransmit = false)
    {
        return Send(MediaPacketType::Rtp, data, size, retransmit);
    }

    SendResult SendRtcp(const uint8_t* data, size_t size)
    {
        return Send(MediaPacketType::Rtcp, data, size, false);
    }

    virtual size_t DiscardQueuedMedia(const std::shared_ptr<const MediaQueueState>&, uint64_t)
    {
        return 0;
    }
};

#endif /* _I_MEDIA_TRANSPORT_H_ */
