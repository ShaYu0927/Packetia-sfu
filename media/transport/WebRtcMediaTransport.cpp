#include "WebRtcMediaTransport.h"
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string_view>

namespace media::transport
{
namespace
{
/**
 * @brief 从 `PACKETIA_QOS_PROBE_MAX_TOTAL_BPS` 读取探测期间的总发送速率上限，单位为 bit/s。
 * @return `NetworkControllerConfig`，环境变量包含有效的非零上限时配置探测控制器工厂。
 */
NetworkControllerConfig WebRtcNetworkControllerConfig()
{
    NetworkControllerConfig config;
    if (const auto* value = std::getenv("PACKETIA_QOS_PROBE_MAX_TOTAL_BPS"))
    {
        const std::string_view text(value);
        uint32_t cap_bps = 0;
        const auto end = text.data() + text.size();
        const auto parsed = std::from_chars(text.data(), end, cap_bps);
        if (parsed.ec == std::errc{} && parsed.ptr == end && cap_bps)
            config.probe_controller_factory = [cap_bps] { return std::make_unique<ProbeController>(cap_bps); };
    }
    return config;
}
}

// 保存会话线程的任务接口，并将发送侧控制器初始化为网络不可用。
WebRtcMediaTransport::WebRtcMediaTransport(uint64_t id, Dispatch dispatch, PacedSendQueue::Schedule schedule)
    : id_(id), dispatch_(std::move(dispatch)), schedule_(std::move(schedule)),
      controller_(std::make_shared<media::SendSideController>(WebRtcNetworkControllerConfig()))
{
    controller_->SetNetworkAvailable(false);
}

// 绑定会话、收集下行音频 SSRC，并创建在会话线程消费的发送队列。
bool WebRtcMediaTransport::BindSession(const std::shared_ptr<protocol::webrtc::WebRtcSession>& session)
{
    std::lock_guard<std::mutex> lock(mutex_);
    const auto weak = weak_from_this();
    if (closed_ || !dispatch_ || !schedule_ || weak.expired() || !id_ || !session ||
        session->TransportId() != id_ || !session_.expired()) return false;
    for (const auto& media : session->LocalDescription().medias)
        if (media.port && media.media == "audio" &&
            (media.direction == sdp::MediaDirection::SendOnly || media.direction == sdp::MediaDirection::SendRecv))
            for (const auto& source : media.ssrcs) audio_ssrcs_.insert(source.ssrc);
    pacer_ = std::make_shared<PacedSendQueue>(schedule_, [weak](PacedSendQueue::Packet packet) {
        const auto adapter = weak.lock();
        if (!adapter || adapter->closed_) return;
        std::shared_ptr<protocol::webrtc::WebRtcSession> session;
        {
            std::lock_guard<std::mutex> lock(adapter->mutex_);
            session = adapter->session_.lock();
        }
        if (!session) return;
        if (packet.priority == PacedSendQueue::Priority::Control)
            session->SendRtcp(std::move(packet.bytes));
        else session->SendRtpWithCompletion(std::move(packet.bytes), std::move(packet.valid), std::move(packet.on_sent));
    }, [controller = controller_] {
        const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        return controller->GetPacingRate(static_cast<uint64_t>(now_ms));
    });
    session_ = session;
    return true;
}

// 更新路径版本，清空旧路径的待发包，并通知发送侧控制器更新网络状态。
void WebRtcMediaTransport::OnNetworkPathChanged(const protocol::webrtc::WebRtcNetworkPath& path)
{
    if (closed_) return;
    path_epoch_.fetch_add(1, std::memory_order_acq_rel);
    std::shared_ptr<PacedSendQueue> pacer;
    { std::lock_guard<std::mutex> lock(mutex_); pacer = pacer_; }
    if (pacer) pacer->Reset();
    if (path.state == protocol::webrtc::WebRtcNetworkPathState::Ready)
        controller_->OnNetworkRouteChanged();
    else
        controller_->SetNetworkAvailable(false);
    // Extension point: coalesce a video key-frame request on recovered paths.
    // Keep track lookup and worker dispatch in the endpoint/application layer.
}

// 将 WebRTC 会话状态映射为媒体传输状态，优先返回本适配器的关闭状态。
MediaTransportState WebRtcMediaTransport::State() const noexcept
{
    if (closed_) return MediaTransportState::Closed;
    std::lock_guard<std::mutex> lock(mutex_);
    const auto session = session_.lock();
    if (!session) return MediaTransportState::Created;
    using State = protocol::webrtc::WebRtcSessionState;
    switch (session->State())
    {
        case State::New: return MediaTransportState::Created;
        case State::Connected: return MediaTransportState::Connected;
        case State::Closed: return MediaTransportState::Closed;
        case State::Failed: return MediaTransportState::Failed;
        default: return MediaTransportState::Connecting;
    }
}

// 保存上层收包端的弱引用，供入站 RTP 和 RTCP 分发使用。
void WebRtcMediaTransport::SetPacketSink(std::weak_ptr<IMediaPacketSink> sink)
{
    std::lock_guard<std::mutex> lock(mutex_);
    sink_ = std::move(sink);
}

// 提交普通 RTP 或 RTCP 包，返回发送队列的接收结果。
SendResult WebRtcMediaTransport::Send(MediaPacketType type, const uint8_t* data, size_t size, bool)
{
    return SendWithCompletion(type, data, size, {});
}

// 提交 RTP 包，携带由底层成功发送后触发的回调。
SendResult WebRtcMediaTransport::SendRtpWithCompletion(const uint8_t* data, size_t size, bool,
                                                        std::function<void()> on_sent)
{
    return SendWithCompletion(MediaPacketType::Rtp, data, size, std::move(on_sent));
}

// 校验包头和连接状态，选择 Pacer 队列，并保存发送前检查和随包信息。
SendResult WebRtcMediaTransport::SendWithCompletion(MediaPacketType type, const uint8_t* data,
                                                     size_t size, std::function<void()> on_sent,
                                                     std::function<bool()> valid,
                                                     std::optional<RtpProbePacing> probe,
                                                     std::optional<RtpVideoFrame> frame,
                                                     std::optional<RtpQueueTag> media_tag)
{
    const auto epoch = path_epoch_.load(std::memory_order_acquire);
    if (IsClosed()) return SendResult::Closed;
    if (!IsWritable()) return SendResult::NotWritable;
    if (!data || !size || size > 65507 || (type != MediaPacketType::Rtp && type != MediaPacketType::Rtcp)) return SendResult::Failed;
    if (type == MediaPacketType::Rtp && (size < 12 || (data[0] >> 6) != 2)) return SendResult::Failed;
    const auto weak = weak_from_this();
    if (weak.expired()) return SendResult::Failed;
    std::shared_ptr<PacedSendQueue> pacer;
    auto priority = PacedSendQueue::Priority::Control;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        pacer = pacer_;
        if (type == MediaPacketType::Rtp)
        {
            const auto ssrc = (uint32_t{data[8]} << 24) | (uint32_t{data[9]} << 16) | (uint32_t{data[10]} << 8) | data[11];
            if (probe) priority = PacedSendQueue::Priority::Probe;
            else priority = audio_ssrcs_.count(ssrc) ? PacedSendQueue::Priority::Audio : PacedSendQueue::Priority::Media;
        }
    }
    if (!pacer) return SendResult::NotWritable;
    // 包在排队期间可能遇到路径切换或订阅状态变化，发送前重新检查。
    auto can_send = [weak, epoch, valid = std::move(valid), media_tag] {
        const auto current = weak.lock();
        if (!current || current->closed_) return false;
        if (current->path_epoch_.load(std::memory_order_acquire) != epoch) return false;
        if (media_tag && (!media_tag->owner ||
            media_tag->generation != media_tag->owner->generation.load())) return false;
        return !valid || valid();
    };
    const auto result = pacer->Send(priority, data, size, std::move(can_send), std::move(on_sent),
                                   probe, frame, std::move(media_tag));
    switch (result)
    {
        case PacedSendQueue::Result::Accepted: return SendResult::Ok;
        case PacedSendQueue::Result::Full: return SendResult::NotWritable;
        case PacedSendQueue::Result::Stale: return SendResult::NotWritable;
        default: return SendResult::Closed;
    }
}

