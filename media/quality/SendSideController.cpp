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
constexpr uint64_t kVideoRecoveryTraceMs = 1000;
constexpr size_t kMaxRecoveryFramesPerDrain = 128;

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

/**
 * @brief 根据 RR 的紧凑 NTP 字段计算 RTT。
 * @param lsr `uint32_t` 最近一次发送报告的紧凑 NTP 时间戳。
 * @param dlsr `uint32_t` 接收端收到发送报告到发出 RR 的间隔，单位为 1/65536 秒。
 * @return `uint32_t`，RTT 毫秒值，缺少发送报告或计算出负间隔时返回 `0`。
 */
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
    if (available_) RecordSentPacketLocked(packet);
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
    RecordSentPacketLocked(packet);
    return true;
}

void SendSideController::RecordSentPacketLocked(const PacketSendInfo& packet)
{
    auto recorded = packet;
    if (recorded.video_frame_timestamp && !RecordVideoFramePacketLocked(recorded))
        recorded.video_frame_timestamp.reset();
    history_.AddPacket(recorded);
    ++diagnostic_totals_.sent_packets_total;
    diagnostic_totals_.sent_rtp_bytes_total += packet.size_bytes;
    if (packet.is_probe) diagnostic_totals_.sent_probe_bytes_total += packet.size_bytes;
}

bool SendSideController::RecordVideoFramePacketLocked(const PacketSendInfo& packet)
{
    if (packet.is_probe || packet.transport_sequence < 0) return false;
    const VideoFrameBoundary boundary{packet.rtp_sequence, *packet.video_frame_timestamp, packet.video_frame_end};
    auto [track, first_packet] = video_frame_boundaries_.try_emplace(packet.ssrc, boundary);

    const bool recovery_start = packet.trace_video_recovery_start;
    const auto distance = static_cast<uint16_t>(packet.rtp_sequence - track->second.rtp_sequence);
    if (!recovery_start && (first_packet || distance == 0 || distance >= 0x8000)) return false;
    // A packet immediately after the previous marker establishes a known frame start.
    const bool new_timestamp = track->second.rtp_timestamp != boundary.rtp_timestamp;
    const bool starts_frame = recovery_start || (distance == 1 && new_timestamp && track->second.end_of_frame);
    track->second = boundary;
    const auto key = std::make_pair(packet.ssrc, *packet.video_frame_timestamp);
    if (starts_frame)
    {
        auto& frame = pending_video_frames_.try_emplace(key, PendingVideoFrame{packet.send_time_ms, packet.send_time_us}).first->second;
        if (recovery_start)
        {
            video_recovery_started_ms_[packet.ssrc] = packet.send_time_ms;
            frame.recovery_keyframe = true;
        }
        const auto recovery = video_recovery_started_ms_.find(packet.ssrc);
        if (recovery != video_recovery_started_ms_.end() && packet.send_time_ms >= recovery->second &&
            packet.send_time_ms - recovery->second < kVideoRecoveryTraceMs)
            frame.recovery_started_ms = recovery->second;
    }
    const auto pending = pending_video_frames_.find(key);
    if (pending == pending_video_frames_.end() || pending->second.end_sent) return false;
    if (!starts_frame && (distance != 1 || new_timestamp))
    {
        pending_video_frames_.erase(pending);
        return false;
    }

    auto& frame = pending->second;
    frame.size_bytes += packet.size_bytes;
    ++frame.sent_packets;
    frame.last_send_us = packet.send_time_us;
    frame.end_sent = packet.video_frame_end;
    return true;
}

int64_t SendSideController::UnwrapTwccReferenceLocked(int64_t wire_reference_us)
{
    // Unwrap the 24-bit TWCC reference without moving the anchor back for late reports.
    constexpr int64_t kReferencePeriodUs = (int64_t{1} << 24) * 64'000;
    int64_t reference_us = wire_reference_us;
    if (last_twcc_reference_us_)
    {
        auto offset = (wire_reference_us - *last_twcc_reference_us_) % kReferencePeriodUs;
        if (offset < -kReferencePeriodUs / 2) offset += kReferencePeriodUs;
        if (offset > kReferencePeriodUs / 2) offset -= kReferencePeriodUs;
        reference_us = *last_twcc_reference_us_ + offset;
    }
    if (!last_twcc_reference_us_ || reference_us > *last_twcc_reference_us_)
        last_twcc_reference_us_ = reference_us;
    return reference_us;
}

