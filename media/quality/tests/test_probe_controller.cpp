#include <gtest/gtest.h>
#include "GoogCcNetworkController.h"
#include "ProbeController.h"
#include "SendSideController.h"

#include <algorithm>
#include <iostream>
#include <limits>

namespace
{
using namespace media;
ProbeContext Context(uint64_t now = 1000)
{
    ProbeContext context;
    context.request = {now, 1, 0, 400000};
    context.constraints = {100000, 200000, 2000000};
    context.target_bitrate_bps = 200000;
    context.rtt_ms = 80;
    return context;
}
ProbePlan Start(ProbeController& controller)
{
    auto decision = controller.OnProcessInterval(Context());
    EXPECT_TRUE(decision.handled);
    EXPECT_TRUE(decision.plan);
    auto plan = decision.plan.value_or(ProbePlan{});
    plan.cluster_id = 7;
    plan.generation = 1;
    controller.OnProbeEvent({ProbeEventType::Started, plan, 1, 1000, 0});
    return plan;
}
TransportFeedback Receipts(int cluster = 7)
{
    TransportFeedback feedback;
    feedback.feedback_time_ms = 1550;
    for (int i = 0; i < 62; ++i)
    {
        PacketFeedback packet;
        packet.sent_packet.transport_sequence = i;
        packet.sent_packet.send_time_ms = 1000 + i * 8;
        packet.sent_packet.size_bytes = 264;
        packet.sent_packet.is_probe = true;
        packet.sent_packet.probe_cluster_id = cluster;
        packet.received = true;
        packet.receive_time_ms = 50000 + i * 8; // A different clock offset is harmless.
        feedback.packet_feedbacks.push_back(packet);
    }
    return feedback;
}
void Finish(ProbeController& controller, const ProbePlan& plan)
{
    controller.OnProbeEvent({ProbeEventType::Finished, plan, 1, 1500, 62 * 300});
}

TEST(ProbeController, PlansExtraPaddingWithinTotalCapacityAndWaitsForCluster)
{
    ProbeController controller;
    auto context = Context();
    context.request.active_bitrate_bps = 100000;
    auto decision = controller.OnProcessInterval(context);
    ASSERT_TRUE(decision.plan);
    EXPECT_EQ(decision.plan->bitrate_bps, 200000U);
    EXPECT_EQ(decision.plan->pacing_bitrate_bps, 300000U);
    EXPECT_EQ(decision.plan->duration_ms, 500U);
    EXPECT_EQ(decision.plan->max_bytes, 12500U);
    Start(controller);
    EXPECT_FALSE(controller.OnProcessInterval(Context(1200)).plan);
}

TEST(ProbeController, RecoveryThresholdDrivesGoalAndSingleRoundGrowthRemainsBounded)
{
    ProbeController controller;
    auto context = Context();
    context.request.active_bitrate_bps = 1000000;
    context.request.candidate_bitrate_bps = 300000;
    context.request.required_budget_bps = 1600000;
    context.constraints = {100000, 1200000, 3000000};
    context.target_bitrate_bps = 1200000;
    auto decision = controller.OnProcessInterval(context);
    ASSERT_TRUE(decision.plan);
    EXPECT_EQ(decision.plan->pacing_bitrate_bps, 1800000U); // Capped at 1.5 times current target.
    EXPECT_EQ(decision.plan->bitrate_bps, 800000U); // Subtract active media, not the current estimate.
    context.target_bitrate_bps = 2000000;
    decision = controller.OnProcessInterval(context);
    ASSERT_TRUE(decision.plan);
    EXPECT_EQ(decision.plan->pacing_bitrate_bps, 2400000U); // 1.5 times the recovery threshold.
    EXPECT_EQ(decision.plan->bitrate_bps, 1400000U);
    context.request.required_budget_bps = 3000001;
    decision = controller.OnProcessInterval(context);
    EXPECT_FALSE(decision.plan);
    EXPECT_EQ(decision.reason, ProbeDecisionReason::RecoveryExceedsMaximum);
    context.request.required_budget_bps = std::numeric_limits<uint64_t>::max();
    EXPECT_EQ(controller.OnProcessInterval(context).reason, ProbeDecisionReason::RecoveryExceedsMaximum);
}

TEST(ProbeController, FreshCongestionBlocksStartAndFreshRecoveryAllowsIt)
{
    ProbeController controller;
    auto context = Context();
    context.bandwidth_estimate = BweResult{};
    context.bandwidth_estimate_time_ms = 900;
    context.bandwidth_estimate->usage = BandwidthUsage::kOverUsing;
    auto decision = controller.OnProcessInterval(context);
    EXPECT_FALSE(decision.plan);
    EXPECT_EQ(decision.reason, ProbeDecisionReason::Congested);
    EXPECT_STREQ(ToString(decision.reason), "Congested");

    context.bandwidth_estimate->usage = BandwidthUsage::kNormal;
    decision = controller.OnProcessInterval(context);
    EXPECT_TRUE(decision.plan);
    EXPECT_EQ(decision.reason, ProbeDecisionReason::Planned);
    for (const double loss : {0.06, std::numeric_limits<double>::quiet_NaN()})
    {
        context.bandwidth_estimate->loss_rate = loss;
        decision = controller.OnProcessInterval(context);
        EXPECT_FALSE(decision.plan);
        EXPECT_EQ(decision.reason, ProbeDecisionReason::Congested);
    }
}

TEST(ProbeController, SilentPausedVideoIsNotBlockedForeverByOldCongestion)
{
    ProbeController controller;
    auto context = Context(2000);
    context.bandwidth_estimate = BweResult{};
    context.bandwidth_estimate->usage = BandwidthUsage::kOverUsing;
    context.bandwidth_estimate_time_ms = 1000;
    EXPECT_EQ(controller.OnProcessInterval(context).reason, ProbeDecisionReason::Congested);
    context.request.now_ms = 2001;
    EXPECT_TRUE(controller.OnProcessInterval(context).plan);
    // Without the source feedback time, freshness cannot be asserted.
    context.bandwidth_estimate_time_ms.reset();
    EXPECT_TRUE(controller.OnProcessInterval(context).plan);
}

TEST(ProbeController, DecisionExplainsDemandCapacityAndStateGates)
{
    ProbeController controller;
    auto context = Context();
    context.request.candidate_bitrate_bps = 0;
    EXPECT_EQ(controller.OnProcessInterval(context).reason, ProbeDecisionReason::NoDemand);
    context = Context();
    context.request.active_bitrate_bps = context.constraints.max_bitrate_bps;
    EXPECT_EQ(controller.OnProcessInterval(context).reason, ProbeDecisionReason::NoHeadroom);
    context.request.active_bitrate_bps = 350000; // Below max, but above this round's ceiling.
    EXPECT_EQ(controller.OnProcessInterval(context).reason, ProbeDecisionReason::NoHeadroom);
    context = Context();
    context.request.candidate_bitrate_bps = 100;
    EXPECT_EQ(controller.OnProcessInterval(context).reason, ProbeDecisionReason::TooSmall);
    auto plan = Start(controller);
    EXPECT_EQ(controller.OnProcessInterval(Context(1100)).reason, ProbeDecisionReason::InProgress);
    controller.OnProbeEvent({ProbeEventType::Aborted, plan, 1, 1200, 0});
    EXPECT_EQ(controller.OnProcessInterval(Context(1201)).reason, ProbeDecisionReason::CoolingDown);
}

TEST(ProbeController, GrowingQueueStopsExecutionBeforeFinishedAfterEnoughObservation)
{
    ProbeController controller;
    const auto plan = Start(controller);
    auto first = Receipts();
    first.feedback_time_ms = 1200;
    first.packet_feedbacks.resize(14);
    for (size_t index = 0; index < first.packet_feedbacks.size(); ++index)
        first.packet_feedbacks[index].receive_time_ms = 50000 + index * 12;

    TransportFeedback second;
    second.feedback_time_ms = 1220;
    second.packet_feedbacks.push_back(first.packet_feedbacks.back());
    first.packet_feedbacks.pop_back();

    controller.OnFeedback(first, {}, {});
    EXPECT_FALSE(controller.TakeResult());
    EXPECT_EQ(controller.OnProcessInterval(Context(first.feedback_time_ms)).reason,
        ProbeDecisionReason::InProgress);

    controller.OnFeedback(second, {}, {});
    const auto result = controller.TakeResult();
    ASSERT_TRUE(result);
    EXPECT_EQ(result->outcome, ProbeOutcome::Congested);
    EXPECT_EQ(result->at_time_ms, second.feedback_time_ms);
    EXPECT_EQ(result->capacity_bps, 0U);
    Finish(controller, plan);
    EXPECT_FALSE(controller.TakeResult());
}

TEST(ProbeController, CurrentMediaFeedbackCanStopPaddingButOldMediaCannot)
{
    ProbeController controller;
    Start(controller);
    auto feedback = Receipts();
    feedback.feedback_time_ms = 1200;
    feedback.packet_feedbacks.resize(1);
    auto& packet = feedback.packet_feedbacks.front();
    packet.sent_packet.is_probe = false;
    packet.sent_packet.send_time_ms = 999;
    BweResult bwe;
    bwe.usage = BandwidthUsage::kOverUsing;
    controller.OnFeedback(feedback, {}, bwe);
    EXPECT_FALSE(controller.TakeResult());
    packet.sent_packet.send_time_ms = 1100;
    controller.OnFeedback(feedback, {}, bwe);
    const auto result = controller.TakeResult();
    ASSERT_TRUE(result);
    EXPECT_EQ(result->outcome, ProbeOutcome::Congested);
}

TEST(ProbeController, RawTwccLossStopsExecutionEvenIfSmoothedEstimateHasNoLoss)
{
    ProbeController controller;
    Start(controller);
    auto feedback = Receipts();
    feedback.feedback_time_ms = 1200;
    feedback.packet_feedbacks.resize(20);
    feedback.packet_feedbacks[0].received = false;
    feedback.packet_feedbacks[1].received = false;
    controller.OnFeedback(feedback, {}, {});
    const auto result = controller.TakeResult();
    ASSERT_TRUE(result);
    EXPECT_EQ(result->outcome, ProbeOutcome::Congested);
    EXPECT_EQ(result->evidence.reason, ProbeResultReason::FeedbackLoss);
    EXPECT_EQ(result->evidence.packets, 20U);
    EXPECT_EQ(result->evidence.lost, 2U);
}

TEST(ProbeController, SmallLossReportCanBeCorrectedByLaterReceipts)
{
    ProbeController controller;
    const auto plan = Start(controller);
    auto first = Receipts();
    first.feedback_time_ms = 1090;
    first.packet_feedbacks.resize(6);
    first.packet_feedbacks[0].received = false;
    first.packet_feedbacks[1].received = false;
    BweResult bwe;
    bwe.loss_rate = 2.0 / 6.0;
    controller.OnFeedback(first, {}, bwe);
    EXPECT_FALSE(controller.TakeResult());

    Finish(controller, plan);
    controller.OnFeedback(Receipts(), {}, {});
    const auto result = controller.TakeResult();
    ASSERT_TRUE(result);
    EXPECT_EQ(result->outcome, ProbeOutcome::Succeeded);
    EXPECT_EQ(result->evidence.lost, 0U);
}

TEST(ProbeController, LossBeforeProbeWindowDoesNotStopExecution)
{
    ProbeController controller;
    Start(controller);
    auto feedback = Receipts();
    feedback.feedback_time_ms = 1200;
    feedback.packet_feedbacks.resize(4);
    auto& old_received = feedback.packet_feedbacks[0];
    old_received.sent_packet.send_time_ms = 984;
    old_received.sent_packet.is_probe = false;
    auto& old_lost = feedback.packet_feedbacks[1];
    old_lost.sent_packet.send_time_ms = 992;
    old_lost.sent_packet.is_probe = false;
    old_lost.received = false;

    controller.OnFeedback(feedback, {}, {});
    EXPECT_FALSE(controller.TakeResult());
    EXPECT_EQ(controller.OnProcessInterval(Context(feedback.feedback_time_ms)).reason,
        ProbeDecisionReason::InProgress);
}

TEST(ProbeController, ExecutionWithoutReceiptsTimesOutAndBacksOff)
{
    ProbeController controller;
    auto plan = Start(controller);
    Finish(controller, plan);
    EXPECT_FALSE(controller.TakeResult());
    controller.OnTime(2499);
    EXPECT_FALSE(controller.TakeResult());
    controller.OnTime(2500);
    auto result = controller.TakeResult();
    ASSERT_TRUE(result);
    EXPECT_EQ(result->outcome, ProbeOutcome::TimedOut);
    EXPECT_EQ(result->capacity_bps, 0U);
    EXPECT_FALSE(controller.OnProcessInterval(Context(8499)).plan);
    EXPECT_TRUE(controller.OnProcessInterval(Context(8500)).plan);
}

TEST(ProbeController, MeasuresActualRateAndRequiresBothExecutionAndFeedback)
{
    ProbeController controller;
    auto plan = Start(controller);
    controller.OnFeedback(Receipts(), {}, {});
    EXPECT_FALSE(controller.TakeResult());
    Finish(controller, plan);
    auto result = controller.TakeResult();
    ASSERT_TRUE(result);
    EXPECT_EQ(result->outcome, ProbeOutcome::Succeeded);
    EXPECT_EQ(result->capacity_bps, 237600U); // 264 bytes / 8 ms, with 10% headroom.
    EXPECT_FALSE(controller.OnProcessInterval(Context(4499)).plan);
    EXPECT_TRUE(controller.OnProcessInterval(Context(4500)).plan);
}

TEST(ProbeController, ReorderedSplitFeedbackAndDuplicatesAreBoundedAndDeduplicated)
{
    ProbeController controller;
    auto plan = Start(controller);
    Finish(controller, plan);
    auto feedback = Receipts();
    auto second = feedback;
    feedback.packet_feedbacks.resize(31);
    second.packet_feedbacks.erase(second.packet_feedbacks.begin(), second.packet_feedbacks.begin() + 31);
    std::reverse(second.packet_feedbacks.begin(), second.packet_feedbacks.end());
    controller.OnFeedback(second, {}, {});
    for (int i = 0; i < 4; ++i) controller.OnFeedback(second, {}, {});
    EXPECT_FALSE(controller.TakeResult());
    controller.OnFeedback(feedback, {}, {});
    auto result = controller.TakeResult();
    ASSERT_TRUE(result);
    EXPECT_EQ(result->capacity_bps, 237600U);
    controller.OnFeedback(feedback, {}, {});
    EXPECT_FALSE(controller.TakeResult());
}

TEST(ProbeController, OtherClustersAndOldFeedbackCannotCompleteCurrentCluster)
{
    ProbeController controller;
    auto plan = Start(controller);
    Finish(controller, plan);
    controller.OnFeedback(Receipts(6), {}, {});
    EXPECT_FALSE(controller.TakeResult());
    controller.Reset();
    controller.OnFeedback(Receipts(), {}, {});
    EXPECT_FALSE(controller.TakeResult());
    EXPECT_TRUE(controller.OnProcessInterval(Context(1600)).plan);
}

TEST(ProbeController, LossOrGrowingQueueRejectsCapacity)
{
    for (int scenario = 0; scenario < 3; ++scenario)
    {
        ProbeController controller;
        auto plan = Start(controller);
        Finish(controller, plan);
        auto feedback = Receipts();
        BweResult bwe;
        if (scenario == 0)
            for (int i = 0; i < 6; ++i) feedback.packet_feedbacks[i].received = false;
        if (scenario == 1)
            for (size_t i = 0; i < feedback.packet_feedbacks.size(); ++i)
                feedback.packet_feedbacks[i].receive_time_ms = 50000 + i * 12;
        if (scenario == 2) bwe.usage = BandwidthUsage::kOverUsing;
        controller.OnFeedback(feedback, {}, bwe);
        auto result = controller.TakeResult();
        ASSERT_TRUE(result) << scenario;
        EXPECT_EQ(result->outcome, ProbeOutcome::Congested) << scenario;
        EXPECT_EQ(result->capacity_bps, 0U);
    }
}

TEST(ProbeController, CompressedArrivalsDoNotInventExtraCapacity)
{
    ProbeController controller;
    auto plan = Start(controller);
    Finish(controller, plan);
    auto feedback = Receipts();
    for (size_t i = 0; i < feedback.packet_feedbacks.size(); ++i)
        feedback.packet_feedbacks[i].receive_time_ms = 50000 + i;
    controller.OnFeedback(feedback, {}, {});
    auto result = controller.TakeResult();
    ASSERT_TRUE(result);
    EXPECT_EQ(result->capacity_bps, 237600U);
}

TEST(ProbeController, InsufficientActualSendRateDoesNotValidateScheduledRate)
{
    ProbeController controller;
    auto plan = Start(controller);
    Finish(controller, plan);
    auto feedback = Receipts();
    for (auto& packet : feedback.packet_feedbacks) packet.sent_packet.size_bytes = 100;
    controller.OnFeedback(feedback, {}, {});
    auto result = controller.TakeResult();
    ASSERT_TRUE(result);
    EXPECT_EQ(result->outcome, ProbeOutcome::Inconclusive);
    EXPECT_EQ(result->capacity_bps, 0U);
}

TEST(ProbeController, CountsOnlyActuallyReceivedActiveMediaAlongsidePadding)
{
    for (const bool include_media : {false, true})
    {
        ProbeController controller;
        auto context = Context();
        context.request.active_bitrate_bps = 100000;
        auto plan = *controller.OnProcessInterval(context).plan;
        plan.cluster_id = 7;
        controller.OnProbeEvent({ProbeEventType::Started, plan, 1, 1000, 0});
        auto feedback = Receipts();
        feedback.packet_feedbacks.resize(41);
        for (size_t i = 0; i < 41; ++i)
        {
            auto& packet = feedback.packet_feedbacks[i];
            packet.sent_packet.send_time_ms = 1000 + i * 12;
            packet.receive_time_ms = 50000 + i * 12;
        }
        if (include_media)
        {
            for (int i = 0; i < 40; ++i)
            {
                auto packet = feedback.packet_feedbacks[i];
                packet.sent_packet.transport_sequence = 1000 + i;
                packet.sent_packet.send_time_ms += 6;
                packet.receive_time_ms += 6;
                packet.sent_packet.size_bytes = 100;
                packet.sent_packet.is_probe = false;
                feedback.packet_feedbacks.push_back(packet);
            }
        }
        controller.OnProbeEvent({ProbeEventType::Finished, plan, 1, 1500, 41 * 300});
        controller.OnFeedback(feedback, {}, {});
        auto result = controller.TakeResult();
        ASSERT_TRUE(result);
        EXPECT_EQ(result->outcome, ProbeOutcome::Succeeded);
        EXPECT_EQ(result->capacity_bps, include_media ? 218400U : 158400U);
    }
}

TEST(ProbeController, RttExtendsFeedbackDeadlineAndAbortRejectsLateReceipts)
{
    ProbeController controller;
    auto context = Context();
    context.rtt_ms = 1000;
    auto decision = controller.OnProcessInterval(context);
    ASSERT_TRUE(decision.plan);
    auto plan = *decision.plan;
    plan.cluster_id = 7;
    controller.OnProbeEvent({ProbeEventType::Started, plan, 1, 1000, 0});
    Finish(controller, plan);
    controller.OnTime(3999);
    EXPECT_FALSE(controller.TakeResult());
    controller.OnProbeEvent({ProbeEventType::Aborted, plan, 1, 4000, 0});
    ASSERT_EQ(controller.TakeResult()->outcome, ProbeOutcome::Aborted);
    controller.OnFeedback(Receipts(), {}, {});
    EXPECT_FALSE(controller.TakeResult());
}

TEST(ProbeLoop, SuccessfulFeedbackRaisesBudgetAndPersistsInRateController)
{
    NetworkControllerConfig config;
    config.bitrate = Context().constraints;
    GoogCcNetworkController controller(config);
    auto plan = *controller.GetProbeDecision(Context().request).plan;
    plan.cluster_id = 7;
    controller.OnProbeEvent({ProbeEventType::Started, plan, 1, 1000, 0});
    controller.OnProbeEvent({ProbeEventType::Finished, plan, 1, 1500, 62 * 300});
    EXPECT_FALSE(controller.GetNetworkState(1500).has_target_rate);
    auto update = controller.OnTransportPacketsFeedback({Receipts()});
    ASSERT_TRUE(controller.LastProbeResult());
    EXPECT_EQ(controller.LastProbeResult()->outcome, ProbeOutcome::Succeeded);
    EXPECT_EQ(update.target_rate.target_bitrate_bps, 237600U);
    EXPECT_EQ(update.target_rate.estimate.bandwidth_bps, 237600U);
    EXPECT_GT(update.pacer_config.pacing_bitrate_bps, 237600U);
    auto next = Receipts();
    next.feedback_time_ms = 1650;
    for (auto& packet : next.packet_feedbacks)
    {
        packet.sent_packet.transport_sequence += 100;
        packet.sent_packet.send_time_ms += 100;
        packet.receive_time_ms += 100;
        packet.sent_packet.is_probe = false;
    }
    update = controller.OnTransportPacketsFeedback({next});
    EXPECT_GE(update.target_rate.target_bitrate_bps, 237600U);
    controller.OnNetworkRouteChange({1700, config.bitrate});
    EXPECT_FALSE(controller.LastProbeResult());
    EXPECT_FALSE(controller.GetNetworkState(1700).has_target_rate);
}

TEST(ProbeLoop, RecoversAboveWeakLinkBudgetAfterProbeBackoff)
{
    constexpr uint32_t weak_capacity_bps = 350000;
    constexpr uint32_t recovered_capacity_bps = 1200000;
    constexpr uint64_t first_probe_ms = 1000;
    constexpr uint64_t feedback_delay_ms = 650;
    constexpr uint64_t recovery_ms = 3000;
    constexpr uint64_t retry_ms = first_probe_ms + feedback_delay_ms + 6000;
    constexpr uint64_t packet_bytes = 280;
    constexpr uint64_t packet_budget_bytes = 300;

    NetworkControllerConfig config;
    config.bitrate = {100000, weak_capacity_bps, recovered_capacity_bps};
    config.feedback_timeout_ms = 10000;
    GoogCcNetworkController controller(config);
    int64_t next_sequence = 0;
    const auto run_probe = [&](const ProbePlan& plan, uint64_t start_ms, uint32_t capacity_bps) {
        const uint64_t packet_count = plan.max_bytes / packet_budget_bytes;
        TransportFeedback feedback;
        feedback.feedback_time_ms = start_ms + feedback_delay_ms;
        for (uint64_t index = 0; index < packet_count; ++index)
        {
            const auto send_offset_ms = index * plan.duration_ms / packet_count;
            const auto link_offset_ms = index * packet_bytes * 8000 / capacity_bps;
            PacketFeedback packet;
            packet.sent_packet.transport_sequence = next_sequence++;
            packet.sent_packet.send_time_ms = start_ms + send_offset_ms;
            packet.sent_packet.size_bytes = packet_bytes;
            packet.sent_packet.is_probe = true;
            packet.sent_packet.probe_cluster_id = plan.cluster_id;
            packet.received = true;
            packet.receive_time_ms = start_ms + std::max(send_offset_ms, link_offset_ms);
            feedback.packet_feedbacks.push_back(packet);
        }
        controller.OnProbeEvent({ProbeEventType::Started, plan, 1, start_ms, 0});
        controller.OnProbeEvent({ProbeEventType::Finished, plan, 1,
            start_ms + plan.duration_ms, packet_count * packet_budget_bytes});
        return controller.OnTransportPacketsFeedback({std::move(feedback)});
    };

    ProbeRequest request{first_probe_ms, 1, 0, 400000};
    auto first = controller.GetProbeDecision(request).plan;
    ASSERT_TRUE(first);
    first->cluster_id = 1;
    const auto weak_update = run_probe(*first, first_probe_ms, weak_capacity_bps);
    ASSERT_TRUE(controller.LastProbeResult());
    EXPECT_EQ(controller.LastProbeResult()->outcome, ProbeOutcome::Congested);
    ASSERT_TRUE(weak_update.has_target_rate);
    EXPECT_LE(weak_update.target_rate.target_bitrate_bps, weak_capacity_bps);

    for (const uint64_t now_ms : {recovery_ms, retry_ms - 1})
    {
        controller.OnProcessInterval({now_ms});
        request.now_ms = now_ms;
        const auto decision = controller.GetProbeDecision(request);
        EXPECT_EQ(decision.reason, ProbeDecisionReason::CoolingDown);
        EXPECT_FALSE(decision.plan);
    }

    controller.OnProcessInterval({retry_ms});
    request.now_ms = retry_ms;
    auto retry = controller.GetProbeDecision(request).plan;
    ASSERT_TRUE(retry);
    retry->cluster_id = 2;
    const auto update = run_probe(*retry, retry_ms, recovered_capacity_bps);
    ASSERT_TRUE(controller.LastProbeResult());
    EXPECT_EQ(controller.LastProbeResult()->outcome, ProbeOutcome::Succeeded);
    ASSERT_TRUE(update.has_target_rate);
    EXPECT_GT(update.target_rate.target_bitrate_bps, weak_capacity_bps);
}

TEST(ProbeLoop, ComparesRecoveryProbeCapsOn700KbpsLink)
{
    constexpr uint32_t link_bps = 700000;
    constexpr uint32_t initial_target_bps = 500000;
    constexpr uint32_t audio_bps = 30000;
    constexpr uint32_t video_bps = 400000;
    constexpr uint64_t probe_start_ms = 1300;
    constexpr uint64_t microseconds_per_second = 1000000;
    constexpr uint64_t padding_budget_bytes = 300;
    constexpr uint64_t padding_rtp_bytes = 260;
    constexpr uint64_t audio_packet_bytes = 75;

    for (const uint32_t cap_bps : {0U, 680000U})
    {
        SCOPED_TRACE(cap_bps);
        DownlinkBandwidthAllocator allocator;
        const std::vector<DownlinkDemand> demands{
            {"audio", true, true, 128, audio_bps}, {"video", false, true, 128, video_bps}};
        const auto required = allocator.RequiredBudgetToResume(audio_bps, video_bps);
        ASSERT_EQ(required, 600000U);
        DownlinkBandwidthBudget budget;
        budget.estimate_valid = true;
        budget.target_bps = initial_target_bps;
        budget.measured_at_ms = 1000;
        allocator.Allocate(budget, demands, 1000);
        ASSERT_FALSE(allocator.Allocate(budget, demands, probe_start_ms)[1].allowed);

        NetworkControllerConfig config;
        config.bitrate = {100000, initial_target_bps, 2000000};
        if (cap_bps)
            config.probe_controller_factory = [cap_bps] { return std::make_unique<ProbeController>(cap_bps); };
        GoogCcNetworkController controller(config);
        auto plan = controller.GetProbeDecision({probe_start_ms, 1, audio_bps, video_bps, required}).plan;
        ASSERT_TRUE(plan);
        EXPECT_EQ(plan->pacing_bitrate_bps, cap_bps ? cap_bps : 750000U);
        EXPECT_EQ(plan->pacing_bitrate_bps, audio_bps + plan->bitrate_bps);
        plan->cluster_id = 7;

        struct SimulatedPacket
        {
            uint64_t send_offset_us;
            bool padding;
        };
        const uint64_t packet_count = plan->max_bytes / padding_budget_bytes;
        const uint64_t duration_us = uint64_t(plan->duration_ms) * 1000;
        std::vector<SimulatedPacket> packets;
        for (uint64_t index = 0; index < packet_count; ++index)
            packets.push_back({index * padding_budget_bytes * 8 * microseconds_per_second / plan->bitrate_bps, true});
        for (uint64_t offset_us = 0; offset_us < duration_us; offset_us += 20000)
            packets.push_back({offset_us, false});
        std::stable_sort(packets.begin(), packets.end(), [](const auto& left, const auto& right) {
            return left.send_offset_us < right.send_offset_us;
        });

        uint64_t link_free_us = 0;
        int64_t sequence = 0;
        TransportFeedback feedback;
        for (const auto& simulated : packets)
        {
            const uint64_t link_bytes = simulated.padding ? padding_budget_bytes : audio_packet_bytes;
            link_free_us = std::max(link_free_us, simulated.send_offset_us) +
                (link_bytes * 8 * microseconds_per_second + link_bps - 1) / link_bps;
            PacketFeedback packet;
            packet.sent_packet.transport_sequence = sequence++;
            packet.sent_packet.send_time_ms = probe_start_ms + simulated.send_offset_us / 1000;
            packet.sent_packet.size_bytes = simulated.padding ? padding_rtp_bytes : audio_packet_bytes;
            packet.sent_packet.is_probe = simulated.padding;
            packet.sent_packet.probe_cluster_id = simulated.padding ? plan->cluster_id : -1;
            packet.received = true;
            packet.receive_time_ms = probe_start_ms + link_free_us / 1000;
            feedback.packet_feedbacks.push_back(packet);
        }

        const uint64_t finish_ms = probe_start_ms + plan->duration_ms;
        feedback.feedback_time_ms = std::max(finish_ms, probe_start_ms + (link_free_us + 999) / 1000) + 50;
        controller.OnProbeEvent({ProbeEventType::Started, *plan, 1, probe_start_ms, 0});
        controller.OnProbeEvent({ProbeEventType::Finished, *plan, 1, finish_ms, packet_count * padding_budget_bytes});
        const auto update = controller.OnTransportPacketsFeedback({feedback});
        const auto result = controller.LastProbeResult();
        ASSERT_TRUE(result);
        ASSERT_TRUE(update.has_target_rate);
        ASSERT_EQ(result->outcome, cap_bps ? ProbeOutcome::Succeeded : ProbeOutcome::Congested);
        budget.estimate_valid = update.target_rate.estimate.bandwidth_bps != 0;
        budget.measured_at_ms = feedback.feedback_time_ms;
        budget.target_bps = update.target_rate.target_bitrate_bps;
        allocator.Allocate(budget, demands, feedback.feedback_time_ms);
        const auto allocations = allocator.Allocate(budget, demands, feedback.feedback_time_ms + 1000);
        const bool video_admitted = allocations[1].allowed;
        std::cout << "[PROBE_COMPARISON] planned_total_bps=" << plan->pacing_bitrate_bps
                  << " padding_rtp_bytes=" << packet_count * padding_rtp_bytes
                  << " outcome=" << (cap_bps ? "succeeded" : "congested")
                  << " measured_capacity_bps=" << result->capacity_bps
                  << " target_bps=" << budget.target_bps << " video_admitted=" << video_admitted << '\n';
        EXPECT_LT(budget.target_bps, *required);
        EXPECT_FALSE(video_admitted);
    }
}

TEST(ProbeLoop, DefaultFeedbackTimeoutClearsBackoffWhenTwccGoesSilent)
{
    constexpr uint64_t congested_feedback_ms = 1200;
    constexpr uint64_t feedback_expires_ms = congested_feedback_ms + 5000;
    constexpr uint64_t cooldown_ends_ms = congested_feedback_ms + 6000;

    for (const bool media_feedback_continues : {false, true})
    {
        SCOPED_TRACE(media_feedback_continues ? "Media TWCC continues" : "TWCC goes silent");
        NetworkControllerConfig config;
        config.bitrate = Context().constraints;
        GoogCcNetworkController controller(config);
        auto plan = controller.GetProbeDecision(Context().request).plan;
        ASSERT_TRUE(plan);
        plan->cluster_id = 7;
        controller.OnProbeEvent({ProbeEventType::Started, *plan, 1, 1000, 0});

        auto lost = Receipts();
        lost.feedback_time_ms = congested_feedback_ms;
        lost.packet_feedbacks.resize(10);
        for (auto& packet : lost.packet_feedbacks) packet.received = false;
        controller.OnTransportPacketsFeedback({std::move(lost)});
        ASSERT_TRUE(controller.LastProbeResult());
        ASSERT_EQ(controller.LastProbeResult()->outcome, ProbeOutcome::Congested);

        if (media_feedback_continues)
        {
            PacketFeedback audio;
            audio.sent_packet.transport_sequence = 10;
            audio.sent_packet.send_time_ms = 3950;
            audio.sent_packet.size_bytes = 160;
            audio.received = true;
            audio.receive_time_ms = 52950;
            TransportFeedback media_feedback;
            media_feedback.feedback_time_ms = 4000;
            media_feedback.packet_feedbacks.push_back(audio);
            controller.OnTransportPacketsFeedback({std::move(media_feedback)});
        }

        const auto decision_at = [&](uint64_t now_ms) {
            controller.OnProcessInterval({now_ms});
            return controller.GetProbeDecision(Context(now_ms).request);
        };
        EXPECT_EQ(decision_at(feedback_expires_ms - 1).reason, ProbeDecisionReason::CoolingDown);
        const auto at_timeout = decision_at(feedback_expires_ms);
        if (media_feedback_continues)
        {
            EXPECT_EQ(at_timeout.reason, ProbeDecisionReason::CoolingDown);
            EXPECT_EQ(decision_at(cooldown_ends_ms - 1).reason, ProbeDecisionReason::CoolingDown);
            const auto at_cooldown_end = decision_at(cooldown_ends_ms);
            ASSERT_TRUE(at_cooldown_end.plan);
            EXPECT_EQ(at_cooldown_end.plan->generation, plan->generation);
        }
        else
        {
            ASSERT_TRUE(at_timeout.plan);
            EXPECT_NE(at_timeout.plan->generation, plan->generation);
            EXPECT_FALSE(controller.LastProbeResult());
        }
    }
}

TEST(ProbeLoop, AlreadyReceivedFeedbackCanCompleteOnFinishedEvent)
{
    NetworkControllerConfig config;
    config.bitrate = Context().constraints;
    GoogCcNetworkController controller(config);
    auto plan = *controller.GetProbeDecision(Context().request).plan;
    plan.cluster_id = 7;
    controller.OnProbeEvent({ProbeEventType::Started, plan, 1, 1000, 0});
    auto feedback = Receipts();
    feedback.feedback_time_ms = 1499;
    controller.OnTransportPacketsFeedback({feedback});
    EXPECT_FALSE(controller.LastProbeResult());
    const auto update = controller.OnProbeEvent({ProbeEventType::Finished, plan, 1, 1500, 62 * 300});
    EXPECT_EQ(update.target_rate.target_bitrate_bps, 237600U);
}

TEST(ProbeLoop, CongestedFeedbackCancelsPacingBeforeExecutionDeadline)
{
    NetworkControllerConfig config;
    config.bitrate = Context().constraints;
    SendSideController controller(config);
    auto decision = controller.GetProbeDecision(Context().request);
    auto plan = controller.StartProbe(*decision.plan, 1000, 1);
    ASSERT_TRUE(plan);
    for (int i = 0; i < 10; ++i)
    {
        PacketSendInfo sent;
        sent.transport_sequence = i;
        sent.send_time_ms = 1000 + i * 20;
        sent.size_bytes = 264;
        sent.is_probe = true;
        sent.probe_cluster_id = plan->cluster_id;
        controller.OnPacketSent(sent);
    }
    // TWCC run-length chunk with ten lost statuses and no receive deltas.
    const uint8_t feedback[24]{0x8f, 205, 0, 5, 0, 0, 0, 0, 0, 0, 0, 0,
                               0, 0, 0, 10, 0, 0, 0, 0, 0, 10, 0, 0};
    ASSERT_TRUE(controller.OnRtcpPacket(feedback, sizeof(feedback), 1250));
    ASSERT_TRUE(controller.LastProbeResult());
    EXPECT_EQ(controller.LastProbeResult()->outcome, ProbeOutcome::Congested);
    EXPECT_FALSE(controller.IsProbeActive(plan->cluster_id, 1250));
    EXPECT_LT(controller.GetPacingRate(1250), 300000U);
}

TEST(ProbeLoop, PacingOverrideExpiresAndOldClustersCannotReviveIt)
{
    NetworkControllerConfig config;
    config.bitrate = Context().constraints;
    SendSideController controller(config);
    auto plan = *controller.GetProbeDecision(Context().request).plan;
    auto started = controller.StartProbe(plan, 1000, 1);
    ASSERT_TRUE(started);
    EXPECT_EQ(controller.GetPacingRate(1100), 300000U);
    EXPECT_TRUE(controller.IsProbeActive(started->cluster_id, 1499));
    EXPECT_FALSE(controller.IsProbeActive(started->cluster_id, 1500));
    EXPECT_EQ(controller.GetPacingRate(1500), 200000U);
    EXPECT_FALSE(controller.StartProbe(plan, 1200, 1));
    controller.OnProbeEvent({ProbeEventType::Aborted, *started, 1, 1300, 0});
    EXPECT_EQ(controller.GetPacingRate(1300), 200000U);
    controller.OnNetworkRouteChanged();
    EXPECT_FALSE(controller.StartProbe(plan, 1400, 1));
    EXPECT_FALSE(controller.IsProbeActive(started->cluster_id, 1400));
    controller.SetNetworkAvailable(false);
    EXPECT_EQ(controller.GetPacingRate(1400), 0U);
}
}
