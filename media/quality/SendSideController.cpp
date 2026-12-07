#include "SendSideController.h"
#include "RtcpReciver.h"
#include <utility>
#include <chrono>
#include <limits>
#include <algorithm>

namespace media
{
namespace
{

class FeedbackCollector final : public rtcpx::IRtcpObserver
{
public:
    std::vector<rtcpx::TransportFeedbackReport> reports;
    std::vector<rtcpx::RrBlock> receiver_reports;
    void OnTransportFeedback(const rtcpx::TransportFeedbackReport& report) override
    { reports.push_back(report); }
    void OnReceiverReport(uint32_t, uint32_t ssrc, uint8_t lost, int32_t cumulative,
                          uint32_t highest, uint32_t jitter, uint32_t lsr, uint32_t dlsr) override
    { receiver_reports.push_back({ssrc, lost, cumulative, highest, jitter, lsr, dlsr}); }
    void OnSenderReport(uint32_t, uint64_t, uint32_t, uint32_t, uint32_t) override {}
    void OnNack(uint32_t, uint32_t, const uint16_t*, size_t) override {}
    void OnPli(uint32_t, uint32_t) override {}
    void OnFir(uint32_t, uint32_t, uint8_t) override {}
    void OnBye(uint32_t) override {}
    void OnRttUpdated(uint32_t, uint32_t) override {}
};

uint32_t RttMs(uint32_t lsr, uint32_t dlsr)
{
    if (lsr == 0) return 0;
    using namespace std::chrono;
    const auto now = system_clock::now().time_since_epoch();
    const auto seconds = duration_cast<std::chrono::seconds>(now);
    const auto nanos = duration_cast<nanoseconds>(now - seconds).count();
    const uint64_t ntp_seconds = seconds.count() + 2208988800ULL;
    const uint32_t compact = static_cast<uint32_t>((ntp_seconds << 16) |
        ((static_cast<uint64_t>(nanos) << 16) / 1000000000ULL));
    const uint32_t elapsed = compact - lsr - dlsr;
    // A negative interval (modulo compact NTP) is not a valid RTT sample.
    if (elapsed > 0x7fffffffU) return 0;
    return static_cast<uint32_t>((static_cast<uint64_t>(elapsed) * 1000 + 32768) / 65536);
}
}

SendSideController::SendSideController(const NetworkControllerConfig& config)
    : config_(config), controller_(config),
      sequence_allocator_(std::make_shared<TransportSequenceAllocator>()),
      available_(config.network_available)
{
}

std::shared_ptr<TransportSequenceAllocator> SendSideController::SequenceAllocator() const
{
    return sequence_allocator_;
}

void SendSideController::OnPacketSent(const PacketSendInfo& packet)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (available_)
    {
        history_.AddPacket(packet);
        ++diagnostic_totals_.sent_packets_total;
        diagnostic_totals_.sent_rtp_bytes_total += packet.size_bytes;
        if (packet.is_probe) diagnostic_totals_.sent_probe_bytes_total += packet.size_bytes;
    }
}

uint64_t SendSideController::PathEpoch() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return path_epoch_;
}

bool SendSideController::OnPacketSentForPath(const PacketSendInfo& packet, uint64_t path_epoch)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!available_ || path_epoch_ != path_epoch) return false;
    history_.AddPacket(packet);
    ++diagnostic_totals_.sent_packets_total;
    diagnostic_totals_.sent_rtp_bytes_total += packet.size_bytes;
    if (packet.is_probe) diagnostic_totals_.sent_probe_bytes_total += packet.size_bytes;
    return true;
}

void SendSideController::RegisterSender(uint32_t ssrc, uint32_t clock_rate)
{
    std::lock_guard<std::mutex> lock(mutex_);
    sender_clock_rates_[ssrc] = clock_rate;
}

void SendSideController::UnregisterSender(uint32_t ssrc)
{
    std::lock_guard<std::mutex> lock(mutex_);
    sender_clock_rates_.erase(ssrc);
}

