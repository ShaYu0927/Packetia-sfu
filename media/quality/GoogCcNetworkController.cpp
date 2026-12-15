#include "GoogCcNetworkController.h"
#include <algorithm>
#include <stdexcept>

namespace media
{

GoogCcNetworkController::GoogCcNetworkController(const NetworkControllerConfig& config)
    : network_available_(config.network_available), bitrate_(config.bitrate),
      feedback_timeout_ms_(config.feedback_timeout_ms),
      delay_bwe_(config.packet_group_observer_factory ? config.packet_group_observer_factory() : nullptr),
      probe_controller_(config.probe_controller_factory ? config.probe_controller_factory() : nullptr)
{
    if (!probe_controller_) probe_controller_ = std::make_unique<ProbeController>();
    if (!feedback_timeout_ms_) throw std::invalid_argument("feedback timeout must be positive");
    policy_.SetBitrateConstraints(config.bitrate);
    delay_bwe_.SetBitrateConstraints(config.bitrate);
}

NetworkControlUpdate GoogCcNetworkController::OnNetworkAvailability(const NetworkAvailability& msg)
{
    if (network_available_ == msg.network_available) return latest_update_;
    network_available_ = msg.network_available;
    if (!network_available_)
    {
        ResetFeedback();
    }
    return latest_update_;
}

NetworkControlUpdate GoogCcNetworkController::OnNetworkRouteChange(const NetworkRouteChange& msg)
{
    bitrate_ = msg.bitrate;
    delay_bwe_.SetBitrateConstraints(bitrate_);
    ResetFeedback();
    return latest_update_;
}

void GoogCcNetworkController::ResetFeedback()
{
    probe_controller_->Reset();
    last_probe_result_.reset();
    ++probe_generation_;
    stats_.Reset();
    delay_bwe_.Reset();
    policy_ = NetworkController();
    policy_.SetBitrateConstraints(bitrate_);
    latest_feedback_ = WeakNetFeedback{};
    latest_bwe_.reset();
    has_feedback_ = false;
    last_feedback_time_ms_.reset();
    last_twcc_time_ms_.reset();
    latest_update_ = NetworkControlUpdate{};
}

void GoogCcNetworkController::ExpireFeedback(uint64_t now_ms)
{
    const auto expired = [this, now_ms](const std::optional<uint64_t>& at) {
        return at && now_ms >= *at && now_ms - *at >= feedback_timeout_ms_;
    };
    if (expired(last_feedback_time_ms_))
        ResetFeedback();
    else if (expired(last_twcc_time_ms_))
    {
        // RR can stay fresh while TWCC is absent. Do not join the next TWCC
        // sample to old receive-rate windows or old delay/rate-control history.
        delay_bwe_.Reset();
        delay_bwe_.SetRtt(latest_feedback_.rtt_ms);
        latest_bwe_.reset();
        last_twcc_time_ms_.reset();
        probe_controller_->Reset();
        last_probe_result_.reset();
        ++probe_generation_;
    }
}

NetworkControlUpdate GoogCcNetworkController::OnProcessInterval(const ProcessInterval& msg)
{
    ExpireFeedback(msg.at_time_ms);
    probe_controller_->OnTime(msg.at_time_ms);
    if (const auto result = probe_controller_->TakeResult()) last_probe_result_ = result;
    // No synthetic feedback or bitrate growth on timer ticks.
    return GetNetworkState(msg.at_time_ms);
}

NetworkControlUpdate GoogCcNetworkController::OnRoundTripTimeUpdate(const RoundTripTimeUpdate& msg)
{
    if (!network_available_) return EmptyUpdate();
    ExpireFeedback(msg.at_time_ms);
    // RTT 本身不提供吞吐信息；只有已经收到其他反馈后才重新计算策略，
    // 避免启动阶段凭一个 RTT 样本产生没有依据的目标码率。
    latest_feedback_.now_ms = msg.at_time_ms;
    latest_feedback_.rtt_ms = msg.rtt_ms;
    delay_bwe_.SetRtt(msg.rtt_ms);
    stats_.OnRttSample(msg.rtt_ms, msg.at_time_ms);
    if (network_available_ && has_feedback_ && latest_bwe_)
    {
        latest_update_ = policy_.OnBweResultAndFeedback(*latest_bwe_, latest_feedback_);
        latest_update_.target_rate.estimate.smoothed = stats_.GetSnapshot(msg.at_time_ms);
        return latest_update_;
    }
    if (!has_feedback_) return EmptyUpdate();
    latest_update_ = policy_.OnFeedback(latest_feedback_);
    latest_update_.target_rate.estimate.smoothed = stats_.GetSnapshot(msg.at_time_ms);
    return latest_update_;
}

NetworkControlUpdate GoogCcNetworkController::OnTransportPacketsFeedback(const TransportPacketsFeedbackMessage& msg)
{
    if (!network_available_) return EmptyUpdate();
    const auto now_ms = msg.feedback.feedback_time_ms;
    ExpireFeedback(now_ms);

    const bool has_packet_feedback = !msg.feedback.packet_feedbacks.empty();
    if (has_packet_feedback || msg.has_newly_missing_media)
    {
        last_feedback_time_ms_ = std::max(last_feedback_time_ms_.value_or(0), now_ms);
        last_twcc_time_ms_ = std::max(last_twcc_time_ms_.value_or(0), now_ms);
    }

    std::optional<double> loss_sample;
    if (msg.confirmed_loss)
    {
        if (last_twcc_time_ms_ && msg.confirmed_loss->HasPackets())
            loss_sample = msg.confirmed_loss->LossRate();
    }
    else if (has_packet_feedback)
        loss_sample = msg.feedback.LossRate();

    BweResult bwe = latest_bwe_.value_or(BweResult{});
    if (has_packet_feedback)
    {
        // A report with unresolved gaps still supplies fresh receive timing.
        // Keep the previous TWCC loss rate until another window is finalized.
        const auto loss_rate = msg.confirmed_loss ?
            std::optional<double>{loss_sample.value_or(latest_bwe_ ? bwe.loss_rate : 0.0)} : std::nullopt;
        bwe = delay_bwe_.OnTransportFeedback(msg.feedback, loss_rate);
    }
    else if (loss_sample)
        bwe = delay_bwe_.OnLossReport(bwe, *loss_sample, now_ms);

    if (!msg.probe_corrections.empty())
    {
        TransportFeedback probe_feedback = msg.feedback;
        probe_feedback.packet_feedbacks.insert(probe_feedback.packet_feedbacks.end(),
            msg.probe_corrections.begin(), msg.probe_corrections.end());
        // A correction-only report supplies no new congestion estimate.
        probe_controller_->OnFeedback(probe_feedback, delay_bwe_.GroupObservation(),
            has_packet_feedback ? bwe : BweResult{});
    }
    else if (has_packet_feedback)
        probe_controller_->OnFeedback(msg.feedback, delay_bwe_.GroupObservation(), bwe);

    bool budget_changed = false;
    if (const auto result = probe_controller_->TakeResult())
    {
        last_probe_result_ = result;
        if (result->generation == probe_generation_ && result->outcome == ProbeOutcome::Succeeded &&
            (has_packet_feedback || latest_bwe_))
        {
            const auto previous_bwe = bwe;
            bwe = delay_bwe_.ApplyProbeEstimate(bwe, result->capacity_bps);
            budget_changed = bwe.target_bitrate_bps != previous_bwe.target_bitrate_bps ||
                bwe.estimate_valid != previous_bwe.estimate_valid;
        }
    }
    if (!has_packet_feedback && !loss_sample && !budget_changed) return EmptyUpdate();
    if (has_packet_feedback && !latest_bwe_) latest_feedback_.loss_rate = 0.0;
    latest_bwe_ = bwe;

    if (has_packet_feedback || loss_sample)
    {
        latest_feedback_.now_ms = std::max(latest_feedback_.now_ms, now_ms);
        if (has_packet_feedback)
        {
            latest_feedback_.receive_bitrate_bps = bwe.incoming_bitrate_bps;
            latest_feedback_.delay_gradient_ms = bwe.delay_trend_ms;
        }
        if (loss_sample) latest_feedback_.loss_rate = *loss_sample;
        has_feedback_ = true;
        stats_.OnTransportFeedback(has_packet_feedback ? bwe.incoming_bitrate_bps : 0, loss_sample, now_ms);
    }
    latest_update_ = policy_.OnBweResultAndFeedback(bwe, latest_feedback_);
    latest_update_.target_rate.estimate.smoothed = stats_.GetSnapshot(now_ms);
    return latest_update_;
}

NetworkControlUpdate GoogCcNetworkController::OnReceiverFeedback(const WeakNetFeedback& feedback)
{
    // RR、NACK、PLI 等非 TWCC 指标仍沿用原来的弱网控制入口。
    if (!network_available_) return EmptyUpdate();
    ExpireFeedback(feedback.now_ms);
    latest_feedback_ = feedback;
    has_feedback_ = true;
    last_feedback_time_ms_ = feedback.now_ms;
    delay_bwe_.SetRtt(feedback.rtt_ms);
    // Once RR fallback takes over, an RTT event must not replay old TWCC BWE.
    latest_bwe_.reset();
    stats_.OnFeedback(feedback);
    latest_update_ = policy_.OnFeedback(feedback);
    latest_update_.target_rate.estimate.smoothed = stats_.GetSnapshot(feedback.now_ms);
    return latest_update_;
}

NetworkControlUpdate GoogCcNetworkController::GetNetworkState(uint64_t at_time_ms) const
{
    // 状态查询必须是只读操作，不能推进码率或丢包统计窗口。
    if (!network_available_) return EmptyUpdate();
    auto result = latest_update_;
    if (result.has_target_rate)
        result.target_rate.estimate.smoothed = stats_.GetSnapshot(
            at_time_ms ? at_time_ms : latest_feedback_.now_ms);
    return result;
}

ControllerDiagnostics GoogCcNetworkController::GetDiagnostics(uint64_t now_ms) const
{
    ControllerDiagnostics result;
    result.feedback_time_ms = last_feedback_time_ms_;
    result.twcc_time_ms = last_twcc_time_ms_;
    result.feedback_valid = network_available_ && has_feedback_ && last_feedback_time_ms_ &&
        now_ms >= *last_feedback_time_ms_ && now_ms - *last_feedback_time_ms_ < feedback_timeout_ms_;
    if (!result.feedback_valid) return result;
    result.control = GetNetworkState(now_ms);
    result.feedback_source = latest_bwe_ ? "twcc" : "rr";
    result.loss_rate = latest_feedback_.loss_rate;
    const auto smooth = stats_.GetSnapshot(now_ms);
    result.rtt_ms = smooth.rtt_ms;
    result.jitter_ms = smooth.jitter_ms;
    if (latest_bwe_)
    {
        result.bwe_estimate_valid = latest_bwe_->estimate_valid;
        result.usage = latest_bwe_->usage;
        if (latest_bwe_->estimate_valid) result.receive_bitrate_bps = latest_bwe_->incoming_bitrate_bps;
        const auto& groups = delay_bwe_.GroupObservation();
        result.delay_trend_ms = groups.delay_trend_ms;
        result.delay_slope = groups.delay_trend_slope;
    }
    return result;
}

std::optional<ProbeResult> GoogCcNetworkController::RecoveryProbeResult() const
{
    if (last_probe_result_ && last_probe_result_->generation == probe_generation_ &&
        last_probe_result_->outcome == ProbeOutcome::Succeeded &&
        latest_bwe_ && latest_bwe_->estimate_valid && latest_bwe_->usage == BandwidthUsage::kNormal &&
        latest_bwe_->loss_rate >= 0.0 && latest_bwe_->loss_rate <= 0.05)
        return last_probe_result_;
    return std::nullopt;
}

NetworkControlUpdate GoogCcNetworkController::EmptyUpdate() const
{
    return NetworkControlUpdate{};
}

ProbeDecision GoogCcNetworkController::GetProbeDecision(const ProbeRequest& request)
{
    if (!network_available_) return {true, std::nullopt, ProbeDecisionReason::NetworkUnavailable};
    ProbeContext context;
    context.request = request;
    context.constraints = bitrate_;
    context.target_bitrate_bps = latest_update_.has_target_rate ? latest_update_.target_rate.target_bitrate_bps : 0;
    context.rtt_ms = latest_feedback_.rtt_ms;
    context.bandwidth_estimate = latest_bwe_;
    context.bandwidth_estimate_time_ms = last_twcc_time_ms_;
    auto decision = probe_controller_->OnProcessInterval(context);
    if (decision.plan) decision.plan->generation = probe_generation_;
    return decision;
}

NetworkControlUpdate GoogCcNetworkController::OnProbeEvent(const ProbeEvent& event)
{
    if (event.plan.generation != probe_generation_) return EmptyUpdate();
    probe_controller_->OnProbeEvent(event);
    if (const auto result = probe_controller_->TakeResult())
    {
        last_probe_result_ = result;
        if (result->outcome == ProbeOutcome::Succeeded && latest_bwe_)
        {
            latest_bwe_ = delay_bwe_.ApplyProbeEstimate(*latest_bwe_, result->capacity_bps);
            latest_update_ = policy_.OnBweResultAndFeedback(*latest_bwe_, latest_feedback_);
            latest_update_.target_rate.estimate.smoothed = stats_.GetSnapshot(event.at_time_ms);
            return latest_update_;
        }
    }
    return EmptyUpdate();
}

}
