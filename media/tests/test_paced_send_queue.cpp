#include "PacedSendQueue.h"
#include "SendSideController.h"
#include <gtest/gtest.h>

#include <atomic>
#include <future>
#include <map>
#include <thread>
#include <utility>

namespace
{
using Queue = media::transport::PacedSendQueue;
using Priority = Queue::Priority;
using Result = Queue::Result;
struct Harness
{
    uint64_t now = 0, next_task = 0;
    uint32_t rate = 800000;
    bool accepting = true;
    std::function<uint32_t()> rate_source;
    std::function<void(const Queue::Packet&)> on_consume;
    std::map<std::pair<uint64_t, uint64_t>, std::function<void()>> tasks;
    struct Sent { uint64_t at; Queue::Packet packet; };
    std::vector<Sent> sent;
    Queue queue{
        [this](uint32_t delay, auto task) {
            if (!accepting) return false;
            tasks.emplace(std::make_pair(now + delay, ++next_task), std::move(task)); return true;
        },
        [this](auto packet) {
            if (on_consume) on_consume(packet);
            sent.push_back({now, std::move(packet)});
        },
        [this] { return rate_source ? rate_source() : rate; }, [this] { return now; }};

    Result Send(Priority priority = Priority::Media, size_t size = 1200, uint8_t id = 1,
                std::function<bool()> valid = {}, std::function<void()> complete = {},
                std::optional<RtpQueueTag> media_tag = {})
    {
        std::vector<uint8_t> packet(size, id);
        return queue.Send(priority, packet.data(), packet.size(), std::move(valid), std::move(complete),
            {}, {}, std::move(media_tag));
    }
    void Advance(uint64_t end)
    {
        while (!tasks.empty() && tasks.begin()->first.first <= end)
        {
            auto task = tasks.extract(tasks.begin());
            now = std::max(now, task.key().first);
            task.mapped()();
        }
        now = end;
    }
};

TEST(MediaPacer, BurstIsCoalescedAndReleasedAtConfiguredRate)
{
    Harness h;
    for (int i = 0; i < 100; ++i) ASSERT_EQ(h.Send(), Result::Accepted);
    ASSERT_EQ(h.tasks.size(), 1U); // Not one owner task per packet.
    h.Advance(0);
    ASSERT_EQ(h.sent.size(), 1U);
    h.Advance(120);
    ASSERT_EQ(h.sent.size(), 11U);
    EXPECT_EQ(h.queue.GetStats().queued_packets, 89U);
    for (size_t i = 1; i < h.sent.size(); ++i) EXPECT_GE(h.sent[i].at - h.sent[i - 1].at, 12U);
}

TEST(MediaPacer, DiscardMediaFreesFullVideoLaneEvenWhenPacingIsZero)
{
    Harness h;
    h.rate = 0;
    auto video = std::make_shared<MediaQueueState>();
    auto other = std::make_shared<MediaQueueState>();
    const RtpQueueTag old{video, 0};
    int completed = 0;
    for (unsigned i = 0; i < 383; ++i)
        ASSERT_EQ(h.Send(Priority::Media, 100, 1, {}, [&] { ++completed; }, old), Result::Accepted);
    ASSERT_EQ(h.Send(Priority::Media, 100, 2, {}, {}, RtpQueueTag{other, 0}), Result::Accepted);
    EXPECT_EQ(h.Send(Priority::Media, 100, 1, {}, {}, old), Result::Full);
    ASSERT_EQ(h.Send(Priority::Audio, 100, 3), Result::Accepted);
    ASSERT_EQ(h.Send(Priority::Control, 20, 4), Result::Accepted);
    const std::vector<uint8_t> probe(60, 5);
    ASSERT_EQ(h.queue.Send(Priority::Probe, probe.data(), probe.size(), {}, {},
        RtpProbePacing{1, 1.0}), Result::Accepted);

    video->generation.store(1);
    EXPECT_EQ(h.Send(Priority::Media, 100, 1, {}, {}, old), Result::Stale);
    EXPECT_EQ(h.queue.DiscardMedia(video, 1), 383U);
    const auto stats = h.queue.GetStats();
    EXPECT_EQ(stats.queued_packets, 4U);
    EXPECT_EQ(stats.queued_bytes, 280U);
    EXPECT_EQ(stats.queued_rtp_bytes, 260U);
    EXPECT_FALSE(stats.estimated_drain_ms);
    EXPECT_EQ(h.tasks.size(), 1U); // Reuse the existing wakeup.
    ASSERT_EQ(h.Send(Priority::Media, 1200, 6, {}, {}, RtpQueueTag{video, 1}), Result::Accepted);
    EXPECT_EQ(completed, 0);

    h.Advance(20);
    ASSERT_EQ(h.sent.size(), 1U);
    EXPECT_EQ(h.sent[0].packet.priority, Priority::Control);
    h.rate = 800000;
    h.Advance(100);
    ASSERT_EQ(h.sent.size(), 5U);
    for (const auto& sent : h.sent) EXPECT_NE(sent.packet.bytes[0], 1);
    EXPECT_EQ(h.queue.GetStats().queued_bytes, 0U);
    EXPECT_EQ(h.queue.GetStats().queued_packets, 0U);
    EXPECT_EQ(completed, 0);
}

TEST(MediaPacer, DiscardMediaPreservesOtherOwnersAndCannotEraseANewerSwitch)
{
    Harness h;
    auto video = std::make_shared<MediaQueueState>();
    auto other = std::make_shared<MediaQueueState>();
    const RtpQueueTag old{video, 0};
    ASSERT_EQ(h.Send(Priority::Media, 100, 1, {}, {}, old), Result::Accepted);
    ASSERT_EQ(h.Send(Priority::Media, 100, 3, {}, {}, RtpQueueTag{other, 0}), Result::Accepted);
    ASSERT_EQ(h.Send(Priority::Media, 100, 2, {}, {}, old), Result::Accepted);
    ASSERT_EQ(h.Send(Priority::Media, 100, 4), Result::Accepted);
    ASSERT_EQ(h.Send(Priority::Media, 100, 5, {}, {}, old), Result::Accepted);
    ASSERT_EQ(h.Send(Priority::Media, 100, 6, {}, {}, RtpQueueTag{other, 0}), Result::Accepted);
    video->generation.store(1);
    ASSERT_EQ(h.Send(Priority::Media, 100, 7, {}, {}, RtpQueueTag{video, 1}), Result::Accepted);
    EXPECT_EQ(h.queue.DiscardMedia({}, 1), 0U);
    EXPECT_EQ(h.queue.DiscardMedia(video, 1), 3U);
    EXPECT_EQ(h.queue.GetStats().queued_packets, 4U);

    video->generation.store(2);
    ASSERT_EQ(h.Send(Priority::Media, 100, 8, {}, {}, RtpQueueTag{video, 2}), Result::Accepted);
    EXPECT_EQ(h.queue.DiscardMedia(video, 2), 1U);
    EXPECT_EQ(h.queue.DiscardMedia(video, 1), 0U); // A delayed cleanup must preserve generation 2.
    h.Advance(20);
    ASSERT_EQ(h.sent.size(), 4U);
    const std::vector<uint8_t> expected{3, 4, 6, 8};
    for (size_t i = 0; i < expected.size(); ++i) EXPECT_EQ(h.sent[i].packet.bytes[0], expected[i]);
    EXPECT_EQ(h.queue.GetStats().queued_packets, 0U);
}

TEST(MediaPacer, StaleOrInvalidTagsCannotConsumeCapacityOrComplete)
{
    Harness h;
    auto video = std::make_shared<MediaQueueState>();
    video->generation.store(1);
    int completed = 0;
    EXPECT_EQ(h.Send(Priority::Media, 100, 1, {}, [&] { ++completed; }, RtpQueueTag{video, 0}), Result::Stale);
    EXPECT_EQ(h.Send(Priority::Media, 100, 1, {}, [&] { ++completed; }, RtpQueueTag{}), Result::Stale);
    EXPECT_EQ(h.Send(Priority::Media, 100, 1, {}, [&] { ++completed; }, RtpQueueTag{video, 2}), Result::Stale);
    EXPECT_EQ(h.queue.GetStats().queued_packets, 0U);
    EXPECT_EQ(h.queue.GetStats().rejected_packets, 3U);
    EXPECT_TRUE(h.tasks.empty());
    ASSERT_EQ(h.Send(Priority::Media, 100, 2, {}, [&] { ++completed; }, RtpQueueTag{video, 1}), Result::Accepted);
    video->generation.store(2);
    h.Advance(0); // Cancellation also works for a tagged packet without a validity callback.
    EXPECT_TRUE(h.sent.empty());
    EXPECT_EQ(h.queue.GetStats().queued_bytes, 0U);
    EXPECT_EQ(completed, 0);
    h.queue.Close();
    EXPECT_EQ(h.queue.DiscardMedia(video, 2), 0U);
}

TEST(MediaPacer, DiscardDuringConsumeDoesNotReleaseTheActivePacketTwice)
{
    Harness h;
    auto video = std::make_shared<MediaQueueState>();
    auto other = std::make_shared<MediaQueueState>();
    h.on_consume = [&](const Queue::Packet& packet) {
        if (packet.bytes[0] != 1) return;
        EXPECT_EQ(h.queue.GetStats().queued_packets, 3U);
        video->generation.store(1);
        EXPECT_EQ(h.queue.DiscardMedia(video, 1), 1U);
        const auto during = h.queue.GetStats();
        EXPECT_EQ(during.queued_packets, 2U); // Active packet + the other subscription.
        EXPECT_EQ(during.queued_bytes, 200U);
        EXPECT_EQ(during.queued_rtp_bytes, 100U);
    };
    ASSERT_EQ(h.Send(Priority::Media, 100, 1, {}, {}, RtpQueueTag{video, 0}), Result::Accepted);
    ASSERT_EQ(h.Send(Priority::Media, 100, 2, {}, {}, RtpQueueTag{video, 0}), Result::Accepted);
    ASSERT_EQ(h.Send(Priority::Media, 100, 3, {}, {}, RtpQueueTag{other, 0}), Result::Accepted);
    h.Advance(0);
    ASSERT_EQ(h.sent.size(), 1U);
    EXPECT_EQ(h.queue.GetStats().queued_packets, 1U);
    EXPECT_EQ(h.queue.GetStats().queued_bytes, 100U);
    h.Advance(10);
    ASSERT_EQ(h.sent.size(), 2U);
    EXPECT_EQ(h.sent.back().packet.bytes[0], 3);
    EXPECT_EQ(h.queue.GetStats().queued_bytes, 0U);
}

TEST(MediaPacer, DiscardMediaPreservesExistingPacingDebt)
{
    Harness h;
    auto video = std::make_shared<MediaQueueState>();
    ASSERT_EQ(h.Send(Priority::Media, 1200, 1, {}, {}, RtpQueueTag{video, 0}), Result::Accepted);
    h.Advance(0);
    ASSERT_EQ(h.Send(Priority::Media, 100, 2, {}, {}, RtpQueueTag{video, 0}), Result::Accepted);
    ASSERT_EQ(h.Send(Priority::Media, 100, 3), Result::Accepted);
    video->generation.store(1);
    EXPECT_EQ(h.queue.DiscardMedia(video, 1), 1U);
    h.Advance(11);
    EXPECT_EQ(h.sent.size(), 1U);
    h.Advance(12);
    ASSERT_EQ(h.sent.size(), 2U);
    EXPECT_EQ(h.sent.back().packet.bytes[0], 3);
}

TEST(MediaPacer, ConcurrentOldGenerationAdmissionCannotSurviveCleanup)
{
    Harness h;
    h.rate = 0;
    auto video = std::make_shared<MediaQueueState>();
    const RtpQueueTag old{video, 0};
    ASSERT_EQ(h.Send(Priority::Media, 100, 1, {}, {}, old), Result::Accepted);
    std::promise<void> start;
    auto gate = start.get_future().share();
    std::atomic<unsigned> unexpected{0};
    std::vector<std::thread> producers;
    for (unsigned i = 0; i < 4; ++i)
        producers.emplace_back([&] {
            gate.wait();
            for (unsigned j = 0; j < 128; ++j)
            {
                const auto result = h.Send(Priority::Media, 100, 1, {}, {}, old);
                if (result != Result::Accepted && result != Result::Stale && result != Result::Full) ++unexpected;
            }
        });
    start.set_value();
    video->generation.store(1);
    h.queue.DiscardMedia(video, 1);
    for (auto& producer : producers) producer.join();
    EXPECT_EQ(unexpected.load(), 0U);
    EXPECT_EQ(h.queue.DiscardMedia(video, 1), 0U);
    EXPECT_EQ(h.queue.GetStats().queued_packets, 0U);
    EXPECT_EQ(h.queue.GetStats().queued_bytes, 0U);
    EXPECT_EQ(h.tasks.size(), 1U);
    h.Advance(0);
    EXPECT_TRUE(h.sent.empty());
}

TEST(MediaPacer, ProbeControllerRateReachesPacedPacketsAndAutomaticallyExpires)
{
    media::NetworkControllerConfig config;
    config.bitrate = {100000, 200000, 2000000};
    media::SendSideController controller(config);
    Harness h;
    h.rate_source = [&] { return controller.GetPacingRate(h.now); };
    auto decision = controller.GetProbeDecision({0, 1, 0, 400000});
    ASSERT_TRUE(decision.plan);
    const auto plan = controller.StartProbe(*decision.plan, 0, 1);
    ASSERT_TRUE(plan);
    for (int i = 0; i < 100; ++i) ASSERT_EQ(h.Send(Priority::Media, 264), Result::Accepted);
    h.Advance(100);
    EXPECT_EQ(h.queue.GetStats().pacing_bitrate_bps, 300000U);
    EXPECT_GE(h.sent.size(), 14U); // At 200 kbit/s only ten packets would have left.
    EXPECT_LE(h.sent.size(), 16U);
    h.Advance(500);
    EXPECT_EQ(h.queue.GetStats().pacing_bitrate_bps, 200000U);
    EXPECT_FALSE(controller.IsProbeActive(plan->cluster_id, h.now));
}

TEST(MediaPacer, ProbePacketsStaySpacedAfterLateWakeupAndYieldToMedia)
{
    Harness h;
    const std::vector<uint8_t> padding(264, 7);
    for (int i = 0; i < 4; ++i)
        ASSERT_EQ(h.queue.Send(Priority::Probe, padding.data(), padding.size(), {}, {}, RtpProbePacing{1, 5.0}),
                  Result::Accepted);
    h.Advance(0);
    ASSERT_EQ(h.sent.size(), 1U);
    ASSERT_EQ(h.Send(Priority::Audio, 100), Result::Accepted);
    ASSERT_EQ(h.Send(Priority::Media, 100), Result::Accepted);
    h.now = 20;
    h.Advance(20);
    ASSERT_EQ(h.sent.size(), 4U);
    EXPECT_EQ(h.sent[1].packet.priority, Priority::Audio);
    EXPECT_EQ(h.sent[2].packet.priority, Priority::Media);
    EXPECT_EQ(h.sent[3].packet.priority, Priority::Probe);
    h.Advance(24);
    ASSERT_EQ(h.sent.size(), 4U);
    h.Advance(30);
    ASSERT_EQ(h.sent.size(), 6U);
    EXPECT_EQ(h.sent[4].at, 25U);
    EXPECT_EQ(h.sent[5].at, 30U);
}

TEST(MediaPacer, VideoCannotConsumeReservedAudioAndControlCapacity)
{
    Harness h;
    unsigned accepted = 0;
    while (h.Send() == Result::Accepted) ++accepted;
    EXPECT_EQ(accepted, 163U);
    for (int i = 0; i < 96; ++i) ASSERT_EQ(h.Send(Priority::Audio, 100), Result::Accepted);
    EXPECT_EQ(h.Send(Priority::Audio, 100), Result::Full);
    EXPECT_EQ(h.Send(Priority::Control, 100), Result::Accepted);
    EXPECT_EQ(h.tasks.size(), 1U);
    EXPECT_EQ(h.queue.GetStats().queued_packets, accepted + 97U);
    EXPECT_EQ(h.queue.GetStats().rejected_packets, 2U);
    h.Advance(0);
    ASSERT_EQ(h.sent.size(), 2U);
    EXPECT_EQ(h.sent[0].packet.priority, Priority::Control);
    EXPECT_EQ(h.sent[1].packet.priority, Priority::Audio);
}

TEST(MediaPacer, BlockedOwnerDoesNotCatchUpWithAnUnlimitedBurst)
{
    Harness h;
    for (int i = 0; i < 100; ++i) ASSERT_EQ(h.Send(), Result::Accepted);
    h.Advance(0);
    h.now = 1000; // Owner stalled; its timer could not run.
    h.Advance(1000);
    EXPECT_EQ(h.sent.size(), 3U); // Two packets maximum on the resumed pump.
    EXPECT_EQ(h.queue.GetStats().queued_packets, 97U);
}

TEST(MediaPacer, NewRateAppliesToFutureCreditAndZeroPausesOnlyRtp)
{
    Harness h;
    for (int i = 0; i < 10; ++i) ASSERT_EQ(h.Send(), Result::Accepted);
    h.Advance(10);
    h.rate = 80000;
    h.Advance(12);
    ASSERT_EQ(h.sent.size(), 2U);
    h.Advance(131);
    EXPECT_EQ(h.sent.size(), 2U);
    h.Advance(132);
    EXPECT_EQ(h.sent.size(), 3U);
    h.rate = 0;
    ASSERT_EQ(h.Send(Priority::Control, 20), Result::Accepted);
    h.Advance(300);
    ASSERT_EQ(h.sent.size(), 4U);
    EXPECT_EQ(h.sent.back().packet.priority, Priority::Control);
    h.rate = 800000;
    h.Advance(330);
    EXPECT_GT(h.sent.size(), 4U);
}

TEST(MediaPacer, ResetReusesWakeupAndCloseCancelsQueuedPackets)
{
    Harness h;
    int completed = 0;
    ASSERT_EQ(h.Send(Priority::Media, 1200, 1, {}, [&] { ++completed; }), Result::Accepted);
    h.queue.Reset();
    ASSERT_EQ(h.Send(Priority::Media, 1200, 2), Result::Accepted);
    EXPECT_EQ(h.tasks.size(), 1U);
    h.Advance(0);
    ASSERT_EQ(h.sent.size(), 1U);
    EXPECT_EQ(h.sent.front().packet.bytes[0], 2);
    ASSERT_EQ(h.Send(Priority::Media, 1200, 3, {}, [&] { ++completed; }), Result::Accepted);
    h.queue.Close();
    h.Advance(100);
    EXPECT_EQ(h.sent.size(), 1U);
    EXPECT_EQ(completed, 0);
    EXPECT_EQ(h.queue.GetStats().queued_bytes, 0U);
    EXPECT_EQ(h.Send(), Result::Closed);
}

TEST(MediaPacer, EnqueueDoesNotReportSocketCompletionAndValidityIsRechecked)
{
    Harness h;
    bool valid = true;
    int completed = 0;
    ASSERT_EQ(h.Send(Priority::Audio, 100, 1, [&] { return valid; }, [&] { ++completed; }), Result::Accepted);
    valid = false;
    h.Advance(0);
    EXPECT_TRUE(h.sent.empty());
    EXPECT_EQ(completed, 0);
    valid = true;
    ASSERT_EQ(h.Send(Priority::Audio, 100, 2, [&] { return valid; }, [&] { ++completed; }), Result::Accepted);
    h.Advance(10);
    ASSERT_EQ(h.sent.size(), 1U);
    EXPECT_EQ(completed, 0);
    h.sent.front().packet.on_sent(); // Only the socket completion calls this.
    EXPECT_EQ(completed, 1);
}

TEST(MediaPacer, ConcurrentProducersHaveBoundedMemoryAndOneWakeup)
{
    Harness h;
    std::vector<std::thread> producers;
    for (int i = 0; i < 8; ++i)
        producers.emplace_back([&] { for (int j = 0; j < 128; ++j) h.Send(Priority::Media, 100); });
    for (auto& thread : producers) thread.join();
    EXPECT_EQ(h.queue.GetStats().queued_packets, 384U);
    EXPECT_EQ(h.queue.GetStats().queued_bytes, 38400U);
    EXPECT_EQ(h.queue.GetStats().rejected_packets, 1024U - 384);
    EXPECT_EQ(h.tasks.size(), 1U);
}

TEST(MediaPacer, SchedulerRejectionReleasesQueuedMemoryAndStopsAdmission)
{
    Harness h;
    h.accepting = false;
    EXPECT_EQ(h.Send(), Result::Closed);
    EXPECT_EQ(h.queue.GetStats().queued_bytes, 0U);
    EXPECT_EQ(h.Send(), Result::Closed);
}

TEST(MediaPacer, DrainEstimateCountsOnlyQueuedRtpAndUsesCurrentRate)
{
    Harness h;
    ASSERT_EQ(h.Send(Priority::Control, 100), Result::Accepted);
    ASSERT_EQ(h.Send(Priority::Audio, 100), Result::Accepted);
    ASSERT_EQ(h.Send(Priority::Media, 1201), Result::Accepted);
    h.now = 7; // 队列尚未执行发送，与预计排空时间分别计量。
    auto stats = h.queue.GetStats();
    EXPECT_EQ(stats.queued_bytes, 1401U);
    EXPECT_EQ(stats.queued_rtp_bytes, 1301U);
    EXPECT_EQ(stats.oldest_wait_ms, 7U);
    EXPECT_EQ(stats.pacing_bitrate_bps, 800000U);
    ASSERT_TRUE(stats.estimated_drain_ms);
    EXPECT_EQ(*stats.estimated_drain_ms, 14U); // ceil(1301 * 8 / 800 kbps)。

    h.rate = 400000;
    stats = h.queue.GetStats();
    EXPECT_EQ(stats.queued_rtp_bytes, 1301U);
    ASSERT_TRUE(stats.estimated_drain_ms);
    EXPECT_EQ(*stats.estimated_drain_ms, 27U);
}

TEST(MediaPacer, PausedRtpHasNoDrainEstimateUntilQueueIsEmpty)
{
    Harness h;
    h.rate = 0;
    EXPECT_EQ(h.queue.GetStats().estimated_drain_ms, 0U);
    ASSERT_EQ(h.Send(Priority::Control, 100), Result::Accepted);
    EXPECT_EQ(h.queue.GetStats().estimated_drain_ms, 0U);
    ASSERT_EQ(h.Send(), Result::Accepted);
    EXPECT_FALSE(h.queue.GetStats().estimated_drain_ms);
    h.Advance(10); // 控制包照常发送，RTP 保持暂停。
    EXPECT_EQ(h.sent.size(), 1U);
    EXPECT_EQ(h.queue.GetStats().queued_rtp_bytes, 1200U);
    EXPECT_FALSE(h.queue.GetStats().estimated_drain_ms);
    h.queue.Reset();
    EXPECT_EQ(h.queue.GetStats().queued_rtp_bytes, 0U);
    EXPECT_EQ(h.queue.GetStats().estimated_drain_ms, 0U);
}

TEST(MediaPacer, PacketInConsumeCallbackIsChargedButNoLongerWaiting)
{
    std::function<void()> pump;
    Queue::Stats during_consume;
    Queue queue{
        [&](uint32_t, auto task) { pump = std::move(task); return true; },
        [&](auto) { during_consume = queue.GetStats(); },
        [] { return 800000U; }, [] { return 0U; }};
    const uint8_t packet[100]{};
    ASSERT_EQ(queue.Send(Priority::Media, packet, sizeof(packet)), Result::Accepted);
    ASSERT_TRUE(pump);
    pump();
    EXPECT_EQ(during_consume.queued_bytes, 100U);
    EXPECT_EQ(during_consume.queued_packets, 1U);
    EXPECT_EQ(during_consume.queued_rtp_bytes, 0U);
    EXPECT_EQ(during_consume.estimated_drain_ms, 0U);
    EXPECT_EQ(queue.GetStats().queued_bytes, 0U);
}
}