// 入队前检查上层发送条件，并将同一检查和可选帧标记随包传给 Pacer。
SendResult WebRtcMediaTransport::SendWithValidity(MediaPacketType type, const uint8_t* data, size_t size,
                                                 bool, std::function<bool()> valid,
                                                 std::function<void()> on_sent, std::optional<RtpVideoFrame> frame,
                                                 std::optional<RtpQueueTag> media_tag)
{
    if (media_tag && (!media_tag->owner ||
        media_tag->generation != media_tag->owner->generation.load())) return SendResult::NotWritable;
    if (valid && !valid()) return SendResult::NotWritable;
    return SendWithCompletion(type, data, size, std::move(on_sent), std::move(valid), {}, frame,
                              std::move(media_tag));
}

// 提交探测 RTP 包，携带探测轮次和发包间隔。
SendResult WebRtcMediaTransport::SendProbeRtp(const uint8_t* data, size_t size, RtpProbePacing probe,
                                            std::function<bool()> valid, std::function<void()> on_sent)
{
    if (valid && !valid()) return SendResult::NotWritable;
    return SendWithCompletion(MediaPacketType::Rtp, data, size, std::move(on_sent), std::move(valid), probe);
}

// 读取 Pacer 的队列快照，会话尚未绑定时返回默认统计值。
PacedSendQueue::Stats WebRtcMediaTransport::GetPacerStats() const
{
    std::shared_ptr<PacedSendQueue> pacer;
    { std::lock_guard<std::mutex> lock(mutex_); pacer = pacer_; }
    return pacer ? pacer->GetStats() : PacedSendQueue::Stats{};
}