/**
 * @brief 处理接收到的 RTCP 数据包，并根据网络反馈更新发送端拥塞控制状态。
 *
 * 支持的主要反馈类型：
 * 1. TWCC：提供逐包的发送、接收和丢包信息，用于精细带宽估计。
 * 2. RR：提供丢包率、抖动和 RTT；没有 TWCC 时作为弱网控制依据。
 *
 * @param data            RTCP 原始数据。
 * @param size            RTCP 数据长度。
 * @param receive_time_ms 本端收到 RTCP 包的时间，单位为毫秒。
 *
 * @return true  RTCP 解析成功。
 * @return false RTCP 数据格式错误或解析失败。
 */
bool SendSideController::OnRtcpPacket(const uint8_t* data, size_t size, uint64_t receive_time_ms)
{
    FeedbackCollector collector;
    rtcpx::RtcpReceiverImpl receiver(&collector);
    if (!receiver.OnRtcpPacket(data, size)) return false;

    NetworkControlUpdate update;
    UpdateCallback callback;
    bool expired = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!available_) return true;
        expired = ProcessIntervalLocked(receive_time_ms);
         /*
         * 处理 TWCC Transport Feedback。
         *
         * TWCC 可以提供每个 RTP 包的接收状态和接收时间，
         * 控制器能够据此分析网络排队延迟、丢包和接收速率。
         */
        for (const auto& report : collector.reports)
        {
            ++diagnostic_totals_.twcc_reports_total;
            auto feedback = adapter_.Build(report, history_, receive_time_ms);
            diagnostic_totals_.unmatched_twcc_packets_total += report.packets.size() - feedback.packet_feedbacks.size();

            const auto current_window = std::make_shared<MediaLossWindow>();
            std::vector<PacketFeedback> probe_corrections;
            auto& packets = feedback.packet_feedbacks;
            const auto remaining = std::remove_if(packets.begin(), packets.end(), [&](const PacketFeedback& packet) {
                const auto& sent = packet.sent_packet;
                const auto sequence = sent.transport_sequence;
                if (sent.is_probe && !packet.received)
                {
                    return !history_.MarkReportedMissing(sequence);
                }

                if (!sent.is_probe)
                {
                    if (!packet.received)
                    {
                        const auto inserted = pending_media_loss_.try_emplace(sequence, PendingMediaLoss{receive_time_ms, current_window});
                        if (inserted.second)
                        {
                            ++current_window->pending_packets;
                        }
                        return true;
                    }
                    const auto pending = pending_media_loss_.find(sequence);
                    if (pending == pending_media_loss_.end())
                    {
                        ++current_window->report.received_packets;
                    }
                    else
                    {
                        // A late receipt belongs to the report that first marked this packet missing.
                        const auto window = pending->second.window;
                        pending_media_loss_.erase(pending);

                        ++window->report.received_packets;
                        --window->pending_packets;
                        if (window->pending_packets == 0)
                        {
                            ready_media_loss.push_back(window->report);
                        }
                    }
                }
                const bool is_correction = sent.is_probe && history_.WasReportedMissing(sequence);
                history_.RemovePacket(sequence);

                if (is_correction)
                    probe_corrections.push_back(packet);

                return is_correction;
            });
            packets.erase(remaining, packets.end());

            const bool has_fresh_feedback = !feedback.packet_feedbacks.empty();
            if (!has_fresh_feedback && probe_corrections.empty()) continue;
            diagnostic_totals_.matched_feedback_packets_total += feedback.packet_feedbacks.size();
            diagnostic_totals_.received_feedback_packets_total += feedback.ReceivedCount() + probe_corrections.size();
            diagnostic_totals_.corrected_probe_packets_total += probe_corrections.size();
            auto twcc_update = controller_.OnTransportPacketsFeedback({std::move(feedback), std::move(probe_corrections)});
            if (twcc_update.HasUpdates()) update = std::move(twcc_update);
            if (has_fresh_feedback)
            {
                has_twcc_ = true;
                last_valid_twcc_receive_time_ms_ = receive_time_ms;
            }
        }

        /*
         * 处理 RTCP Receiver Report。
         *
         * RR 中主要包含：
         * - fraction_lost：接收端统计的丢包率
         * - jitter：RTP 时间戳单位的抖动值
         * - LSR/DLSR：用于计算 RTT
         */
        for (const auto& report : collector.receiver_reports)
        {
            ++diagnostic_totals_.rr_reports_total;
            /* 根据 RR 中的 SSRC 查找对应媒体流的 RTP 时钟频率 */
            const auto sender = sender_clock_rates_.find(report.ssrc);
            if (sender == sender_clock_rates_.end()) continue;
            WeakNetFeedback feedback;
            feedback.now_ms = receive_time_ms;
            feedback.loss_rate = static_cast<double>(report.fraction_lost) / 256.0;
            feedback.jitter_ms = sender->second == 0 ? 0 : static_cast<uint32_t>(std::min<uint64_t>(static_cast<uint64_t>(report.jitter) * 1000 / sender->second,std::numeric_limits<uint32_t>::max()));
            feedback.rtt_ms = RttMs(report.lsr, report.dlsr);
            if (!IsTwccRecent(receive_time_ms))
                update = controller_.OnReceiverFeedback(feedback);
            else if (feedback.rtt_ms != 0)
                update = controller_.OnRoundTripTimeUpdate({feedback.now_ms, feedback.rtt_ms});
        }
        callback = update_callback_;
    }
    

    if (callback && (expired || update.HasUpdates())) callback(update);
    if (expired || update.HasUpdates()) NotifyBudgetObservers();
    return true;
}

