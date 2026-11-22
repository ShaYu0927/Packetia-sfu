#include <gtest/gtest.h>
#include "bwe/PacketGroupObserver.h"

namespace {
using namespace media;

PacketFeedback Packet(int64_t seq, uint64_t sent, uint64_t received, bool arrived = true)
{
    PacketFeedback p;
    p.sent_packet.transport_sequence = seq;
    p.sent_packet.send_time_ms = sent;
    p.sent_packet.size_bytes = 1200;
    p.received = arrived;
    p.receive_time_ms = received;
    return p;
}

TEST(WifiBurst, MergesCompressedArrivalsAcrossFeedback)
{
    PacketGroupObserver observer;
    TransportFeedback f;
    f.packet_feedbacks = {Packet(0, 100, 200), Packet(1, 120, 201)};
    EXPECT_TRUE(observer.OnFeedback(f, {}).completed_groups.empty());
    f.packet_feedbacks = {Packet(2, 140, 202)};
    EXPECT_TRUE(observer.OnFeedback(f, {}).completed_groups.empty());
    f.packet_feedbacks = {Packet(3, 160, 220)};
    const auto result = observer.OnFeedback(f, {});
    ASSERT_EQ(result.completed_groups.size(), 1U);
    EXPECT_EQ(result.completed_groups[0].received_packets, 3U);
    EXPECT_EQ(result.completed_groups[0].last_received_send_time_ms, 140U);
    EXPECT_EQ(result.completed_groups[0].last_receive_time_ms, 202U);
}

TEST(WifiBurst, NormalReorderedLostAndBoundaryPacketsAreNotBurstEvidence)
{
    for (const auto& next : {Packet(1, 120, 220), Packet(1, 120, 199),
                              Packet(1, 120, 201, false), Packet(1, 120, 205)})
    {
        PacketGroupObserver observer;
        TransportFeedback f;
        f.packet_feedbacks = {Packet(0, 100, 200), next};
        const auto result = observer.OnFeedback(f, {});
        ASSERT_EQ(result.completed_groups.size(), 1U);
        EXPECT_EQ(result.completed_groups[0].received_packets, 1U);
    }
}

TEST(WifiBurst, ResetClearsPendingBurst)
{
    PacketGroupObserver observer;
    TransportFeedback f;
    f.packet_feedbacks = {Packet(0, 100, 200)};
    observer.OnFeedback(f, {});
    observer.Reset();
    f.packet_feedbacks = {Packet(0, 120, 201), Packet(1, 140, 221)};
    const auto result = observer.OnFeedback(f, {});
    ASSERT_EQ(result.completed_groups.size(), 1U);
    EXPECT_EQ(result.completed_groups[0].first_send_time_ms, 120U);
}
}