std::optional<int64_t> SendSideController::UpdateVideoDelayBaselineLocked(
    const TransportFeedback& feedback, int64_t clock_adjustment_us)
{
    std::optional<int64_t> report_min_delay_us;
    for (const auto& packet : feedback.packet_feedbacks)
    {
        if (!packet.received || !packet.sent_packet.video_frame_timestamp) continue;
        const int64_t delay_us = packet.receive_time_us + clock_adjustment_us - packet.sent_packet.send_time_us;
        if (!report_min_delay_us || delay_us < *report_min_delay_us) report_min_delay_us = delay_us;
    }
    if (!report_min_delay_us) return std::nullopt;

    const uint64_t now_ms = feedback.feedback_time_ms;
    const auto rtt_ms = controller_.GetDiagnostics(now_ms).rtt_ms;
    const double window_ms = rtt_ms ? 2.0 * *rtt_ms : 200.0;
    const double retention_ms = std::max(window_ms, static_cast<double>(config_.feedback_timeout_ms));
    while (!frame_delay_history_.empty() && now_ms >= frame_delay_history_.front().first &&
        now_ms - frame_delay_history_.front().first > retention_ms)
        frame_delay_history_.pop_front();
    frame_delay_history_.emplace_back(now_ms, *report_min_delay_us);
    int64_t min_one_way_delay_us = *report_min_delay_us;
    for (const auto& [observed_at_ms, delay_us] : frame_delay_history_)
        if (now_ms >= observed_at_ms && now_ms - observed_at_ms <= window_ms)
            min_one_way_delay_us = std::min(min_one_way_delay_us, delay_us);
    return min_one_way_delay_us;
}

void SendSideController::SampleVideoFramesLocked(const TransportFeedback& feedback, uint64_t reference_time_ms)
{
    const int64_t wire_reference_us = static_cast<int64_t>(reference_time_ms) * 1000;
    const int64_t clock_adjustment_us = UnwrapTwccReferenceLocked(wire_reference_us) - wire_reference_us;
    const auto min_one_way_delay_us = UpdateVideoDelayBaselineLocked(feedback, clock_adjustment_us);
    if (!min_one_way_delay_us) return;

    for (const auto& packet : feedback.packet_feedbacks)
    {
        const auto& sent = packet.sent_packet;
        if (!packet.received || !sent.video_frame_timestamp) continue;
        const auto pending = pending_video_frames_.find({sent.ssrc, *sent.video_frame_timestamp});
        if (pending == pending_video_frames_.end()) continue;
        auto& frame = pending->second;
        const int64_t receive_us = packet.receive_time_us + clock_adjustment_us;
        if (!frame.first_receive_us || receive_us < *frame.first_receive_us) frame.first_receive_us = receive_us;
        if (!frame.last_receive_us || receive_us > *frame.last_receive_us) frame.last_receive_us = receive_us;
        ++frame.received_packets;
        if (!frame.end_sent || frame.received_packets != frame.sent_packets) continue;

        const int64_t duration_us = *frame.last_receive_us - frame.first_send_us - *min_one_way_delay_us;
        const FrameBandwidthSample sample{sent.ssrc, *sent.video_frame_timestamp, frame.size_bytes, frame.first_send_us,
            *frame.last_receive_us, *min_one_way_delay_us, duration_us, feedback.feedback_time_ms,
            frame.last_send_us, *frame.first_receive_us, frame.sent_packets, frame.recovery_started_ms, frame.recovery_keyframe};
        if (frame.sent_packets > 1 && duration_us > 0)
        {
            diagnostic_totals_.frame_bandwidth_bps = static_cast<double>(frame.size_bytes) * 8'000'000.0 / duration_us;
            diagnostic_totals_.frame_bandwidth_sample = sample;
        }
        if (sample.recovery_started_ms && video_recovery_frames_.size() < kMaxRecoveryFramesPerDrain)
            video_recovery_frames_.push_back(sample);
        pending_video_frames_.erase(pending);
    }
}

