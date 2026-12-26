#include "ProbeController.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace media
{
namespace
{
constexpr uint64_t kEstimateFreshnessMs = 1000;
constexpr uint32_t kMaxProbeDurationMs = 500;
constexpr uint32_t kMaxCooldownMs = 30000;
constexpr uint64_t kMaxProbeBytes = 128 * 1024;
constexpr uint64_t kMinProbeBytes = 1500;
constexpr size_t kMinFeedbackPackets = 5;
constexpr size_t kMinEarlyLossPackets = 20;
constexpr uint64_t kMinSendSpanMs = 100;
constexpr uint64_t kProbeLossConfirmationMs = 100;
constexpr double kMaxLossRate = 0.05;
constexpr uint64_t kProbeOveragePercent = 150;
constexpr uint32_t kRecoveryCheckDurationMs = 250;
constexpr uint32_t kMinRecoveryFollowupWaitMs = 100;
constexpr uint32_t kMaxRecoveryFollowups = 3;

bool IsCongested(const BweResult& estimate)
{
    return estimate.usage == BandwidthUsage::kOverUsing ||
        !std::isfinite(estimate.loss_rate) || estimate.loss_rate > kMaxLossRate;
}

size_t EarlyLossCount(size_t packets, size_t lost, size_t confirmed_lost, size_t pending_probes)
{
    // A small burst of missing padding can be corrected by the next TWCC.
    // Keep the immediate stop for a full burst or concentrated media loss.
    if (lost >= kMinFeedbackPackets && lost * 5 >= packets) return lost;
    const auto actionable = lost - pending_probes;
    if (actionable >= 3 && actionable * 5 >= packets) return actionable;
    if (packets >= kMinEarlyLossPackets && confirmed_lost * 20 > packets) return confirmed_lost;
    return 0;
}
}

const char* ToString(ProbeDecisionReason reason)
{
    switch (reason)
    {
    case ProbeDecisionReason::Planned: return "Planned";
    case ProbeDecisionReason::InProgress: return "InProgress";
    case ProbeDecisionReason::CoolingDown: return "CoolingDown";
    case ProbeDecisionReason::Congested: return "Congested";
    case ProbeDecisionReason::NoDemand: return "NoDemand";
    case ProbeDecisionReason::NoHeadroom: return "NoHeadroom";
    case ProbeDecisionReason::RecoveryExceedsMaximum: return "RecoveryExceedsMaximum";
    case ProbeDecisionReason::TooSmall: return "TooSmall";
    case ProbeDecisionReason::NetworkUnavailable: return "NetworkUnavailable";
    case ProbeDecisionReason::StalePath: return "StalePath";
    default: return "Unspecified";
    }
}

const char* ToString(ProbeResultReason reason)
{
    switch (reason)
    {
    case ProbeResultReason::BandwidthOveruse: return "bandwidth_overuse";
    case ProbeResultReason::BandwidthLoss: return "bandwidth_loss";
    case ProbeResultReason::FeedbackLoss: return "feedback_loss";
    case ProbeResultReason::PaddingLoss: return "padding_loss";
    case ProbeResultReason::PaddingArrivalSpan: return "padding_arrival_span";
    case ProbeResultReason::MediaAndPaddingArrivalSpan: return "media_and_padding_arrival_span";
    case ProbeResultReason::LowSendRate: return "low_send_rate";
    default: return nullptr;
    }
}

ProbeDecision ProbeController::OnProcessInterval(const ProbeContext& context)
{
    OnTime(context.request.now_ms);
    const bool recovery_followup = InCooldown(context.request.now_ms) && CanContinueRecovery(context);
    const auto reason = CheckStartConditions(context, recovery_followup);
    if (reason != ProbeDecisionReason::Planned) return {true, std::nullopt, reason};

    const bool recovery_check = !recovery_followup && InCooldown(context.request.now_ms);
    auto decision = BuildPlan(context, recovery_check, recovery_followup);
    if (decision.plan)
        feedback_wait_ms_ = static_cast<uint32_t>(std::clamp<uint64_t>(uint64_t(context.rtt_ms) * 2 + 500, 1000, 3000));
    return decision;
}

/**
 * @brief 检查当前下行连接是否满足启动一轮带宽探测的前置条件。
 * @param context const ProbeContext&，包含探测请求、连接码率上限和最近的带宽估计。
 * @param recovery_followup 上一轮已结算成功，当前可以尝试继续恢复视频。
 * @return ProbeDecisionReason，通过检查时返回 Planned，由 BuildPlan() 生成探测计划。
 */
ProbeDecisionReason ProbeController::CheckStartConditions(const ProbeContext& context, bool recovery_followup) const
{
    const auto& request = context.request;

    /* 每条连接同一时间只允许一轮探测 */
    if (cluster_) return ProbeDecisionReason::InProgress;

    if (InCooldown(request.now_ms) && !recovery_followup && !CanStartRecoveryProbe(context))
        return ProbeDecisionReason::CoolingDown;

    /* 候选轨道有恢复需求，且连接的码率上限要能覆盖恢复门槛 */
    if (!request.candidate_bitrate_bps) return ProbeDecisionReason::NoDemand;
    if (request.required_budget_bps && *request.required_budget_bps > context.constraints.max_bitrate_bps)
        return ProbeDecisionReason::RecoveryExceedsMaximum;

    /* 已在转发的媒体占满连接码率上限时，无法再加入 Padding。 */
    if (request.active_bitrate_bps >= context.constraints.max_bitrate_bps)
        return ProbeDecisionReason::NoHeadroom;

    /* 只用新近的带宽估计判断拥塞，避免视频暂停后长期受旧反馈影响。 */
    const bool fresh_estimate = context.bandwidth_estimate && context.bandwidth_estimate_time_ms &&
        request.now_ms >= *context.bandwidth_estimate_time_ms &&
        request.now_ms - *context.bandwidth_estimate_time_ms <= kEstimateFreshnessMs;
    if (fresh_estimate && IsCongested(*context.bandwidth_estimate)) return ProbeDecisionReason::Congested;
    return ProbeDecisionReason::Planned;
}

/**
 * @brief 根据视频恢复所需的预算、当前媒体码率和连接上限，生成本轮 Padding 探测计划。
 * @param context const ProbeContext&，包含探测请求、当前目标码率和连接的码率约束。
 * @param recovery_check 冷却期内检查链路回暖的小探测。
 * @param recovery_followup 小探测或普通探测成功后的恢复探测。
 * @return ProbeDecision，计划可执行时返回 Planned，附带 Padding 速率、探测时长、
 *         字节预算和探测期间的总发送速率。无 Padding 额度时返回 NoHeadroom，
 *         字节预算低于探测最小值时返回 TooSmall。
 */
ProbeDecision ProbeController::BuildPlan(const ProbeContext& context, bool recovery_check, bool recovery_followup) const
{
    const auto& request = context.request;

    /* 有当前目标码率时以它为基准，否则使用连接配置的起始码率 */
    uint64_t target = context.target_bitrate_bps ? context.target_bitrate_bps : context.constraints.start_bitrate_bps;
    if (recovery_followup)
        target = std::max<uint64_t>(target, last_successful_probe_->capacity_bps);

    /* 只有上一轮反馈证实链路还能承载流量时，才提高下一轮的增长上限。 */
    uint64_t growth_ceiling = recovery_followup ? target * 2 : target * 3 / 2;
    if (recovery_followup && recovery_followups_ == 0 && context.pre_drop_bitrate_bps)
    {
        growth_ceiling = std::max<uint64_t>(growth_ceiling, context.pre_drop_bitrate_bps);
    }

    /* 优先使用分配器算出的恢复门槛，否则用当前媒体与候选轨道的码率之和 */
    const uint64_t recovery_target = request.required_budget_bps.value_or(request.active_bitrate_bps + request.candidate_bitrate_bps);

    if (recovery_target <= request.active_bitrate_bps)
        return {true, std::nullopt, ProbeDecisionReason::NoHeadroom};

    /* 只给恢复轨道所需的增量加余量，补偿测量折扣和 Padding 记账开销。 */
    const uint64_t increase_bps = recovery_target - request.active_bitrate_bps;
    const uint64_t desired = request.active_bitrate_bps + (increase_bps * kProbeOveragePercent + 99) / 100;

    if (recovery_followup && recovery_followups_ == 0)
    {
        growth_ceiling = std::max(growth_ceiling, desired);
    }

    const uint64_t ceiling = std::min<uint64_t>(context.constraints.max_bitrate_bps, std::max(growth_ceiling, target + 64000));
    uint64_t total = std::min(ceiling, desired);

    if (max_total_probe_bps_)
    {
        total = std::min<uint64_t>(total, max_total_probe_bps_);
    }

    /* 现有媒体已经用完本轮总码率时，没有额度发送 Padding */
    if (total <= request.active_bitrate_bps) 
    {
        return {true, std::nullopt, ProbeDecisionReason::NoHeadroom};
    }

    ProbePlan plan;
    /* 总码率扣除正在发送的媒体，剩余部分才是 Padding 的发送速率 */
    plan.bitrate_bps = static_cast<uint32_t>(total - request.active_bitrate_bps);
    plan.duration_ms = recovery_check ? kRecoveryCheckDurationMs : probe_duration_ms_;

    /* 低码率时适当延长普通探测，使预算至少能够覆盖用于结算的最少包数。 */
    if (!recovery_check)
    {
        const uint64_t min_duration_ms = (kMinProbeBytes * 8000 + plan.bitrate_bps - 1) / plan.bitrate_bps;
        plan.duration_ms = static_cast<uint32_t>(
            std::clamp<uint64_t>(min_duration_ms, plan.duration_ms, kMaxProbeDurationMs));
    }

    /* bit/s 乘以毫秒再除以 8000，换算成字节，并限制单轮 Padding 的总字节数。 */
    plan.max_bytes = std::min<uint64_t>(kMaxProbeBytes, uint64_t(plan.bitrate_bps) * plan.duration_ms / 8000);
    plan.pacing_bitrate_bps = static_cast<uint32_t>(total);
    plan.recovery_check = recovery_check;
    plan.recovery_followup = recovery_followup;

    /* Padding 字节预算太小，无法形成足够的包列用于测量 */
    if (plan.max_bytes < kMinProbeBytes) return {true, std::nullopt, ProbeDecisionReason::TooSmall};
    return {true, plan, ProbeDecisionReason::Planned};
}

bool ProbeController::InCooldown(uint64_t now_ms) const
{
    return cooldown_started_ms_ &&
        (now_ms < *cooldown_started_ms_ || now_ms - *cooldown_started_ms_ < cooldown_ms_);
}

bool ProbeController::CanStartRecoveryProbe(const ProbeContext& context) const
{
    if(!last_probe_congested_ || early_probe_started_ || !recovery_signal_ms_)
    {
        return false;
    }

    const auto now_ms = context.request.now_ms;
    const auto is_fresh = [now_ms](std::optional<uint64_t> at_ms)
    {
        return at_ms && now_ms >= *at_ms && now_ms - *at_ms <= kEstimateFreshnessMs;
    };
    const auto signal_ms = *recovery_signal_ms_;
    if(now_ms < signal_ms || now_ms - signal_ms > kEstimateFreshnessMs)
    {
        return false;
    }

    const auto& estimate = context.bandwidth_estimate;
    if (!estimate || !estimate->estimate_valid ||
        estimate->usage != BandwidthUsage::kNormal ||
        IsCongested(*estimate) || !is_fresh(context.bandwidth_estimate_time_ms))
        return false;

    constexpr uint64_t kStableFeedbackMs = 300;
    const bool trend_recovered = is_fresh(recovery_signal_ms_);

    return trend_recovered;
}

bool ProbeController::CanContinueRecovery(const ProbeContext& context) const
{
    if (!last_successful_probe_ || recovery_followups_ >= kMaxRecoveryFollowups)
        return false;

    const auto& request = context.request;
    const auto& previous = *last_successful_probe_;
    if (!request.required_budget_bps ||
        *request.required_budget_bps <= std::max(context.target_bitrate_bps, previous.capacity_bps))
        return false;

    const auto now_ms = request.now_ms;
    const auto wait_ms = std::max(context.rtt_ms, kMinRecoveryFollowupWaitMs);
    if (now_ms < previous.completed_ms || now_ms - previous.completed_ms < wait_ms ||
        now_ms - previous.completed_ms > kEstimateFreshnessMs)
        return false;

    return context.bandwidth_estimate && context.bandwidth_estimate->estimate_valid &&
        context.bandwidth_estimate_time_ms && now_ms >= *context.bandwidth_estimate_time_ms &&
        now_ms - *context.bandwidth_estimate_time_ms <= kEstimateFreshnessMs &&
        !IsCongested(*context.bandwidth_estimate);
}

void ProbeController::OnProbeEvent(const ProbeEvent& event)
{
    if (event.type == ProbeEventType::Started)
    {
        if (cluster_) return;

        early_probe_started_ = event.plan.recovery_check;
        if (event.plan.recovery_followup)
            ++recovery_followups_;
        else
        {
            recovery_followups_ = 0;
            last_successful_probe_.reset();
        }

        cluster_.emplace();
        cluster_->plan = event.plan;
        cluster_->started_ms = event.at_time_ms;
        cluster_->feedback_wait_ms = feedback_wait_ms_;
        return;
    }
    if (!cluster_ || cluster_->plan.cluster_id != event.plan.cluster_id ||
        cluster_->plan.generation != event.plan.generation) return;

    if (event.type == ProbeEventType::Aborted || event.at_time_ms < cluster_->started_ms)
        Complete(ProbeOutcome::Aborted, event.at_time_ms);
    else
    {
        cluster_->finished_ms = event.at_time_ms;
        cluster_->accounted_bytes = event.accounted_bytes;
        // Previously received TWCC may already cover the cluster.
        Evaluate(event.at_time_ms);
    }
}

void ProbeController::OnFeedback(const TransportFeedback& feedback, const PacketGroupObservation&,
                                  const BweResult& estimate)
{
    // 用 SFU 收到反馈的本地时间推进超时检查，再确认这批反馈适用于当前轮次。
    OnTime(feedback.feedback_time_ms);

    /* 近期趋势判断 */
    if(estimate.estimate_valid && std::isfinite(estimate.delay_trend_ms))
    {
        const double current_trend_ms = estimate.delay_trend_ms;
        const bool trend_fell = previous_delay_trend_ms_ &&
                        *previous_delay_trend_ms_ - current_trend_ms >= 3.0;

        previous_delay_trend_ms_ = current_trend_ms;

        if(!cluster_ && last_probe_congested_ && trend_fell && 
            estimate.usage == BandwidthUsage::kNormal && !IsCongested(estimate))
        {
            recovery_signal_ms_ = feedback.feedback_time_ms;
        }
    }

    if (!cluster_ || feedback.feedback_time_ms < cluster_->started_ms) 
    {
        return;
    }

    // 这两个计数只统计本批匹配到的反馈，用于记录提前结束时的判定依据。
    size_t current_packet_count = 0;
    size_t current_lost_count = 0;
    for (const auto& packet : feedback.packet_feedbacks)
    {
        // 只接收探测发送窗口内、且实际发送时间早于或等于反馈时间的有效包。
        const auto& sent = packet.sent_packet;
        if (sent.transport_sequence < 0 || !sent.size_bytes || sent.send_time_ms < cluster_->started_ms ||
            sent.send_time_ms - cluster_->started_ms >= cluster_->plan.duration_ms ||
            sent.send_time_ms > feedback.feedback_time_ms) continue;

        // 普通媒体包按发送窗口归入本轮，Padding 包还需要匹配探测轮次编号。
        if (sent.is_probe && sent.probe_cluster_id != cluster_->plan.cluster_id) continue;
        ++current_packet_count;
        if (!packet.received) ++current_lost_count;

        // 按传输序号保留一条记录。迟到的正向回执可以修正此前的报缺。
        const auto known = cluster_->packets.find(sent.transport_sequence);
        if (known != cluster_->packets.end())
        {
            if (!known->second.packet.received && packet.received) known->second.packet = packet;
        }
        else if (cluster_->packets.size() < 4096)
            cluster_->packets.emplace(sent.transport_sequence, ProbeReceipt{packet, feedback.feedback_time_ms});
    }

    // 本批有匹配反馈时，过载或无效的丢包率会使探测立即以拥塞结果结束。
    if (current_packet_count > 0 &&
        (estimate.usage == BandwidthUsage::kOverUsing || !std::isfinite(estimate.loss_rate)))
    {
        const auto reason = estimate.usage == BandwidthUsage::kOverUsing ? ProbeResultReason::BandwidthOveruse :
            ProbeResultReason::BandwidthLoss;
        Complete(ProbeOutcome::Congested, feedback.feedback_time_ms, 0,
            {.reason = reason, .packets = current_packet_count, .lost = current_lost_count,
             .bandwidth_loss_rate = std::isfinite(estimate.loss_rate) ? std::optional<double>(estimate.loss_rate) : std::nullopt});
        return;
    }

    // 用本轮已累计的反馈检查丢包、到达跨度和带宽结算条件。
    Evaluate(feedback.feedback_time_ms);
}

void ProbeController::Evaluate(uint64_t now_ms)
{
    if (!cluster_) return;
    auto& cluster = *cluster_;
    cluster.next_loss_confirmation_ms.reset();
    size_t probes = 0, lost = 0, all_lost = 0;
    size_t confirmed_lost = 0, all_confirmed_lost = 0;
    uint64_t first = std::numeric_limits<uint64_t>::max(), last = 0;
    uint64_t probe_bytes = 0;
    uint64_t first_probe_receive = std::numeric_limits<uint64_t>::max(), last_probe_receive = 0;
    for (const auto& entry : cluster.packets)
    {
        const auto& receipt = entry.second;
        const auto& packet = receipt.packet;
        if (!packet.received)
        {
            ++all_lost;
            const auto confirmation_ms = receipt.first_reported_ms + kProbeLossConfirmationMs;
            if (now_ms >= confirmation_ms)
            {
                ++all_confirmed_lost;
                if (packet.sent_packet.is_probe) ++confirmed_lost;
            }
            else if (!cluster.next_loss_confirmation_ms || confirmation_ms < *cluster.next_loss_confirmation_ms)
                cluster.next_loss_confirmation_ms = confirmation_ms;
        }
        if (!packet.sent_packet.is_probe) continue;
        ++probes;
        if (!packet.received) { ++lost; continue; }
        first = std::min(first, packet.sent_packet.send_time_ms);
        last = std::max(last, packet.sent_packet.send_time_ms);
        probe_bytes += packet.sent_packet.size_bytes;
        first_probe_receive = std::min(first_probe_receive, packet.receive_time_ms);
        last_probe_receive = std::max(last_probe_receive, packet.receive_time_ms);
    }
    const auto all_packets = cluster.packets.size();
    const auto pending_probes = lost - confirmed_lost;
    if (const auto early_lost = EarlyLossCount(all_packets, all_lost, all_confirmed_lost, pending_probes))
    {
        Complete(ProbeOutcome::Congested, now_ms, 0,
            {.reason = ProbeResultReason::FeedbackLoss, .packets = all_packets, .lost = early_lost});
        return;
    }
    if (probes < kMinFeedbackPackets) return;
    if (const auto early_lost = EarlyLossCount(probes, lost, confirmed_lost, pending_probes))
    {
        Complete(ProbeOutcome::Congested, now_ms, 0,
            {.reason = ProbeResultReason::PaddingLoss, .packets = probes, .lost = early_lost});
        return;
    }

    // Stop on sustained queue growth during execution, before waiting for Finished.
    if (last > first && last - first >= kMinSendSpanMs && last_probe_receive >= first_probe_receive)
    {
        const uint64_t send_span = last - first;
        const uint64_t receive_span = last_probe_receive - first_probe_receive;
        if (receive_span > send_span + std::max<uint64_t>(20, send_span / 5))
        {
            Complete(ProbeOutcome::Congested, now_ms, 0,
                {.reason = ProbeResultReason::PaddingArrivalSpan, .packets = probes, .lost = lost,
                 .send_span_ms = send_span, .receive_span_ms = receive_span});
            return;
        }
    }
    if (!cluster.finished_ms) return;
    // The executor charges 300 bytes per padding packet. Unknown feedback is not a receipt.
    const uint64_t expected_packets = cluster.accounted_bytes / 300;
    if (expected_packets < kMinFeedbackPackets || probes * 5 < expected_packets * 4) return;
    if (confirmed_lost * 20 > probes || all_confirmed_lost * 20 > all_packets)
    {
        const bool padding_loss = confirmed_lost * 20 > probes;
        Complete(ProbeOutcome::Congested, now_ms, 0,
            {.reason = padding_loss ? ProbeResultReason::PaddingLoss : ProbeResultReason::FeedbackLoss,
             .packets = padding_loss ? probes : all_packets,
             .lost = padding_loss ? confirmed_lost : all_confirmed_lost});
        return;
    }
    // A few missing statuses can still be corrected by the next TWCC report.
    if (lost * 20 > probes || all_lost * 20 > all_packets) return;
    const uint64_t execution_ms = std::min<uint64_t>(cluster.plan.duration_ms,
        *cluster.finished_ms - cluster.started_ms);
    if (last <= first || last - first < std::max<uint64_t>(kMinSendSpanMs, execution_ms * 7 / 10)) return;
    const uint64_t send_span = last - first;
    if (probe_bytes * 8000.0 / send_span < cluster.plan.bitrate_bps * 0.7)
    {
        Complete(ProbeOutcome::Inconclusive, now_ms, 0,
            {.reason = ProbeResultReason::LowSendRate, .packets = probes, .lost = lost, .send_span_ms = send_span});
        return;
    }

    uint64_t bytes = 0, first_send_size = 0, first_receive_size = 0;
    uint64_t receive_first = std::numeric_limits<uint64_t>::max(), receive_last = 0;
    for (const auto& entry : cluster.packets)
    {
        const auto& packet = entry.second.packet;
        const auto& sent = packet.sent_packet;
        if (!packet.received || sent.send_time_ms < first || sent.send_time_ms > last) continue;
        bytes += sent.size_bytes;
        if (sent.send_time_ms == first && !first_send_size) first_send_size = sent.size_bytes;
        if (packet.receive_time_ms < receive_first)
        { 
            receive_first = packet.receive_time_ms; 
            first_receive_size = sent.size_bytes; 
        }
        receive_last = std::max(receive_last, packet.receive_time_ms);
    }
    if (receive_last <= receive_first) return;
    const uint64_t receive_span = receive_last - receive_first;
    if (receive_span > send_span + std::max<uint64_t>(20, send_span / 5))
    {
        Complete(ProbeOutcome::Congested, now_ms, 0,
            {.reason = ProbeResultReason::MediaAndPaddingArrivalSpan, .packets = probes, .lost = lost,
             .send_span_ms = send_span, .receive_span_ms = receive_span});
        return;
    }
    // Use actual wire-send/arrival spreads, not enqueue time or planned bitrate.
    // Subtract each interval's first packet to avoid the small-cluster rate bias.
    const double send_rate = (bytes - first_send_size) * 8000.0 / send_span;
    const double receive_rate = (bytes - first_receive_size) * 8000.0 / receive_span;
    const double measured = std::min(send_rate, receive_rate) * 0.9;
    const uint32_t ceiling = cluster.plan.pacing_bitrate_bps ? cluster.plan.pacing_bitrate_bps : cluster.plan.bitrate_bps;
    Complete(ProbeOutcome::Succeeded, now_ms, static_cast<uint32_t>(std::min<double>(measured, ceiling)),
        {.packets = probes, .lost = lost, .send_span_ms = send_span, .receive_span_ms = receive_span});
}

void ProbeController::Complete(ProbeOutcome outcome, uint64_t now_ms, uint32_t capacity_bps,
                               ProbeResultEvidence evidence)
{
    result_ = ProbeResult{cluster_->plan.cluster_id, cluster_->plan.generation, outcome, capacity_bps, now_ms, evidence};
    const bool recovery_check = cluster_->plan.recovery_check;
    const auto started_ms = cluster_->started_ms;
    const auto duration_ms = cluster_->plan.duration_ms;
    cluster_.reset();
    last_probe_congested_ = outcome == ProbeOutcome::Congested;
    recovery_signal_ms_.reset();

    // Continue quickly only while the measured capacity is still increasing.
    if (outcome == ProbeOutcome::Succeeded &&
        (!last_successful_probe_ || capacity_bps > last_successful_probe_->capacity_bps))
        last_successful_probe_ = SuccessfulProbe{now_ms, capacity_bps};
    else
        last_successful_probe_.reset();

    // A failed early probe consumes its one attempt without moving the regular probe's deadline.
    if (recovery_check && outcome != ProbeOutcome::Succeeded) return;

    cooldown_started_ms_ = started_ms;
    if (outcome == ProbeOutcome::Succeeded)
    {
        early_probe_started_ = false;
        cooldown_ms_ = kBaseCooldownMs;
        probe_duration_ms_ = std::clamp(duration_ms * 3 / 2, kBaseProbeDurationMs, kMaxProbeDurationMs);
    }
    else if (outcome == ProbeOutcome::Congested || outcome == ProbeOutcome::TimedOut)
    {
        cooldown_ms_ = std::min(cooldown_ms_ * 3 / 2, kMaxCooldownMs);
        probe_duration_ms_ = kBaseProbeDurationMs;
    }
}

void ProbeController::OnTime(uint64_t now_ms)
{
    if (!cluster_) return;
    if (now_ms < cluster_->started_ms)
    { Complete(ProbeOutcome::Aborted, now_ms); return; }
    const uint64_t lifetime = uint64_t(cluster_->plan.duration_ms) + cluster_->feedback_wait_ms;
    if (now_ms - cluster_->started_ms >= lifetime)
        Complete(ProbeOutcome::TimedOut, now_ms);
    else if (cluster_->next_loss_confirmation_ms && now_ms >= *cluster_->next_loss_confirmation_ms)
        Evaluate(now_ms);
}

std::optional<ProbeResult> ProbeController::TakeResult()
{
    return std::exchange(result_, std::nullopt);
}

void ProbeController::Reset()
{
    cluster_.reset();
    result_.reset();
    cooldown_started_ms_.reset();
    cooldown_ms_ = kBaseCooldownMs;
    probe_duration_ms_ = kBaseProbeDurationMs;
    feedback_wait_ms_ = 1000;
    last_successful_probe_.reset();
    recovery_followups_ = 0;
    last_probe_congested_ = false;
    early_probe_started_ = false;
    recovery_signal_ms_.reset();
    previous_delay_trend_ms_.reset();
}
}
