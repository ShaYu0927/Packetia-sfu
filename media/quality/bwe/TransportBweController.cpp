#include "TransportBweController.h"
#include "../QosTrace.h"
#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace
{
int64_t RateControlTime(uint64_t now_ms)
{
    return static_cast<int64_t>(std::min<uint64_t>(now_ms, std::numeric_limits<int64_t>::max()));
}
}

TransportBweController::TransportBweController(std::unique_ptr<media::IPacketGroupObserver> groups)
    : group_observer_(groups ? std::move(groups) : std::make_unique<media::PacketGroupObserver>())
{
}

void TransportBweController::SetBitrateConstraints(const media::BitrateConstraints& constraints)
{
    bitrate_controller_.SetBitrateConstraints(constraints.min_bitrate_bps,
        constraints.start_bitrate_bps, constraints.max_bitrate_bps);
    Reset();
}

void TransportBweController::SetRtt(uint32_t rtt_ms)
{
    if (!rtt_ms) return;
    rtt_ms_ = rtt_ms;
    bitrate_controller_.SetRtt(rtt_ms);
}

void TransportBweController::Reset()
{
    trend_detector_.Reset();
    incoming_bitrate_.Reset();
    bitrate_controller_.Reset();
    rtt_ms_ = 0;
    group_observer_->Reset();
    group_observation_ = {};
    last_delay_trend_ms_ = 0.0;
}

BweResult TransportBweController::OnTransportFeedback(const media::TransportFeedback& feedback,
                                                      std::optional<double> loss_rate)
{
    /* 分组观察算法 */
    group_observation_ = group_observer_->OnFeedback(feedback,
        {feedback.feedback_time_ms, bitrate_controller_.target_bitrate_bps(), rtt_ms_});
    trend_detector_.SetNetworkEstimate(bitrate_controller_.target_bitrate_bps(), rtt_ms_);
    trend_detector_.SetRateControlRegion(bitrate_controller_.region());
    BandwidthUsage usage = BandwidthUsage::kNormal;
    uint32_t incoming_bitrate_bps = 0;

    std::vector<const media::PacketFeedback*> received_packets;
    received_packets.reserve(feedback.packet_feedbacks.size());

    for (const auto& packet : feedback.packet_feedbacks)
    {
        if (packet.received)
        {
            received_packets.push_back(&packet);
        }
    }

    /* 时延排序 */
    std::sort(received_packets.begin(), received_packets.end(),
              [](const media::PacketFeedback* lhs, const media::PacketFeedback* rhs) {
                  const auto& left = lhs->sent_packet;
                  const auto& right = rhs->sent_packet;

                  if (left.transport_sequence >= 0 && right.transport_sequence >= 0 &&
                      left.transport_sequence != right.transport_sequence)
                  {
                      return left.transport_sequence < right.transport_sequence;
                  }

                  return left.send_time_ms < right.send_time_ms;
              });

    for (const auto* packet : received_packets)
    {
        const auto& sent = packet->sent_packet;
        usage = trend_detector_.OnPacket(static_cast<uint32_t>(sent.send_time_ms),
                                         static_cast<int64_t>(packet->receive_time_ms),
                                         sent.size_bytes);
    }

    // Receive-rate samples need receive-clock order; the trend detector above
    // uses send order and skips backwards arrival samples caused by reordering.
    std::sort(received_packets.begin(), received_packets.end(), [](const auto* a, const auto* b) {
        return a->receive_time_ms < b->receive_time_ms;
    });
    for (const auto* packet : received_packets)
        incoming_bitrate_bps = incoming_bitrate_.Update(packet->sent_packet.size_bytes,
            static_cast<int64_t>(packet->receive_time_ms));

    // 新算法尚未给出某项判断时，继续使用对应的现有逐包结果。
    if (group_observation_.usage) usage = *group_observation_.usage;
    if (group_observation_.receive_bitrate_bps)
        incoming_bitrate_bps = *group_observation_.receive_bitrate_bps;
    const double packet_loss = group_observation_.loss_rate && std::isfinite(*group_observation_.loss_rate) ?
        std::clamp(*group_observation_.loss_rate, 0.0, 1.0) : feedback.LossRate();
    BweResult result = bitrate_controller_.Update(usage,
                                                  incoming_bitrate_bps,
                                                  loss_rate.value_or(packet_loss),
                                                  RateControlTime(feedback.feedback_time_ms));
    result.delay_trend_ms = group_observation_.delay_trend_ms && std::isfinite(*group_observation_.delay_trend_ms) ?
        *group_observation_.delay_trend_ms : trend_detector_.effective_trend_ms();
    last_delay_trend_ms_ = result.delay_trend_ms;
    NotifyBweResult(result);
    return result;
}