void SendSideController::ResetVideoFrameSamplingLocked()
{
    video_frame_boundaries_.clear();
    pending_video_frames_.clear();
    video_recovery_started_ms_.clear();
    video_recovery_frames_.clear();
    last_twcc_reference_us_.reset();
    frame_delay_history_.clear();
    diagnostic_totals_.frame_bandwidth_bps.reset();
    diagnostic_totals_.frame_bandwidth_sample.reset();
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
    video_frame_boundaries_.erase(ssrc);
    video_recovery_started_ms_.erase(ssrc);
    pending_video_frames_.erase(pending_video_frames_.lower_bound({ssrc, 0}),
        pending_video_frames_.upper_bound({ssrc, std::numeric_limits<uint32_t>::max()}));
}

// 在锁外解析 RTCP，解析成功后再持锁更新反馈状态。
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
        expired = ProcessIntervalLocked(receive_time_ms, update);
        for (const auto& report : collector.reports)
        {
            auto twcc_update = ProcessTransportFeedbackLocked(report, receive_time_ms);
            if (twcc_update.HasUpdates()) update = std::move(twcc_update);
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

NetworkControlUpdate SendSideController::ProcessTransportFeedbackLocked(const rtcpx::TransportFeedbackReport& report, uint64_t receive_time_ms)
{
    ++diagnostic_totals_.twcc_reports_total;
    auto feedback = adapter_.Build(report, history_, receive_time_ms);
    diagnostic_totals_.unmatched_twcc_packets_total += report.packets.size() - feedback.packet_feedbacks.size();
    if (!pending_video_frames_.empty()) SampleVideoFramesLocked(feedback, report.reference_time_ms);

    LossReport confirmed_loss;
    LossReport current_media;
    std::shared_ptr<MediaLossWindow> current_window;
    std::vector<PacketFeedback> probe_corrections;
    auto& packets = feedback.packet_feedbacks;
    const auto remaining = std::remove_if(packets.begin(), packets.end(), [&](const PacketFeedback& packet) {
        const auto& sent = packet.sent_packet;
        const auto sequence = sent.transport_sequence;
        if (sent.is_probe)
        {
            // The probe cluster accounts for Padding loss and late receipts.
            // Keep first receipts in the timing feedback without changing media loss.
            if (!packet.received)
                return !history_.MarkReportedMissing(sequence);
            const bool is_correction = history_.WasReportedMissing(sequence);
            history_.RemovePacket(sequence);
            if (is_correction)
                probe_corrections.push_back(packet);
            return is_correction;
        }

        if (!packet.received)
        {
            const auto [pending, inserted] = pending_media_loss_.try_emplace(
                sequence, PendingMediaLoss{receive_time_ms, nullptr});
            if (inserted)
            {
                if (!current_window) current_window = std::make_shared<MediaLossWindow>();
                pending->second.window = current_window;
                ++current_window->pending_packets;
            }
            return true;
        }

        ++diagnostic_totals_.confirmed_media_received_packets_total;
        const auto pending = pending_media_loss_.find(sequence);
        if (pending == pending_media_loss_.end())
            ++current_media.received_packets;
        else
        {
            // A late receipt completes the original report's loss sample.
            const auto& window = pending->second.window;
            ++window->report.received_packets;
            if (--window->pending_packets == 0) confirmed_loss.Add(window->report);
            pending_media_loss_.erase(pending);
        }
        history_.RemovePacket(sequence);
        return false;
    });
    packets.erase(remaining, packets.end());
    if (current_window)
        current_window->report.Add(current_media);
    else
        confirmed_loss.Add(current_media);

    if (!packets.empty() || current_window)
    {
        has_twcc_ = true;
        last_valid_twcc_receive_time_ms_ = std::max(last_valid_twcc_receive_time_ms_, receive_time_ms);
    }
    else if (probe_corrections.empty())
        return {};

    diagnostic_totals_.matched_feedback_packets_total += packets.size();
    diagnostic_totals_.received_feedback_packets_total += feedback.ReceivedCount() + probe_corrections.size();
    diagnostic_totals_.corrected_probe_packets_total += probe_corrections.size();
    return controller_.OnTransportPacketsFeedback(
        {std::move(feedback), std::move(probe_corrections), confirmed_loss, current_window != nullptr});
}

void SendSideController::OnReceiverFeedback(const WeakNetFeedback& feedback)
{
    NetworkControlUpdate update;
    UpdateCallback callback;
    bool expired = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!available_) return;
        expired = ProcessIntervalLocked(feedback.now_ms, update);
        // RR is the fallback when TWCC is absent or stale. While TWCC is recent,
        // RR may supplement RTT but must not replace the transport loss/rate
        // with one track's summary (or drive another bitrate increase).
        if (IsTwccRecent(feedback.now_ms))
        {
            if (feedback.rtt_ms != 0)
                update = controller_.OnRoundTripTimeUpdate({feedback.now_ms, feedback.rtt_ms});
        }
        else
            update = controller_.OnReceiverFeedback(feedback);
        callback = update_callback_;
    }
    if (callback && (expired || update.HasUpdates())) callback(update);
    if (expired || update.HasUpdates()) NotifyBudgetObservers();
}

