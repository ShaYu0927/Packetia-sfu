#ifndef PACKETIA_MEDIA_QUALITY_SENDSIDECONTROLLER_H_
#define PACKETIA_MEDIA_QUALITY_SENDSIDECONTROLLER_H_

#include "GoogCcNetworkController.h"
#include "PacketHistory.h"
#include "TransportFeedbackAdapter.h"
#include "TransportSequenceAllocator.h"
#include "DownlinkBandwidthAllocator.h"
#include <functional>
#include <memory>
#include <mutex>
#include <unordered_map>

namespace media
{

class SendSideController
{
public:
    using UpdateCallback = std::function<void(const NetworkControlUpdate&)>;

    explicit SendSideController(const NetworkControllerConfig& config = {});
    std::shared_ptr<TransportSequenceAllocator> SequenceAllocator() const;
    void OnPacketSent(const PacketSendInfo& packet);
    uint64_t PathEpoch() const;
    bool OnPacketSentForPath(const PacketSendInfo& packet, uint64_t path_epoch);
    void RegisterSender(uint32_t ssrc, uint32_t clock_rate);
    void UnregisterSender(uint32_t ssrc);
    bool OnRtcpPacket(const uint8_t* data, size_t size, uint64_t receive_time_ms);
    void OnReceiverFeedback(const WeakNetFeedback& feedback);
    // Driven by the owning media worker even when RTP/RTCP stops arriving.
    // Like route changes, a timeout publishes one empty update to clear rates.
    void OnProcessInterval(uint64_t now_ms);
    // An empty result means a timeout was published and callers should read
    // the budget again after the callbacks have run.
    std::optional<DownlinkBandwidthBudget> ProcessIntervalAndGetBudget(uint64_t now_ms);
    void SetNetworkAvailable(bool available);
    // Usable new ICE path, even if availability remained true (NAT rebind).
    // Clear old feedback/estimate while preserving sender and TWCC identity.
    void OnNetworkRouteChanged();
    void SetUpdateCallback(UpdateCallback callback);
    NetworkControlUpdate GetNetworkState() const;
    // Independent listeners avoid replacing the application's update callback.
    // Notifications run outside mutex_; listeners should only schedule work.
    using BudgetObserverId = uint64_t;
    BudgetObserverId AddBudgetObserver(std::function<void()> observer);
    void RemoveBudgetObserver(BudgetObserverId id);
    DownlinkBandwidthBudget GetBandwidthBudget() const;
    ProbeDecision GetProbeDecision(const ProbeRequest& request);
    std::optional<ProbePlan> StartProbe(ProbePlan plan, uint64_t now_ms, uint64_t path_epoch);
    void OnProbeEvent(const ProbeEvent& event);
    uint32_t GetPacingRate(uint64_t now_ms) const;
    bool IsProbeActive(int cluster_id, uint64_t now_ms) const;
    std::optional<ProbeResult> LastProbeResult() const;
    TransportDiagnostics GetDiagnostics(uint64_t now_ms) const;

private:
    void NotifyBudgetObservers();
    bool ProcessInterval(uint64_t now_ms, DownlinkBandwidthBudget* budget);
    bool ProcessIntervalLocked(uint64_t now_ms);
    DownlinkBandwidthBudget GetBandwidthBudgetLocked() const;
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
    // 持有 mutex_ 时调用，检查当前探测的路径、版本、结果和有效期。
    bool ProbeActiveLocked(uint64_t now_ms) const;
    // 下一个带宽预算监听编号，供注册和注销时使用。
    BudgetObserverId next_observer_id_ = 1;
    // 带宽预算变化时通知的监听回调，按注册编号保存。
    std::unordered_map<BudgetObserverId, std::function<void()>> budget_observers_;
    // 发送轨道的 SSRC 到 RTP 时钟频率的映射，用于换算 RR 的抖动值。
    std::unordered_map<uint32_t, uint32_t> sender_clock_rates_;
    std::unordered_map<int64_t, PendingMediaLoss> pending_media_loss_;  /* 扩展 TWCC 序号 -> 首次报告缺失的时间（ms） */
    std::vector<LossReport> ready_media_loss;
};
}

#endif // PACKETIA_MEDIA_QUALITY_SENDSIDECONTROLLER_H_