BweResult TransportBweController::OnLossReport(BweResult previous, double loss_rate, uint64_t now_ms)
{
    // A completed loss window supplies no new throughput or delay sample.
    BweResult result = bitrate_controller_.Update(BandwidthUsage::kNormal, 0, loss_rate, RateControlTime(now_ms));
    result.usage = previous.usage;
    result.delay_trend_ms = previous.delay_trend_ms;
    result.incoming_bitrate_bps = previous.incoming_bitrate_bps;
    NotifyBweResult(result);
    return result;
}
/**
 * @brief 根据当前拥塞状态和丢包率，决定是否采纳探测带宽。
 *
 * 当探测带宽大于 0、拥塞状态为 Normal，且丢包率为有限值并且不超过 5% 时，
 * 将探测结果交给码率控制器更新目标码率，把状态切到 Hold，并通知观察者。
 *
 * @param result BweResult，当前带宽估计，包含目标码率、拥塞状态和丢包率。
 * @param capacity_bps uint32_t，本轮探测测得的带宽，单位为 bit/s。
 * @return BweResult，采纳时返回更新后的带宽估计，否则原样返回 result。
 */
BweResult TransportBweController::ApplyProbeEstimate(BweResult result, uint32_t capacity_bps)
{
    if (!capacity_bps || result.usage != BandwidthUsage::kNormal ||
        !std::isfinite(result.loss_rate) || result.loss_rate > 0.05)
    {
        if (media::QosTraceEnabled())
            media::WriteQosEvent("qos_probe_estimate_rejected", {
                {"capacity_bps", capacity_bps},
                {"target_bps", result.target_bitrate_bps},
                {"usage", static_cast<int>(result.usage)},
                {"loss_rate", std::isfinite(result.loss_rate)
                    ? std::optional<double>{result.loss_rate} : std::nullopt},
            });
        return result;
    }

    /* 内层控制器从当前目标和探测值中取较大值，再限制到配置的码率范围 */
    bitrate_controller_.ApplyProbeEstimate(capacity_bps);
    result.target_bitrate_bps = bitrate_controller_.target_bitrate_bps();
    result.estimate_valid = true;
    result.rc_state = RateControlState::kHold;
    NotifyBweResult(result);
    return result;
}

void TransportBweController::AddObserver(const std::shared_ptr<IBweObserver>& observer)
{
    if (!observer)
    {
        return;
    }

    observers_.push_back(observer);
}

void TransportBweController::RemoveObserver(const std::shared_ptr<IBweObserver>& observer)
{
    observers_.erase(
        std::remove_if(observers_.begin(), observers_.end(),
                       [&](const std::weak_ptr<IBweObserver>& weak_observer) {
                           auto locked = weak_observer.lock();
                           return !locked || locked == observer;
                       }),
        observers_.end());
}

void TransportBweController::NotifyBweResult(const BweResult& result)
{
    std::vector<std::shared_ptr<IBweObserver>> snapshot;
    snapshot.reserve(observers_.size());

    for (auto& observer : observers_)
    {
        if (auto locked = observer.lock())
        {
            snapshot.push_back(locked);
        }
    }

    observers_.erase(
        std::remove_if(observers_.begin(), observers_.end(),
                       [](const std::weak_ptr<IBweObserver>& observer) {
                           return observer.expired();
                       }),
        observers_.end());

    for (auto& observer : snapshot)
    {
        observer->OnBweResult(result);
    }
}