void SendSideController::OnReceiverFeedback(const WeakNetFeedback& feedback)
{
    NetworkControlUpdate update;
    UpdateCallback callback;
    bool expired = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!available_) return;
        expired = ProcessIntervalLocked(feedback.now_ms);
        // RR is the fallback when TWCC is absent or stale. While TWCC is recent,
        // RR may supplement RTT but must not replace the transport loss/rate
        // with one track's summary (or drive another bitrate increase).
        if (IsTwccRecent(feedback.now_ms))
        {
            if (feedback.rtt_ms == 0) return;
            update = controller_.OnRoundTripTimeUpdate({feedback.now_ms, feedback.rtt_ms});
        }
        else
            update = controller_.OnReceiverFeedback(feedback);
        callback = update_callback_;
    }
    if (callback && (expired || update.HasUpdates())) callback(update);
    if (expired || update.HasUpdates()) NotifyBudgetObservers();
}

bool SendSideController::ProcessIntervalLocked(uint64_t now_ms)
{
    constexpr uint64_t kMediaLossConfirmationMs = 100;
    auto it = pending_media_loss_.begin();

    while(it != pending_media_loss_.end())
    {
        const uint64_t first_missing_time_ms = it->second.first_missing_ms;
        if (now_ms - first_missing_time_ms < kMediaLossConfirmationMs || now_ms < first_missing_time_ms)
        {
            ++it;
            continue;
        }
        ++confirmed_media_loss_count_;
        history_.RemovePacket(it->first);
        it = pending_media_loss_.erase(it);
    }

    history_.RemoveExpired(now_ms, config_.feedback_timeout_ms);
    const bool had_state = controller_.GetNetworkState(0).HasUpdates();
    controller_.OnProcessInterval({now_ms});
    if (active_probe_ && !ProbeActiveLocked(now_ms)) active_probe_.reset();
    if (has_twcc_ && now_ms >= last_valid_twcc_receive_time_ms_ &&
        now_ms - last_valid_twcc_receive_time_ms_ >= config_.feedback_timeout_ms)
    {
        has_twcc_ = false;
        last_valid_twcc_receive_time_ms_ = 0;
    }
    return had_state && !controller_.GetNetworkState(0).HasUpdates();
}

void SendSideController::OnProcessInterval(uint64_t now_ms)
{
    ProcessInterval(now_ms, nullptr);
}

std::optional<DownlinkBandwidthBudget> SendSideController::ProcessIntervalAndGetBudget(uint64_t now_ms)
{
    DownlinkBandwidthBudget budget;
    if (ProcessInterval(now_ms, &budget)) return std::nullopt;
    return budget;
}