// 校验入站包，将 RTCP 先交给发送侧控制器处理，再向上层分发有效包。
MediaPacketIngressResult WebRtcMediaTransport::OnMediaPacket(ReceivedMediaPacket packet)
{
    if (IsClosed()) return MediaPacketIngressResult::Closed;
    if (!IsWritable() || !packet.IsValid() || packet.transport_id != id_) return MediaPacketIngressResult::Dropped;
    if (packet.type == MediaPacketType::Rtcp &&
        !controller_->OnRtcpPacket(packet.Data(), packet.Size(), packet.receive_time_ms))
        return MediaPacketIngressResult::Dropped;
    std::shared_ptr<IMediaPacketSink> sink;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        sink = sink_.lock();
    }
    return sink ? sink->OnMediaPacket(std::move(packet)) : MediaPacketIngressResult::Closed;
}

// 关闭发送队列、解除收包绑定，并向会话线程投递停止任务。
void WebRtcMediaTransport::Close()
{
    if (closed_.exchange(true)) return;
    controller_->SetNetworkAvailable(false);
    std::weak_ptr<protocol::webrtc::WebRtcSession> session;
    std::shared_ptr<PacedSendQueue> pacer;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        sink_.reset();
        session = session_;
        pacer = pacer_;
    }
    if (pacer) pacer->Close();
    if (dispatch_) dispatch_([session] { if (auto owner = session.lock()) owner->stop(); });
}


size_t WebRtcMediaTransport::DiscardQueuedMedia(const std::shared_ptr<const MediaQueueState>& owner, uint64_t new_generation)
{
    std::shared_ptr<PacedSendQueue> pacer;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        pacer = pacer_;
    }
    return pacer ? pacer->DiscardMedia(owner, new_generation) : 0;
}
}
