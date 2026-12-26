#ifndef PACKETIA_MEDIA_ENDPOINT_DOWNLINK_TRACK_MANAGER_H_
#define PACKETIA_MEDIA_ENDPOINT_DOWNLINK_TRACK_MANAGER_H_

#include "SfuEndpointTypes.h"
#include "SendSideController.h"
#include "QosTrace.h"

#include <unordered_map>
#include <vector>

namespace rtsp { class RtcpDispatcher; }

namespace media::endpoint
{
/**
 * @brief 管理端点的下行轨道订阅，按传输连接分配带宽并调度探测包。
 * @details 根据分配结果暂停视频或等待恢复，收齐完整关键帧后恢复转发。
 */
class DownlinkTrackManager
{
public:
    /** @brief 创建空的下行轨道管理器。 */
    DownlinkTrackManager() = default;

    /** @brief 禁用拷贝构造，避免复制订阅和 RTCP 注册关系。 */
    DownlinkTrackManager(const DownlinkTrackManager&) = delete;

    /** @brief 禁用拷贝赋值，避免覆盖正在管理的订阅。 */
    DownlinkTrackManager& operator=(const DownlinkTrackManager&) = delete;

    struct Callbacks
    {
        std::function<void()> source_closed;
        rtsp::RtpSenderTrack::KeyFrameRequestCallback request_keyframe;
        rtsp::RtpSenderTrack::RetransmitScheduler schedule_retransmit;
    };

    /** @brief 清理订阅及其 RTCP 注册和带宽观察关系。 */
    ~DownlinkTrackManager();

    /**
     * @brief 设置用于注册下行 RTP 发送器的 RTCP 分发器。
     * @param dispatcher 外部持有的分发器。更换分发器前须清空现有订阅。
     */
    void SetDispatcher(rtsp::RtcpDispatcher* dispatcher);

    /**
     * @brief 校验并保存创建下行发送器所需的协商参数。
     * @param id 下行订阅 ID。
     * @param config 发送器配置，包括 SSRC、负载类型、时钟频率和 RTP 扩展。
     * @param transport 订阅端的媒体传输连接。
     * @param codec 该轨道使用的编解码格式。
     * @return 参数保存成功时返回 true，配置无效或与现有轨道冲突时返回 false。
     */
    bool Configure(const std::string& id, const rtsp::RtpSenderTrackConfig& config,
        std::shared_ptr<IMediaTransport> transport, CodecId codec, std::string rid = {});
    std::string RequestedRid(const std::string& id) const;

    /**
     * @brief 建立下行订阅，将其加入传输分组，并向 RTCP 分发器注册发送器。
     * @param id 已通过 Configure 保存配置的订阅 ID。
     * @param source_info 源轨道参数，用于校验编码格式和 RTP 时钟频率。
     * @param ref 媒体注册表中的轨道引用，有效时为该订阅附加消费者。
     * @param route 待初始化的订阅路由，包含源端点和目标端点。
     * @param callbacks 源轨道关闭、请求关键帧和调度重传的回调。
     * @return 订阅建立成功时返回 true，前置条件不满足时返回 false。
     */
    bool Subscribe(const std::string& id, const ::TrackInfo& source_info, MediaTrackRef ref, const std::shared_ptr<Subscription>& route, Callbacks callbacks);

    /**
     * @brief 关闭指定订阅，移除传输分组中的订阅记录并注销 RTCP 发送器。
     * @param id 要关闭的订阅 ID。
     * @return 找到并移除订阅时返回 true，订阅不存在时返回 false。
     */
    bool Unsubscribe(const std::string& id);

    /** @brief 移除已关闭或源端点已释放的订阅，以及传输连接已释放的协商参数。 */
    void Prune();

    /** @brief 移除全部订阅和协商参数，并重置 Tick 的调度时间。 */
    void Clear();

    /**
     * @brief 统计尚未关闭的订阅。
     * @return 尚未关闭的订阅数量。
     */
    size_t Count() const;

    /**
     * @brief 向指定订阅交付 RTP 包，暂停期间缓存完整关键帧及后续连续包。
     * @param route 对应的下行订阅路由。
     * @param packet 源轨道收到的 RTP 包视图。
     */
    void Deliver(const std::shared_ptr<Subscription>& route, common::BufferView packet, const std::string& rid = {},
        std::optional<uint64_t> generation = {});

    /**
     * @brief 设置请求调度下行维护的回调。
     * @param schedule 用于请求端点运行下行维护的调度函数。
     */
    void SetSchedule(std::function<void()> schedule) { schedule_ = std::move(schedule); }

    /**
     * @brief 推进发送器维护、按连接分配带宽，并处理关键帧请求和 Padding 探测。
     * @param now_ms 当前单调时钟时间，单位为毫秒。
     * @param force 为 true 时跳过本次 Tick 的最小间隔检查。
     */
    void Tick(uint64_t now_ms, bool force = false);

    /**
     * @brief 更新指定订阅的带宽策略，并立即重新执行下行维护。
     * @param id 下行订阅 ID。
     * @param policy 新的带宽策略，包括是否启用、优先级和码率提示。
     * @return 更新成功时返回 true，订阅不存在或已关闭时返回 false。
     */
    bool SetPolicy(const std::string& id, const DownlinkSubscriptionPolicy& policy);