bool SendSideController::ProcessInterval(uint64_t now_ms, DownlinkBandwidthBudget* budget)
{
    UpdateCallback callback;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!available_ || !ProcessIntervalLocked(now_ms))
        {
            if (budget) *budget = GetBandwidthBudgetLocked();
            return false;
        }
        callback = update_callback_;
    }
    // Publish only the transition. Replaying cached actions on each tick would
    // repeat PLI/probe requests and make application updates timer-dependent.
    if (callback) callback(NetworkControlUpdate{});
    NotifyBudgetObservers();
    return true;
}

void SendSideController::SetNetworkAvailable(bool available)
{
    UpdateCallback callback;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (available_ == available) return;
        available_ = available;
        ++path_epoch_;
        history_.Clear();
        adapter_ = TransportFeedbackAdapter{};
        has_twcc_ = false;
        last_valid_twcc_receive_time_ms_ = 0;
        config_.network_available = available;
        controller_ = GoogCcNetworkController(config_);
        active_probe_.reset();
        callback = update_callback_;
    }
    // An empty update on a state transition clears the consumer's old rate.
    // Keep sequence allocation monotonic so delayed feedback cannot alias
    // freshly sent packets when the network becomes writable again.
    if (callback) callback(NetworkControlUpdate{});
    NotifyBudgetObservers();
}

void SendSideController::OnNetworkRouteChanged()
{
    UpdateCallback callback;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++path_epoch_;
        history_.Clear();
        adapter_ = TransportFeedbackAdapter{};
        has_twcc_ = false;
        last_valid_twcc_receive_time_ms_ = 0;
        config_.network_available = available_ = true;
        controller_ = GoogCcNetworkController(config_);
        active_probe_.reset();
        callback = update_callback_;
    }
    // Do not reset sequence_allocator_ or sender_clock_rates_: old feedback
    // must not match a newly sent packet just because the route changed.
    if (callback) callback(NetworkControlUpdate{});
    NotifyBudgetObservers();
}

void SendSideController::SetUpdateCallback(UpdateCallback callback)
{
    std::lock_guard<std::mutex> lock(mutex_);
    update_callback_ = std::move(callback);
}

NetworkControlUpdate SendSideController::GetNetworkState() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    return controller_.GetNetworkState(static_cast<uint64_t>(now_ms));
}

SendSideController::BudgetObserverId SendSideController::AddBudgetObserver(std::function<void()> observer)
{
    if (!observer) return 0;
    std::lock_guard<std::mutex> lock(mutex_);
    if (!next_observer_id_) return 0;
    const auto id = next_observer_id_++;
    budget_observers_.emplace(id, std::move(observer));
    return id;
}

void SendSideController::RemoveBudgetObserver(BudgetObserverId id)
{
    std::lock_guard<std::mutex> lock(mutex_);
    budget_observers_.erase(id);
}

DownlinkBandwidthBudget SendSideController::GetBandwidthBudget() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return GetBandwidthBudgetLocked();
}

DownlinkBandwidthBudget SendSideController::GetBandwidthBudgetLocked() const
{
    const auto update = controller_.GetNetworkState(0);
    DownlinkBandwidthBudget budget;
    budget.path_epoch = path_epoch_;
    budget.network_available = available_;
    budget.measured_at_ms = last_valid_twcc_receive_time_ms_;
    budget.estimate_valid = available_ && has_twcc_ && update.has_target_rate &&
        update.target_rate.estimate.bandwidth_bps != 0;
    budget.target_bps = update.target_rate.target_bitrate_bps;
    budget.start_bps = config_.bitrate.start_bitrate_bps;
    budget.max_bps = config_.bitrate.max_bitrate_bps;
    budget.probe_generation = controller_.ProbeGeneration();
    return budget;
}

