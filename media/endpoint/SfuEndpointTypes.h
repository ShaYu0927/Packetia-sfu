#ifndef PACKETIA_MEDIA_ENDPOINT_SFU_ENDPOINT_TYPES_H_
#define PACKETIA_MEDIA_ENDPOINT_SFU_ENDPOINT_TYPES_H_

#include "IMediaTransport.h"
#include "KeyFrameRequestLimiter.h"
#include "MediaTrackSubscription.h"
#include "Rtp.h"
#include "RtpSenderTrack.h"
#include "RtpTypes.h"
#include "DownlinkBandwidthAllocator.h"
#include "VideoResumeBuffer.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace media
{
class SfuEndpoint;

// 端点内部运行时类型，读写仍由 SfuEndpoint 的执行器和锁约束。
namespace endpoint
{
using SendRtcpCallback = std::function<bool(const uint8_t*, std::size_t)>;

struct Subscription;

// 发布源的协商描述、下游关系与共享关键帧请求预算。
struct SimulcastLayer
{
    std::string rid;
    std::optional<uint32_t> ssrc;
    std::shared_ptr<SourceBitrateEstimator> bitrate = std::make_shared<SourceBitrateEstimator>();
    KeyFrameRequestLimiter keyframe_requests;
};

struct PublishedTrack
{
    std::shared_ptr<RtpTrackDescription> description;       /* RTP track description shared by the published track. */
    std::string mid;                                        /* Media identifier associated with this track. */
    uint8_t mid_extension_id = 0;                           /* RTP MID header extension ID; 0 means unset. */
    uint8_t rid_extension_id = 0;
    std::vector<SimulcastLayer> layers;
    SendRtcpCallback send_rtcp;                             /* Callback for sending RTCP feedback to the publisher. */
    std::vector<std::weak_ptr<Subscription>> subscribers;   /* Subscribers referenced without extending their lifetimes. */
    KeyFrameRequestLimiter keyframe_requests;               /* Rate limiter for keyframe requests to the publisher. */
    std::shared_ptr<SourceBitrateEstimator> source_bitrate = std::make_shared<SourceBitrateEstimator>(); /* Shared estimator for the source track bitrate. */
};

enum class DownlinkBandwidthState { Forwarding, Paused, WaitingKeyFrame };

struct DownlinkBandwidthStatus
{
    DownlinkBandwidthState state = DownlinkBandwidthState::Forwarding;
    DownlinkSubscriptionPolicy policy;
    uint32_t required_bps = 0;
    std::string selected_rid;
};

// 一条端点转发关系，弱引用两端；拥有本订阅的发送器和投递闸门。
struct Subscription
{
    std::atomic<bool> active{true};
    std::weak_ptr<SfuEndpoint> source;
    std::weak_ptr<SfuEndpoint> destination;
    std::string source_track_id;
    std::string source_rid;
    struct Layer
    {
        std::string rid;
        std::shared_ptr<SourceBitrateEstimator> bitrate;
    };
    // 层列表在建立订阅后只读，目标端选层，发布端按同一索引过滤。
    std::vector<Layer> layers;
    std::atomic<size_t> selected_layer{0};
    std::shared_ptr<MediaQueueState> media_queue = std::make_shared<MediaQueueState>();
    const std::string& SelectedRid() const
    {
        return layers.empty() ? source_rid : layers[selected_layer.load()].rid;
    }
    // 选中的编码源，由发布端点同步访问。
    std::optional<uint32_t> source_ssrc;
    std::shared_ptr<rtsp::RtpSenderTrack> sender;
    MediaTrackSubscription::Ptr consumer;
    std::shared_ptr<IMediaTransport> send_transport;
    std::shared_ptr<SourceBitrateEstimator> source_bitrate;
    DownlinkSubscriptionPolicy bandwidth_policy;
    std::atomic<DownlinkBandwidthState> bandwidth_state{DownlinkBandwidthState::Forwarding};
    // Captured by queued padding; a newer cluster cannot revive an old packet.
    std::atomic<int> probe_cluster_id{-1};
    uint64_t transport_id = 0;
    CodecId codec = CodecId::Unknown;
    bool audio = false;
    rtsp::VideoResumeBuffer recovery;
    uint64_t next_keyframe_request_ms = 0;
    std::optional<uint64_t> keyframe_wait_started_ms;

    bool Closed() const
    {
        return !active.load() || (consumer && consumer->Closed());
    }

    bool CanDeliver() const
    {
        return active.load() && (!consumer || consumer->CanDeliver());
    }

    bool CanSendMedia() const
    {
        return CanDeliver() && bandwidth_state.load() == DownlinkBandwidthState::Forwarding;
    }

    void Close()
    {
        active.store(false);
        if (consumer)
        {
            consumer->Close();
        }
    }
};

// 订阅者连接协商出的下行参数，在创建转发关系前配置。
// 连接由会话拥有；闲置的协商信息不能延长连接寿命。
struct SubscriptionParameters
{
    std::string rid;
    rtsp::RtpSenderTrackConfig config;
    std::weak_ptr<IMediaTransport> transport;
    CodecId codec = CodecId::Unknown;
};

// 暂停期间保留轨道身份和 SSRC，供后续协商恢复。
struct PausedPublishedTrack
{
    PublishedTrack track;
    std::vector<uint32_t> ssrcs;
};

}
}

#endif // PACKETIA_MEDIA_ENDPOINT_SFU_ENDPOINT_TYPES_H_
