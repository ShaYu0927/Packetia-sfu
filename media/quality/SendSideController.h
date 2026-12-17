#ifndef PACKETIA_MEDIA_QUALITY_SENDSIDECONTROLLER_H_
#define PACKETIA_MEDIA_QUALITY_SENDSIDECONTROLLER_H_

#include "GoogCcNetworkController.h"
#include "PacketHistory.h"
#include "TransportFeedbackAdapter.h"
#include "TransportSequenceAllocator.h"
#include "DownlinkBandwidthAllocator.h"
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace media
{

class SendSideController
{
public:
    using UpdateCallback = std::function<void(const NetworkControlUpdate&)>;

    /**
     * @brief 初始化此连接的发送侧拥塞控制和 TWCC 序号分配器。
     * @param config `const NetworkControllerConfig&` 初始网络状态、码率约束、反馈超时和算法配置。
     */
    explicit SendSideController(const NetworkControllerConfig& config = {});

    /**
     * @brief 获取同一连接上各发送轨道共用的 TWCC 序号分配器。
     * @return `std::shared_ptr<TransportSequenceAllocator>`，序号分配器的共享指针。
     */
    std::shared_ptr<TransportSequenceAllocator> SequenceAllocator() const;

    /**
     * @brief 在网络可用时记录已发送的包，并更新发送统计。
     * @param packet `const PacketSendInfo&` 发送记录，包含 TWCC 序号、发送时间、字节数和探测信息。
     */
    void OnPacketSent(const PacketSendInfo& packet);

    /**
     * @brief 获取当前路径的版本号，供异步发送回调保存。
     * @return `uint64_t`，当前路径版本号。
     */
    uint64_t PathEpoch() const;

    /**
     * @brief 将当前路径上已成功发送的包计入发送历史和统计。
     * @param packet `const PacketSendInfo&` 已发送包的记录。
     * @param path_epoch `uint64_t` 提交发送时保存的路径版本号。
     * @return `bool`，网络可用且路径版本匹配时返回 `true`。
     */
    bool OnPacketSentForPath(const PacketSendInfo& packet, uint64_t path_epoch);

    /**
     * @brief 注册发送轨道的 RTP 时钟，用于将 RR 抖动值换算为毫秒。
     * @param ssrc `uint32_t` 下行发送轨道的 SSRC。
     * @param clock_rate `uint32_t` RTP 时钟频率，单位为 Hz。
     */
    void RegisterSender(uint32_t ssrc, uint32_t clock_rate);

    /**
     * @brief 删除发送轨道的 RTP 时钟登记。
     * @param ssrc `uint32_t` 要移除的下行发送轨道 SSRC。
     */
    void UnregisterSender(uint32_t ssrc);

    /**
     * @brief 解析 RTCP，处理 TWCC 逐包反馈和 RR 接收端统计。
     * @details TWCC 用于带宽估计。近期没有 TWCC 时，RR 提供丢包率、抖动和 RTT。
     *          近期已有 TWCC 时，RR 只补充有效的 RTT。
     * @param data `const uint8_t*` 已解密的 RTCP 数据。
     * @param size `size_t` 数据长度，单位为字节。
     * @param receive_time_ms `uint64_t` 本端收到 RTCP 的单调时间，单位为毫秒。
     * @return `bool`，解析成功返回 `true`，解析失败返回 `false`。
     */
    bool OnRtcpPacket(const uint8_t* data, size_t size, uint64_t receive_time_ms);

    /**
     * @brief 处理已解析的接收端统计，近期有 TWCC 时用它补充 RTT。
     * @param feedback `const WeakNetFeedback&` 接收端反馈，包含丢包率、抖动和 RTT。
     */
    void OnReceiverFeedback(const WeakNetFeedback& feedback);

    /**
     * @brief 由媒体工作线程定期推进丢包确认、反馈超时和探测到期检查。
     * @details 即使 RTP 和 RTCP 停止到达也应调用。控制状态因超时被清除时会发布一次空更新。
     * @param now_ms `uint64_t` 当前本端单调时间，单位为毫秒。
     */
    void OnProcessInterval(uint64_t now_ms);

    /**
     * @brief 推进定时处理，并在本轮未发布更新时直接读取下行预算。
     * @param now_ms `uint64_t` 当前本端单调时间，单位为毫秒。
     * @return `std::optional<DownlinkBandwidthBudget>`，有值时为预算快照。
     *         空值表示已发布更新，调用方应在回调结束后重读预算。
     */
    std::optional<DownlinkBandwidthBudget> ProcessIntervalAndGetBudget(uint64_t now_ms);

    /**
     * @brief 更新网络可用性，状态改变时重置反馈历史、估值和探测状态。
     * @param available `bool` 当前网络路径是否可用。
     */
    void SetNetworkAvailable(bool available);

    /**
     * @brief 切换到已可用的新 ICE 路径，并清除旧路径的反馈和带宽估计。
     * @details 持续可用的路径发生 NAT 重绑定时也应调用。发送轨道登记和 TWCC 序号沿用连接内的记录。
     */
    void OnNetworkRouteChanged();

    /**
     * @brief 设置应用层的网络控制更新回调。
     * @param callback `UpdateCallback` 在互斥锁外执行的回调，传空可清除此回调。
     */
    void SetUpdateCallback(UpdateCallback callback);

    /**
     * @brief 读取当前网络控制状态。
     * @return `NetworkControlUpdate`，包括目标码率、Pacer 配置等当前可用的控制结果。
     */
    NetworkControlUpdate GetNetworkState() const;

    using BudgetObserverId = uint64_t;

    /**
     * @brief 注册独立的带宽预算监听器，在应用层更新回调之外接收通知。
     * @param observer `std::function<void()>` 在互斥锁外执行的回调，回调用于投递后续工作。
     * @return `BudgetObserverId`，注册成功时返回监听编号，注册失败时返回 `0`。
     */
    BudgetObserverId AddBudgetObserver(std::function<void()> observer);

    /**
     * @brief 注销带宽预算监听器。
     * @param id `BudgetObserverId` 注册时返回的监听编号。
     */
    void RemoveBudgetObserver(BudgetObserverId id);

    /**
     * @brief 读取下行分配所需的带宽预算。
     * @return `DownlinkBandwidthBudget`，包含目标码率、反馈时间、估值有效性和路径版本。
     */
    DownlinkBandwidthBudget GetBandwidthBudget() const;

    /**
     * @brief 检查路径状态，并根据探测策略评估本轮请求。
     * @param request `const ProbeRequest&` 本轮探测的路径版本、当前时间和带宽需求。
     * @return `ProbeDecision`，包含可选探测计划和决策原因。
     */
    ProbeDecision GetProbeDecision(const ProbeRequest& request);

    /**
     * @brief 校验探测计划，限制码率、时长和字节数，再登记新一轮探测。
     * @param plan `ProbePlan` 待启动的计划，在本函数内补齐轮次编号和运行参数。
     * @param now_ms `uint64_t` 探测启动时的本端单调时间，单位为毫秒。
     * @param path_epoch `uint64_t` 生成计划时的路径版本号。
     * @return `std::optional<ProbePlan>`，启动成功时为实际计划，请求被拒绝时为空。
     */
    std::optional<ProbePlan> StartProbe(ProbePlan plan, uint64_t now_ms, uint64_t path_epoch);

    /**
     * @brief 将当前路径和探测版本的事件交给控制器，并发布由此产生的更新。
     * @param event `const ProbeEvent&` 探测事件，携带轮次计划、路径版本和事件时间。
     */
    void OnProbeEvent(const ProbeEvent& event);

    /**
     * @brief 获取 Pacer 当前应使用的发送速率，探测有效时纳入探测速率。
     * @param now_ms `uint64_t` 用于检查探测有效期的本端单调时间，单位为毫秒。
     * @return `uint32_t`，发送速率，单位为 bit/s，网络不可用时返回 `0`。
     */
    uint32_t GetPacingRate(uint64_t now_ms) const;

    /**
     * @brief 判断指定的探测轮次是否仍然有效。
     * @param cluster_id `int` 要检查的探测轮次编号。
     * @param now_ms `uint64_t` 当前本端单调时间，单位为毫秒。
     * @return `bool`，当前有效探测与该编号匹配时返回 `true`。
     */
    bool IsProbeActive(int cluster_id, uint64_t now_ms) const;

    /**
     * @brief 获取控制器最近一次探测的结果。
     * @return `std::optional<ProbeResult>`，尚无探测结果时为空。
     */
    std::optional<ProbeResult> LastProbeResult() const;

    /**
     * @brief 汇总连接累计计数、控制器状态和探测信息。
     * @param now_ms `uint64_t` 采集快照时的本端单调时间，单位为毫秒。
     * @return `TransportDiagnostics`，用于 QoS 日志和统计查询的快照。
     */
    TransportDiagnostics GetDiagnostics(uint64_t now_ms) const;

    /** @brief 获取 QoS 快照，同时取出待写入日志的恢复帧样本。 */
    TransportDiagnostics GetQosDiagnostics(uint64_t now_ms, std::vector<FrameBandwidthSample>& recovery_frames);

private:
    TransportDiagnostics GetDiagnosticsLocked(uint64_t now_ms) const;

    /** @brief 在锁内复制预算监听回调，再在锁外逐一执行。 */
    void NotifyBudgetObservers();

    /**
     * @brief 持锁推进定时处理，需要发布更新时在锁外通知回调和监听器。
     * @param now_ms `uint64_t` 当前本端单调时间，单位为毫秒。
     * @param[out] budget `DownlinkBandwidthBudget*` 可选输出，在本轮无需发布更新时写入预算快照。
     * @return `bool`，本轮走更新通知路径时返回 `true`。
     */
    bool ProcessInterval(uint64_t now_ms, DownlinkBandwidthBudget* budget);

    /**
     * @brief 在持有 `mutex_` 时确认超时缺包、淘汰发送记录，并推进控制器和探测状态。
     * @param now_ms `uint64_t` 当前本端单调时间，单位为毫秒。
     * @param[out] update `NetworkControlUpdate&` 确认的丢包反馈产生控制结果时写入此对象。
     * @return `bool`，已有控制状态因超时被清除时返回 `true`。
     */
    bool ProcessIntervalLocked(uint64_t now_ms, NetworkControlUpdate& update);

    /**
     * @brief 在持有 `mutex_` 时匹配 TWCC 发送记录，处理媒体缺包和探测补报。
     * @param report `const rtcpx::TransportFeedbackReport&` 已解析的一份 TWCC 报告。
     * @param receive_time_ms `uint64_t` 本端收到报告的单调时间，单位为毫秒。
     * @return `NetworkControlUpdate`，此次反馈产生的控制结果，可为空更新。
     */
    NetworkControlUpdate ProcessTransportFeedbackLocked(
        const rtcpx::TransportFeedbackReport& report, uint64_t receive_time_ms);

    // 下列采样函数由持有 mutex_ 的发送或反馈入口调用。
    void RecordSentPacketLocked(const PacketSendInfo& packet);
    bool RecordVideoFramePacketLocked(const PacketSendInfo& packet);

    /// @brief 将 TWCC 参考时间展开到连续时间轴，返回微秒值。
    int64_t UnwrapTwccReferenceLocked(int64_t wire_reference_us);

    /// @brief 用当前 TWCC 回执维护近期最小单向时延，返回微秒值。
    std::optional<int64_t> UpdateVideoDelayBaselineLocked(const TransportFeedback& feedback, int64_t clock_adjustment_us);

    /**
     * @brief 汇总 TWCC 回执，为已完整送达的多包视频帧计算带宽样本。
     * @param feedback `const TransportFeedback&` 已与发送记录匹配的反馈，包含各包的接收状态和到达时间。
     * @param reference_time_ms `uint64_t` TWCC 报告的参考时间，单位为毫秒，用于处理参考时间回绕。
     * @pre 调用方已持有 `mutex_`。
     */
    void SampleVideoFramesLocked(const TransportFeedback& feedback, uint64_t reference_time_ms);
    void ResetVideoFrameSamplingLocked();

    /**
     * @brief 在持有 `mutex_` 时从当前控制状态和配置组装下行预算。
     * @return `DownlinkBandwidthBudget`，下行带宽预算快照。
     */
    DownlinkBandwidthBudget GetBandwidthBudgetLocked() const;

    /**
     * @brief 判断最近的 TWCC 反馈是否仍可优先于 RR，调用方持有 `mutex_`。
     * @param now_ms `uint64_t` 用于比较反馈时间的本端单调时间，单位为毫秒。
     * @return `bool`，有有效 TWCC 且距今不足 1 秒时返回 `true`。
     *         `now_ms` 早于最近一次反馈时间时也返回 `true`。
     */
    bool IsTwccRecent(uint64_t now_ms) const
    {
        if (!has_twcc_)
            return false;

        if (now_ms < last_valid_twcc_receive_time_ms_)
            return true;

        return now_ms - last_valid_twcc_receive_time_ms_ < 1000;
    }

private:
    mutable std::mutex mutex_;
    // 保存码率限制、反馈超时和算法工厂，供初始化及重建控制器使用。
    NetworkControllerConfig config_;
    // 根据接收反馈更新带宽估计、发包速率和探测状态。
    GoogCcNetworkController controller_;
    // 同一条下行连接上的音视频共用的 TWCC 序号分配器。
    std::shared_ptr<TransportSequenceAllocator> sequence_allocator_;
    // 保存已发送包的信息，用于匹配 TWCC 反馈。
    PacketHistory history_;
    // 将 RTCP 中的 TWCC 报告与发送历史匹配，生成控制器所需的逐包反馈。
    TransportFeedbackAdapter adapter_;
    // 当前下行网络路径是否可用。
    bool available_;
    // 累计发送、反馈及探测等诊断计数，供日志和统计查询使用。
    TransportDiagnostics diagnostic_totals_;
    // 当前路径收到过有效的 TWCC 反馈，且反馈状态尚未清除。
    bool has_twcc_ = false;
    // 最近一次有效 TWCC 反馈在本端的接收时间，使用毫秒单调时钟。
    uint64_t last_valid_twcc_receive_time_ms_ = 0;
    // 网络控制状态更新或清除时通知调用方，在锁外执行。
    UpdateCallback update_callback_;
    // 媒体包的缺失确认窗口到期后累计的丢包数。
    uint64_t confirmed_media_loss_count_ = 0;
    // 路径代号，网络可用性或路由变化时递增，用于识别旧路径的回调和事件。
    uint64_t path_epoch_ = 1;
    // 下一轮探测的编号，在连接的生命周期内递增。
    int next_probe_cluster_id_ = 0;
    struct ActiveProbe
    {
        ProbePlan plan;       // 已生效的探测计划，含轮次编号、码率和时长。
        uint64_t started_ms;  // 启动时的本端单调时间，单位为毫秒。
        uint64_t path_epoch;  // 启动时所属的网络路径代号。
    };
    // 当前登记的探测轮次，发送前还需检查该轮是否有效。
    std::optional<ActiveProbe> active_probe_;
    /**
     * @brief 在持有 `mutex_` 时检查当前探测的路径、版本、结果和有效期。
     * @param now_ms `uint64_t` 当前本端单调时间，单位为毫秒。
     * @return `bool`，当前探测仍有效时返回 `true`。
     */
    bool ProbeActiveLocked(uint64_t now_ms) const;
    // 下一个带宽预算监听编号，供注册和注销时使用。
    BudgetObserverId next_observer_id_ = 1;
    // 带宽预算变化时通知的监听回调，按注册编号保存。
    std::unordered_map<BudgetObserverId, std::function<void()>> budget_observers_;
    // 发送轨道的 SSRC 到 RTP 时钟频率的映射，用于换算 RR 的抖动值。
    std::unordered_map<uint32_t, uint32_t> sender_clock_rates_;
    // 按扩展 TWCC 序号保存待确认的媒体包及其所属报告。
    std::unordered_map<int64_t, PendingMediaLoss> pending_media_loss_;

    struct VideoFrameBoundary
    {
        uint16_t rtp_sequence;
        uint32_t rtp_timestamp;
        bool end_of_frame;
    };
    struct PendingVideoFrame
    {
        uint64_t first_send_ms;
        int64_t first_send_us;
        int64_t last_send_us = 0;
        uint64_t size_bytes = 0;
        unsigned sent_packets = 0;
        unsigned received_packets = 0;
        std::optional<int64_t> first_receive_us;
        std::optional<int64_t> last_receive_us;
        std::optional<uint64_t> recovery_started_ms;
        bool recovery_keyframe = false;
        bool end_sent = false;
    };
    std::unordered_map<uint32_t, VideoFrameBoundary> video_frame_boundaries_;
    std::map<std::pair<uint32_t, uint32_t>, PendingVideoFrame> pending_video_frames_;
    std::unordered_map<uint32_t, uint64_t> video_recovery_started_ms_;
    std::vector<FrameBandwidthSample> video_recovery_frames_;
    std::optional<int64_t> last_twcc_reference_us_;
    // 每份反馈的最小单向时间差，按本端反馈接收时间保存。
    std::deque<std::pair<uint64_t, int64_t>> frame_delay_history_;
};
}

#endif // PACKETIA_MEDIA_QUALITY_SENDSIDECONTROLLER_H_