ProbeDecision SendSideController::GetProbeDecision(const ProbeRequest& request)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!available_) return {true, std::nullopt, ProbeDecisionReason::NetworkUnavailable};
    if (request.path_epoch != path_epoch_) return {true, std::nullopt, ProbeDecisionReason::StalePath};
    return controller_.GetProbeDecision(request);
}

std::optional<ProbePlan> SendSideController::StartProbe(ProbePlan plan, uint64_t now_ms, uint64_t path_epoch)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!available_ || !plan.bitrate_bps || !plan.duration_ms || plan.max_bytes < 300 ||
        path_epoch != path_epoch_ || plan.generation != controller_.ProbeGeneration() ||
        next_probe_cluster_id_ == std::numeric_limits<int>::max() || ProbeActiveLocked(now_ms)) return std::nullopt;
    plan.bitrate_bps = std::min(plan.bitrate_bps, config_.bitrate.max_bitrate_bps);
    plan.duration_ms = std::min<uint32_t>(plan.duration_ms, 500);
    plan.max_bytes = std::min<uint64_t>(plan.max_bytes, 128 * 1024);
    plan.pacing_bitrate_bps = std::min(config_.bitrate.max_bitrate_bps,
        std::max(plan.bitrate_bps, plan.pacing_bitrate_bps));
    plan.cluster_id = next_probe_cluster_id_++;
    active_probe_ = ActiveProbe{plan, now_ms, path_epoch_};
    controller_.OnProbeEvent({ProbeEventType::Started, plan, path_epoch_, now_ms, 0});
    return plan;
}

void SendSideController::OnProbeEvent(const ProbeEvent& event)
{
    NetworkControlUpdate update;
    UpdateCallback callback;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (event.path_epoch != path_epoch_ || event.plan.generation != controller_.ProbeGeneration()) return;
        update = controller_.OnProbeEvent(event);
        if (active_probe_ && active_probe_->plan.cluster_id == event.plan.cluster_id &&
            event.type != ProbeEventType::Started) active_probe_.reset();
        callback = update_callback_;
    }
    if (callback && update.HasUpdates()) callback(update);
    if (update.HasUpdates()) NotifyBudgetObservers();
}

bool SendSideController::ProbeActiveLocked(uint64_t now_ms) const
{
    if (!available_ || !active_probe_ || active_probe_->path_epoch != path_epoch_ ||
        active_probe_->plan.generation != controller_.ProbeGeneration()) return false;
    const auto result = controller_.LastProbeResult();
    if (result && result->cluster_id == active_probe_->plan.cluster_id) return false;
    return now_ms < active_probe_->started_ms || now_ms - active_probe_->started_ms < active_probe_->plan.duration_ms;
}

bool SendSideController::IsProbeActive(int cluster_id, uint64_t now_ms) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return ProbeActiveLocked(now_ms) && active_probe_->plan.cluster_id == cluster_id;
}

uint32_t SendSideController::GetPacingRate(uint64_t now_ms) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!available_) return 0;
    const auto update = controller_.GetNetworkState(0);
    const uint32_t normal = update.has_pacer_config ? update.pacer_config.pacing_bitrate_bps :
        config_.bitrate.start_bitrate_bps;
    if (!ProbeActiveLocked(now_ms)) return normal;
    return std::min(config_.bitrate.max_bitrate_bps,
        std::max(normal, active_probe_->plan.pacing_bitrate_bps));
}

std::optional<ProbeResult> SendSideController::LastProbeResult() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return controller_.LastProbeResult();
}

TransportDiagnostics SendSideController::GetDiagnostics(uint64_t now_ms) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    auto result = diagnostic_totals_;
    result.at_time_ms = now_ms;
    result.path_epoch = path_epoch_;
    result.network_available = available_;
    result.controller = controller_.GetDiagnostics(now_ms);
    if (ProbeActiveLocked(now_ms)) result.active_probe = active_probe_->plan;
    result.last_probe_result = controller_.LastProbeResult();
    return result;
}

void SendSideController::NotifyBudgetObservers()
{
    std::vector<std::function<void()>> observers;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& entry : budget_observers_) observers.push_back(entry.second);
    }
    for (const auto& observer : observers) observer();
}
}
