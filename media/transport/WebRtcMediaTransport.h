#ifndef PACKETIA_WEBRTC_MEDIA_TRANSPORT_H
#define PACKETIA_WEBRTC_MEDIA_TRANSPORT_H

#include "IMediaTransport.h"
#include "WebRtcSession.h"
#include "SendSideController.h"
#include "PacedSendQueue.h"
#include <functional>
#include <mutex>
#include <unordered_set>

namespace media::transport
{

class WebRtcMediaTransport final : public IMediaTransport, public IMediaPacketSink,
                                  public std::enable_shared_from_this<WebRtcMediaTransport>
{
public:
    using Dispatch = std::function<bool(std::function<void()>)>;

    /**
     * @brief 创建 WebRTC 媒体传输适配器，并初始化发送侧控制器。
     * @param id `uint64_t` 传输 ID，须与绑定会话的传输 ID 一致。
     * @param dispatch `Dispatch` 向会话线程投递任务的回调。
     * @param schedule `PacedSendQueue::Schedule` 按毫秒延时在会话线程唤醒 Pacer 的回调。
     */
    WebRtcMediaTransport(uint64_t id, Dispatch dispatch, PacedSendQueue::Schedule schedule);

    /**
     * @brief 绑定会话、收集下行音频 SSRC，并创建 Pacer。
     * @param session `const std::shared_ptr<protocol::webrtc::WebRtcSession>&` 待绑定的 WebRTC 会话。
     * @return `bool`，绑定成功时返回 `true`。
     */
    bool BindSession(const std::shared_ptr<protocol::webrtc::WebRtcSession>& session);

    /**
     * @brief 获取适配器的传输标识。
     * @return `uint64_t`，用于匹配 WebRTC 会话与入站媒体包的传输 ID。
     */
    uint64_t Id() const noexcept override { return id_; }

    /**
     * @brief 获取媒体传输协议类型。
     * @return `MediaTransportProtocol`，固定为 `MediaTransportProtocol::WebRtc`。
     */
    MediaTransportProtocol Protocol() const noexcept override { return MediaTransportProtocol::WebRtc; }

    /**
     * @brief 将会话状态映射为媒体传输状态。
     * @return `MediaTransportState`，适配器已关闭时返回 `Closed`，无绑定会话时返回 `Created`。
     */
    MediaTransportState State() const noexcept override;

    /**
     * @brief 将 RTP 或 RTCP 包提交给 Pacer，由会话线程加密并发送。
     * @param type `MediaPacketType` 包类型，支持 RTP 和 RTCP。
     * @param data `const uint8_t*` 待发送的明文包数据，入队时复制。
     * @param size `size_t` 包长度，单位为字节。
     * @param retransmit `bool` 通用接口的重传标志，本实现忽略该值。
     * @return `SendResult`，入队成功返回 `Ok`，队列已满返回 `NotWritable`。
     */
    SendResult Send(MediaPacketType type, const uint8_t* data, size_t size, bool retransmit = false) override;

    /**
     * @brief 提交 RTP 包并注册发送完成回调。
     * @param data `const uint8_t*` 待发送的明文 RTP 包数据，入队时复制。
     * @param size `size_t` 包长度，单位为字节。
     * @param retransmit `bool` 通用接口的重传标志，本实现忽略该值。
     * @param on_sent `std::function<void()>` 底层成功发出 RTP 包后触发的回调，可以为空。
     * @return `SendResult`，返回包的入队结果。
     */
    SendResult SendRtpWithCompletion(const uint8_t* data, size_t size, bool retransmit,
                                     std::function<void()> on_sent) override;

    /**
     * @brief 在入队前和发送前检查上层条件，并随包传递可选帧标记。
     * @param type `MediaPacketType` 包类型，支持 RTP 和 RTCP。
     * @param data `const uint8_t*` 待发送的明文包数据，入队时复制。
     * @param size `size_t` 包长度，单位为字节。
     * @param retransmit `bool` 通用接口的重传标志，本实现忽略该值。
     * @param valid `std::function<bool()>` 可跨线程调用的发送条件，返回 `true` 表示允许发送。
     * @param on_sent `std::function<void()>` 底层成功发出 RTP 包后触发的可选回调。
     * @param frame `std::optional<RtpVideoFrame>` 下行视频帧的 SSRC、RTP 时间戳和帧尾标记。
     * @param media_tag 可选的订阅归属和切层代次，随包传递到发送队列。
     * @return `SendResult`，入队前条件不满足时返回 `NotWritable`，其余情况返回入队结果。
     */
    SendResult SendWithValidity(MediaPacketType type, const uint8_t* data, size_t size, bool retransmit,
                               std::function<bool()> valid, std::function<void()> on_sent = {},
                               std::optional<RtpVideoFrame> frame = {},
                               std::optional<RtpQueueTag> media_tag = {}) override;

    /**
     * @brief 将 RTP 探测包提交到 Pacer 的探测队列。
     * @param data `const uint8_t*` 待发送的明文 RTP 包数据，入队时复制。
     * @param size `size_t` 包长度，单位为字节。
     * @param probe `RtpProbePacing` 探测轮次 ID 和发包间隔，间隔单位为毫秒。
     * @param valid `std::function<bool()>` 可跨线程调用的发送条件，返回 `true` 表示允许发送。
     * @param on_sent `std::function<void()>` 底层成功发出探测包后触发的可选回调。
     * @return `SendResult`，入队前条件不满足时返回 `NotWritable`，其余情况返回入队结果。
     */
    SendResult SendProbeRtp(const uint8_t* data, size_t size, RtpProbePacing probe,
                           std::function<bool()> valid, std::function<void()> on_sent) override;

    /** @brief 关闭 Pacer、解除收包绑定，并向会话线程投递停止任务。 */
    void Close() override;

    /**
     * @brief 设置入站 RTP 和 RTCP 的接收端。
     * @param sink `std::weak_ptr<IMediaPacketSink>` 上层接收端的弱引用，传空引用可解除绑定。
     */
    void SetPacketSink(std::weak_ptr<IMediaPacketSink> sink) override;

    /**
     * @brief 校验并分发入站包，RTCP 先交给发送侧控制器处理。
     * @param packet `ReceivedMediaPacket` 入站媒体包，按值接收以便转移给上层接收端。
     * @return `MediaPacketIngressResult`，校验失败返回 `Dropped`，关闭或接收端缺失时返回 `Closed`。
     *         成功分发后返回上层处理结果。
     */
    MediaPacketIngressResult OnMediaPacket(ReceivedMediaPacket packet) override;

    /**
     * @brief 获取此连接共享的带宽估计和发包速率控制器。
     * @return `std::shared_ptr<media::SendSideController>`，发送侧控制器的共享指针。
     */
    std::shared_ptr<media::SendSideController> GetSendSideController() override { return controller_; }

    /**
     * @brief 在会话线程处理网络路径变化，清空旧路径的待发包并更新发送侧控制器。
     * @param path `const protocol::webrtc::WebRtcNetworkPath&` 会话的路径状态，由 `WebRtcSessionOptions::onNetworkPathChanged` 提供。
     */
    void OnNetworkPathChanged(const protocol::webrtc::WebRtcNetworkPath& path);

    /**
     * @brief 获取 Pacer 的队列统计快照。
     * @return `PacedSendQueue::Stats`，Pacer 尚未创建时返回默认统计值。
     */
    PacedSendQueue::Stats GetPacerStats() const;

    size_t DiscardQueuedMedia(const std::shared_ptr<const MediaQueueState>& owner, uint64_t new_generation) override;

private:
    /**
     * @brief 校验包和连接状态，选择 Pacer 队列，并记录入队时的路径版本。
     * @param type `MediaPacketType` 用于区分 RTP 和 RTCP。
     * @param data `const uint8_t*` 待发送的明文包数据，入队时复制。
     * @param size `size_t` 包长度，单位为字节。
     * @param on_sent `std::function<void()>` 底层成功发出 RTP 包后触发的可选回调。
     * @param valid `std::function<bool()>` 上层的可选发送条件，在发送前检查。
     * @param probe `std::optional<RtpProbePacing>` 可选的探测轮次和包间隔，用于选择探测队列。
     * @param frame `std::optional<RtpVideoFrame>` 可选的帧标记，随包保存在队列中。
     * @retval SendResult::Ok Pacer 已接收该包。
     * @retval SendResult::NotWritable 连接不可写、Pacer 尚未创建或入队被拒绝。
     * @retval SendResult::Failed 包参数或 RTP 头无效，或适配器缺少共享所有权。
     * @retval SendResult::Closed 连接或 Pacer 已关闭。
     */
    SendResult SendWithCompletion(MediaPacketType type, const uint8_t* data, size_t size,
                                  std::function<void()> on_sent, std::function<bool()> valid = {},
                                  std::optional<RtpProbePacing> probe = {}, std::optional<RtpVideoFrame> frame = {},
                                  std::optional<RtpQueueTag> media_tag = {});
    const uint64_t id_;
    const Dispatch dispatch_;
    const PacedSendQueue::Schedule schedule_;
    std::atomic<bool> closed_{false};
    std::atomic<uint64_t> path_epoch_{0};
    mutable std::mutex mutex_;
    std::weak_ptr<protocol::webrtc::WebRtcSession> session_;
    std::weak_ptr<IMediaPacketSink> sink_;
    std::shared_ptr<PacedSendQueue> pacer_;
    std::unordered_set<uint32_t> audio_ssrcs_;
    const std::shared_ptr<media::SendSideController> controller_;
};
}
#endif