    /**
     * @brief 设置指定音频订阅的消费者暂停状态。
     * @param id 音频订阅 ID。
     * @param muted 为 true 时暂停音频交付，为 false 时恢复。
     * @param[out] changed 成功且暂停状态实际变化时为 true。
     * @return 设置成功时返回 true，订阅无效或消费者更新失败时返回 false。
     */
    bool SetAudioMuted(const std::string& id, bool muted, bool& changed);

    /**
     * @brief 查询指定订阅的带宽状态、策略和所需码率。
     * @param id 下行订阅 ID。
     * @return 当前状态快照，订阅不存在或已关闭时返回 std::nullopt。
     */
    std::optional<DownlinkBandwidthStatus> GetStatus(const std::string& id) const;

private:
    rtsp::RtcpDispatcher* dispatcher_ = nullptr;
    std::unordered_map<std::string, SubscriptionParameters> parameters_;
    std::unordered_map<std::string, std::shared_ptr<Subscription>> subscriptions_;
    enum class ProbePurpose { Resume, Upgrade };
    struct TransportGroup
    {
        std::shared_ptr<SendSideController> controller;
        std::weak_ptr<IMediaTransport> transport;
        uint64_t transport_id = 0;
        std::vector<std::string> subscription_ids;
        QosTrace trace;
        std::optional<ProbeDecisionReason> last_probe_reason;
        SendSideController::BudgetObserverId observer = 0;
        DownlinkBandwidthAllocator allocator;
        uint64_t path_epoch = 0;
        std::optional<uint64_t> last_probe_ms;
        std::optional<uint64_t> probe_started_ms;
        std::string probe_track;
        ProbePurpose probe_purpose = ProbePurpose::Resume;
        size_t probe_from_layer = 0;
        size_t probe_to_layer = 0;
        uint64_t probe_media_generation = 0;
        std::optional<ProbePlan> probe_plan;
        uint64_t probe_generation = 0;
        uint64_t probe_bytes = 0;
    };
    std::unordered_map<uint64_t, TransportGroup> transports_;
    std::function<void()> schedule_;
    uint64_t next_tick_ms_ = 0;

    /**
     * @brief 在启用 QoS 日志且轨道状态变化时写入状态迁移事件。
     * @param route 发生状态变化的订阅。
     * @param before 变更前的带宽状态。
     * @param reason 触发状态变化的原因。
     * @param now_ms 当前单调时钟时间，单位为毫秒。
     */
    void TraceState(const Subscription& route, DownlinkBandwidthState before, const char* reason, uint64_t now_ms,
                    std::optional<size_t> pacer_discarded_packets = std::nullopt) const;

    /** @brief 从完整关键帧恢复转发。发送失败时重新等待关键帧。 */
    void SendRecoveredVideo(Subscription& route, const rtsp::VideoResumeBuffer::Frame& packets,
                            const char* reason, uint64_t now_ms) const;

    /** @brief 应用视频带宽分配，放行时优先发送暂停期间缓存的关键帧。 */
    void ApplyVideoAllocation(Subscription& route, const DownlinkAllocation& allocation,
                              bool network_available, uint64_t now_ms) const;

    /**
     * @brief 依次使用源轨道的实测码率、策略提示或音视频默认值估算订阅需求。
     * @param route 要估算的下行订阅。
     * @return 分配带宽时使用的所需码率，单位为 bit/s。
     */
    uint32_t RequiredBitrate(const Subscription& route) const;

    /**
     * @brief 推进传输分组的探测，检查现有探测是否结束，并按需启动或投递 Padding。
     * @param group 要维护的传输分组。
     * @param budget 该连接当前的带宽预算。
     * @param demands 该连接上各订阅的带宽需求。
     * @param now_ms 当前单调时钟时间，单位为毫秒。
     */
    void Probe(TransportGroup& group, const DownlinkBandwidthBudget& budget, const std::vector<DownlinkDemand>& demands, uint64_t now_ms);

    /**
     * @brief 选择待恢复或待升层的视频轨道，向发送侧控制器申请并启动探测。
     * @param group 要启动探测的传输分组。
     * @param budget 该连接当前的带宽预算，用于校验路径和执行上限。
     * @param demands 该连接上各订阅的需求，用于计算活跃媒体占用和恢复门槛。
     * @param now_ms 当前单调时钟时间，单位为毫秒。
     * @return 探测已启动时返回 true，未找到候选轨道或计划未获准时返回 false。
     */
    bool TryStartProbe(TransportGroup& group, const DownlinkBandwidthBudget& budget,
        const std::vector<DownlinkDemand>& demands, uint64_t now_ms);

    /** @brief 校验本轮探测仍对应同一媒体代次、状态和有效编码层。 */
    bool ProbeTargetValid(const TransportGroup& group, uint64_t now_ms) const;

    /**
     * @brief 按已过时间计算本轮 Padding 投递额度，并带上包间隔提交给发送器。
     * @param group 正在执行探测的传输分组。
     * @param now_ms 当前单调时钟时间，用于计算额度，单位为毫秒。
     */
    void SendProbePadding(TransportGroup& group, uint64_t now_ms);

    /**
     * @brief 向控制器报告探测执行完成或中止，并清理该轮探测状态。
     * @param group 要结束探测的传输分组。
     * @param now_ms 当前单调时钟时间，单位为毫秒。
     * @param type 探测执行事件类型，取 Finished 或 Aborted。
     */
    void FinishProbe(TransportGroup& group, uint64_t now_ms, ProbeEventType type);
};
}
#endif