bool SendSideController::ProcessIntervalLocked(uint64_t now_ms, NetworkControlUpdate& update)
{
    constexpr uint64_t kMediaLossConfirmationMs = 100;
    LossReport confirmed_loss;
    auto it = pending_media_loss_.begin();

    while (it != pending_media_loss_.end())
    {
        const uint64_t first_missing_time_ms = it->second.first_missing_ms;
        if (now_ms < first_missing_time_ms || now_ms - first_missing_time_ms < kMediaLossConfirmationMs)
        {
            ++it;
            continue;
        }
        ++confirmed_media_loss_count_;
        ++diagnostic_totals_.matched_feedback_packets_total;
        const auto& window = it->second.window;
        ++window->report.lost_packets;
        if (--window->pending_packets == 0) confirmed_loss.Add(window->report);
        history_.RemovePacket(it->first);
        it = pending_media_loss_.erase(it);
    }

    history_.RemoveExpired(now_ms, config_.feedback_timeout_ms);
    for (auto frame = pending_video_frames_.begin(); frame != pending_video_frames_.end();)
    {
        const auto first_send_ms = frame->second.first_send_ms;
        if (now_ms >= first_send_ms && now_ms - first_send_ms >= config_.feedback_timeout_ms)
            frame = pending_video_frames_.erase(frame);
        else
            ++frame;
    }
    const bool had_state = controller_.GetNetworkState(0).HasUpdates();
    controller_.OnProcessInterval({now_ms});
    const bool expired = had_state && !controller_.GetNetworkState(0).HasUpdates();
    if (active_probe_ && !ProbeActiveLocked(now_ms)) active_probe_.reset();
    if (has_twcc_ && now_ms >= last_valid_twcc_receive_time_ms_ &&
        now_ms - last_valid_twcc_receive_time_ms_ >= config_.feedback_timeout_ms)
    {
        has_twcc_ = false;
        last_valid_twcc_receive_time_ms_ = 0;
        ResetVideoFrameSamplingLocked();
    }
    if (has_twcc_ && confirmed_loss.HasPackets())
    {
        TransportFeedback feedback;
        feedback.feedback_time_ms = now_ms;
        update = controller_.OnTransportPacketsFeedback({std::move(feedback), {}, confirmed_loss});
    }
    return expired;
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
    NetworkControlUpdate update;
    UpdateCallback callback;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!available_ || (!ProcessIntervalLocked(now_ms, update) && !update.HasUpdates()))
        {
            if (budget) *budget = GetBandwidthBudgetLocked();
            return false;
        }
        callback = update_callback_;
    }
    if (callback) callback(update);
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
        pending_media_loss_.clear();
        ResetVideoFrameSamplingLocked();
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
        pending_media_loss_.clear();
        ResetVideoFrameSamplingLocked();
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
    if (budget.estimate_valid)
        if (const auto probe = controller_.RecoveryProbeResult())
            budget.recovery_probe = DownlinkRecoveryProbe{probe->at_time_ms, probe->capacity_bps};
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
    plan.pacing_bitrate_bps = std::min(config_.bitrate.max_bitrate_bps,std::max(plan.bitrate_bps, plan.pacing_bitrate_bps));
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
    return GetDiagnosticsLocked(now_ms);
}

TransportDiagnostics SendSideController::GetQosDiagnostics(uint64_t now_ms, std::vector<FrameBandwidthSample>& recovery_frames)
{
    recovery_frames.clear();
    std::lock_guard<std::mutex> lock(mutex_);
    recovery_frames.swap(video_recovery_frames_);
    return GetDiagnosticsLocked(now_ms);
}

TransportDiagnostics SendSideController::GetDiagnosticsLocked(uint64_t now_ms) const
{
    auto result = diagnostic_totals_;
    result.at_time_ms = now_ms;
    result.path_epoch = path_epoch_;
    result.network_available = available_;
    result.confirmed_media_lost_packets_total = confirmed_media_loss_count_;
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
