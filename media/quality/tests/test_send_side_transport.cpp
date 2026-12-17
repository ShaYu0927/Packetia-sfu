#include <gtest/gtest.h>
#include "MediaTransportBase.h"
#include "SendSideController.h"
#include "RtpSenderTrack.h"
#include "RtpTransportCcExtension.h"
#include "utils.h"
#include <thread>

namespace
{
TEST(SendSideTransport, LateSendCompletionCannotRecordOnNewPath)
{
    media::SendSideController controller;
    media::PacketSendInfo packet;
    packet.transport_sequence = 1;
    packet.send_time_ms = 1000;
    packet.size_bytes = 1000;
    const auto old_epoch = controller.PathEpoch();
    EXPECT_TRUE(controller.OnPacketSentForPath(packet, old_epoch));
    controller.OnNetworkRouteChanged();
    EXPECT_FALSE(controller.OnPacketSentForPath(packet, old_epoch));
    EXPECT_TRUE(controller.OnPacketSentForPath(packet, controller.PathEpoch()));
    controller.SetNetworkAvailable(false);
    EXPECT_FALSE(controller.OnPacketSentForPath(packet, controller.PathEpoch()));
}

class FeedbackTransport final : public media::transport::MediaTransportBase
{
public:
    explicit FeedbackTransport(uint64_t id = 1) : MediaTransportBase(id)
    { SetState(MediaTransportState::Connected); }
    MediaTransportProtocol Protocol() const noexcept override
    { return MediaTransportProtocol::Udp; }
    SendResult Send(MediaPacketType, const uint8_t* data, size_t size, bool) override
    {
        if (result == SendResult::Ok) packets.emplace_back(data, data + size);
        return result;
    }
    void Close() override { SetState(MediaTransportState::Closed); }
    void Reconnect() { SetState(MediaTransportState::Connected); }
    void Feedback(const std::vector<uint8_t>& packet, uint64_t at_ms = 2000)
    { PublishPacket(MediaPacketType::Rtcp, packet.data(), packet.size(), at_ms); }
    SendResult result = SendResult::Ok;
    std::vector<std::vector<uint8_t>> packets;
};

rtsp::RtpSenderTrackConfig TrackConfig(uint32_t ssrc, uint8_t extension_id = 3)
{
    rtsp::RtpSenderTrackConfig config;
    config.local_ssrc = ssrc;
    config.transport_cc_extension_id = extension_id;
    return config;
}

std::vector<uint8_t> Rtp(uint16_t seq = 100)
{
    std::vector<uint8_t> packet(112, 0);
    packet[0] = 0x80;
    packet[1] = 96;
    utils::Utils::WriteUint16BE(packet.data() + 2, seq);
    utils::Utils::WriteUint32BE(packet.data() + 8, 1234);
    return packet;
}

uint16_t TransportSequence(const std::vector<uint8_t>& packet)
{
    uint16_t sequence = 0;
    EXPECT_TRUE(rtsp::RtpTransportCcExtension::Read(packet.data(), packet.size(), 3, &sequence));
    return sequence;
}

// Small-delta TWCC with one-bit status vectors. media_ssrc deliberately zero:
// transport feedback belongs to the connection, not a particular audio/video SSRC.
std::vector<uint8_t> Twcc(uint16_t base, const std::vector<bool>& received,
                          uint8_t reference_ticks = 1, uint8_t first_delta = 40)
{
    std::vector<uint8_t> packet(20, 0);
    packet[0] = 0x8f;
    packet[1] = 205;
    utils::Utils::WriteUint16BE(packet.data() + 12, base);
    utils::Utils::WriteUint16BE(packet.data() + 14, static_cast<uint16_t>(received.size()));
    packet[18] = reference_ticks;
    for (size_t offset = 0; offset < received.size(); offset += 14)
    {
        uint16_t chunk = 0x8000;
        for (size_t i = 0; i < 14 && offset + i < received.size(); ++i)
            if (received[offset + i]) chunk |= static_cast<uint16_t>(1U << (13 - i));
        packet.push_back(static_cast<uint8_t>(chunk >> 8));
        packet.push_back(static_cast<uint8_t>(chunk));
    }
    bool first_received = true;
    for (bool got : received)
    {
        if (!got) continue;
        packet.push_back(first_received ? first_delta : 40);
        first_received = false;
    }
    while (packet.size() % 4) packet.push_back(0);
    utils::Utils::WriteUint16BE(packet.data() + 2, static_cast<uint16_t>(packet.size() / 4 - 1));
    return packet;
}

std::vector<uint8_t> Rr(uint32_t ssrc, uint8_t lost = 64)
{
    std::vector<uint8_t> packet(32, 0);
    packet[0] = 0x81;
    packet[1] = 201;
    packet[3] = 7;
    utils::Utils::WriteUint32BE(packet.data() + 8, ssrc);
    packet[12] = lost;
    utils::Utils::WriteUint32BE(packet.data() + 20, 9000);
    return packet;
}
}

TEST(SendSideTransportTest, SamplesACompleteVideoFrameAcrossTwccReports)
{
    media::SendSideController controller;
    for (uint16_t sequence = 99; sequence <= 102; ++sequence)
    {
        media::PacketSendInfo packet;
        packet.ssrc = 42;
        packet.rtp_sequence = sequence;
        packet.transport_sequence = sequence;
        packet.size_bytes = 1200;
        packet.video_frame_timestamp = sequence == 99 ? 9000 : 12000;
        packet.video_frame_end = sequence == 99 || sequence == 102;
        packet.send_time_ms = 900 + sequence;
        packet.send_time_us = packet.send_time_ms * 1000;
        controller.OnPacketSent(packet);
    }

    const auto first_report = Twcc(100, {true, false, true});
    ASSERT_TRUE(controller.OnRtcpPacket(first_report.data(), first_report.size(), 1030));
    EXPECT_FALSE(controller.GetDiagnostics(1030).frame_bandwidth_bps);

    const auto late_report = Twcc(101, {true}, 1, 60);
    ASSERT_TRUE(controller.OnRtcpPacket(late_report.data(), late_report.size(), 1040));
    const auto diagnostics = controller.GetDiagnostics(1040);
    ASSERT_TRUE(diagnostics.frame_bandwidth_bps && diagnostics.frame_bandwidth_sample);
    EXPECT_DOUBLE_EQ(*diagnostics.frame_bandwidth_bps, 2'880'000.0);
    const auto& frame = *diagnostics.frame_bandwidth_sample;
    EXPECT_EQ(frame.ssrc, 42u);
    EXPECT_EQ(frame.rtp_timestamp, 12000u);
    EXPECT_EQ(frame.size_bytes, 3600u);
    EXPECT_EQ(frame.first_send_us, 1'000'000);
    EXPECT_EQ(frame.last_receive_us, 84'000);
    EXPECT_EQ(frame.min_one_way_delay_us, -926'000);
    EXPECT_EQ(frame.duration_us, 10'000);

    controller.OnNetworkRouteChanged();
    EXPECT_FALSE(controller.GetDiagnostics(1041).frame_bandwidth_bps);
    EXPECT_FALSE(controller.GetDiagnostics(1041).frame_bandwidth_sample);
}

TEST(SendSideTransportTest, KeepsEachCompletedRecoveryFrameForQos)
{
    media::SendSideController controller;
    for (uint16_t sequence = 100; sequence <= 104; ++sequence)
    {
        media::PacketSendInfo packet;
        packet.ssrc = 42;
        packet.rtp_sequence = sequence;
        packet.transport_sequence = sequence;
        packet.size_bytes = 1200;
        packet.video_frame_timestamp = sequence < 102 ? 9000 : sequence < 104 ? 12000 : 15000;
        packet.video_frame_end = sequence == 101 || sequence >= 103;
        packet.trace_video_recovery_start = sequence == 100;
        packet.send_time_ms = sequence == 104 ? 2000 : 900 + sequence;
        packet.send_time_us = packet.send_time_ms * 1000;
        controller.OnPacketSent(packet);
    }

    const auto report = Twcc(100, {true, true, true, true, true});
    ASSERT_TRUE(controller.OnRtcpPacket(report.data(), report.size(), 2100));
    std::vector<media::FrameBandwidthSample> frames;
    controller.GetQosDiagnostics(2100, frames);
    ASSERT_EQ(frames.size(), 2U);
    EXPECT_TRUE(frames[0].recovery_keyframe);
    EXPECT_EQ(frames[0].recovery_started_ms, 1000U);
    EXPECT_EQ(frames[0].rtp_timestamp, 9000U);
    EXPECT_EQ(frames[0].packet_count, 2U);
    EXPECT_EQ(frames[0].last_send_us - frames[0].first_send_us, 1000);
    EXPECT_EQ(frames[0].last_receive_us - frames[0].first_receive_us, 10000);
    EXPECT_FALSE(frames[1].recovery_keyframe);
    EXPECT_EQ(frames[1].rtp_timestamp, 12000U);
    controller.GetQosDiagnostics(2120, frames);
    EXPECT_TRUE(frames.empty());
}

TEST(SendSideTransportTest, ActualSendAndWireFeedbackShareOneControllerAcrossTracks)
{
    auto transport = std::make_shared<FeedbackTransport>();
    auto controller = transport->GetSendSideController();
    rtsp::RtpSenderTrack audio(TrackConfig(11), transport);
    rtsp::RtpSenderTrack video(TrackConfig(22), transport);
    const auto packet = Rtp();
    ASSERT_TRUE(audio.InputRtpPacket(packet.data(), packet.size()));
    ASSERT_TRUE(video.InputRtpPacket(packet.data(), packet.size()));
    ASSERT_EQ(transport->packets.size(), 2U);
    EXPECT_EQ(TransportSequence(transport->packets[0]), 0);
    EXPECT_EQ(TransportSequence(transport->packets[1]), 1);
    int updates = 0;
    controller->SetUpdateCallback([&](const media::NetworkControlUpdate& update) {
        ++updates;
        EXPECT_TRUE(update.has_target_rate);
        EXPECT_TRUE(update.has_pacer_config);
        // A reentrant state query verifies the callback runs outside the lock.
        EXPECT_EQ(controller->GetNetworkState().target_rate.target_bitrate_bps,
                  update.target_rate.target_bitrate_bps);
    });
    const auto feedback = Twcc(0, {true, false});
    transport->Feedback(feedback);
    EXPECT_EQ(updates, 1);
    EXPECT_DOUBLE_EQ(controller->GetNetworkState().target_rate.estimate.loss_rate, 0.0);
    const auto initial_target = controller->GetBandwidthBudget().target_bps;
    transport->Feedback(feedback, 2050);
    EXPECT_EQ(updates, 1);
    EXPECT_TRUE(controller->ProcessIntervalAndGetBudget(2099));
    EXPECT_FALSE(controller->ProcessIntervalAndGetBudget(2100));
    EXPECT_EQ(updates, 2);
    EXPECT_DOUBLE_EQ(controller->GetNetworkState().target_rate.estimate.loss_rate, 0.5);
    EXPECT_LT(controller->GetBandwidthBudget().target_bps, initial_target);
    EXPECT_EQ(controller->GetBandwidthBudget().measured_at_ms, 2000U);
    auto other = std::make_shared<FeedbackTransport>(2);
    other->Feedback(feedback);
    EXPECT_FALSE(other->GetSendSideController()->GetNetworkState().HasUpdates());
    EXPECT_NE(controller, other->GetSendSideController());
}

TEST(SendSideTransportTest, FailedSendIsExcludedAndRetransmissionGetsNewSequence)
{
    auto transport = std::make_shared<FeedbackTransport>();
    rtsp::RtpSenderTrack track(TrackConfig(11), transport);
    auto controller = transport->GetSendSideController();
    auto packet = Rtp();
    transport->result = SendResult::Failed;
    EXPECT_FALSE(track.InputRtpPacket(packet.data(), packet.size()));
    transport->Feedback(Twcc(0, {true}));
    EXPECT_FALSE(controller->GetNetworkState().HasUpdates());
    transport->result = SendResult::Ok;
    ASSERT_TRUE(track.InputRtpPacket(packet.data(), packet.size()));
    track.OnRtcpNack({100});
    ASSERT_EQ(transport->packets.size(), 2U);
    EXPECT_EQ(TransportSequence(transport->packets[0]), 1);
    EXPECT_EQ(TransportSequence(transport->packets[1]), 2);
    transport->Feedback(Twcc(0, {false, true, true}));
    EXPECT_TRUE(controller->GetNetworkState().HasUpdates());
    EXPECT_DOUBLE_EQ(controller->GetNetworkState().target_rate.estimate.loss_rate, 0.0);
}

TEST(SendSideTransportTest, SequenceWrapAndPartialFeedbackMatchExtendedHistory)
{
    auto transport = std::make_shared<FeedbackTransport>();
    auto controller = transport->GetSendSideController();
    controller->SequenceAllocator()->Reset(65535);
    rtsp::RtpSenderTrack track(TrackConfig(11), transport);
    for (uint16_t seq : {100, 101, 102})
    {
        const auto packet = Rtp(seq);
        ASSERT_TRUE(track.InputRtpPacket(packet.data(), packet.size()));
    }
    int updates = 0;
    controller->SetUpdateCallback([&](const auto&) { ++updates; });
    transport->Feedback(Twcc(65535, {true, true}));
    EXPECT_EQ(updates, 1);
    transport->Feedback(Twcc(0, {true, false}));
    EXPECT_EQ(updates, 1);
    controller->OnProcessInterval(2100);
    EXPECT_EQ(updates, 2);
    EXPECT_DOUBLE_EQ(controller->GetNetworkState().target_rate.estimate.loss_rate, 1.0);
}

TEST(SendSideTransportTest, CloseClearsStateAndOldFeedbackCannotResumeSending)
{
    auto transport = std::make_shared<FeedbackTransport>();
    auto controller = transport->GetSendSideController();
    rtsp::RtpSenderTrack track(TrackConfig(11), transport);
    const auto packet = Rtp();
    ASSERT_TRUE(track.InputRtpPacket(packet.data(), packet.size()));
    transport->Feedback(Twcc(0, {true}));
    ASSERT_TRUE(controller->GetNetworkState().HasUpdates());
    int clears = 0;
    controller->SetUpdateCallback([&](const auto& update) {
        if (!update.HasUpdates()) ++clears;
    });
    transport->Close();
    EXPECT_EQ(clears, 1);
    EXPECT_FALSE(controller->GetNetworkState().HasUpdates());
    EXPECT_FALSE(track.InputRtpPacket(packet.data(), packet.size()));
    transport->Reconnect();
    transport->Feedback(Twcc(0, {true}));
    EXPECT_FALSE(controller->GetNetworkState().HasUpdates());
    ASSERT_TRUE(track.InputRtpPacket(packet.data(), packet.size()));
    EXPECT_EQ(TransportSequence(transport->packets.back()), 1);
    transport->Feedback(Twcc(1, {true}));
    EXPECT_TRUE(controller->GetNetworkState().HasUpdates());
}

TEST(SendSideTransportTest, RouteChangeClearsFeedbackButPreservesSequenceAndSenderRegistration)
{
    auto transport = std::make_shared<FeedbackTransport>();
    auto controller = transport->GetSendSideController();
    rtsp::RtpSenderTrack track(TrackConfig(11), transport);
    const auto packet = Rtp();
    ASSERT_TRUE(track.InputRtpPacket(packet.data(), packet.size()));
    transport->Feedback(Twcc(0, {true}));
    ASSERT_TRUE(controller->GetNetworkState().HasUpdates());
    ASSERT_TRUE(track.InputRtpPacket(packet.data(), packet.size())); // Old unacked packet 1.
    int clears = 0;
    controller->SetUpdateCallback([&](const auto& update) {
        if (!update.HasUpdates()) ++clears;
        // Callback must run outside the controller lock.
        controller->GetNetworkState();
    });
    controller->OnNetworkRouteChanged();
    EXPECT_EQ(clears, 1);
    EXPECT_FALSE(controller->GetNetworkState().HasUpdates());
    EXPECT_EQ(controller->SequenceAllocator()->PeekNextExtendedSequence(), 2);
    transport->Feedback(Twcc(1, {true}));
    EXPECT_FALSE(controller->GetNetworkState().HasUpdates());
    // Sender clock registration survived; stale TWCC no longer blocks RR fallback.
    transport->Feedback(Rr(11), 2010);
    EXPECT_TRUE(controller->GetNetworkState().HasUpdates());
    EXPECT_DOUBLE_EQ(controller->GetNetworkState().target_rate.estimate.loss_rate, 0.25);
    ASSERT_TRUE(track.InputRtpPacket(packet.data(), packet.size()));
    EXPECT_EQ(TransportSequence(transport->packets.back()), 2);
    transport->Feedback(Twcc(2, {true}), 2020);
    EXPECT_DOUBLE_EQ(controller->GetNetworkState().target_rate.estimate.loss_rate, 0.0);
}

TEST(SendSideTransportTest, UnnegotiatedTwccUsesReceiverReportsForRegisteredSendersOnly)
{
    auto transport = std::make_shared<FeedbackTransport>();
    auto controller = transport->GetSendSideController();
    {
        rtsp::RtpSenderTrack track(TrackConfig(11, 0), transport);
        const auto packet = Rtp();
        ASSERT_TRUE(track.InputRtpPacket(packet.data(), packet.size()));
        EXPECT_EQ(transport->packets.back()[0] & 0x10, 0);
        EXPECT_EQ(controller->SequenceAllocator()->PeekNextExtendedSequence(), 0);
        transport->Feedback(Twcc(0, {true}));
        transport->Feedback(Rr(99));
        EXPECT_FALSE(controller->GetNetworkState().HasUpdates());
        transport->Feedback(Rr(11));
        const auto state = controller->GetNetworkState();
        EXPECT_TRUE(state.HasUpdates());
        EXPECT_DOUBLE_EQ(state.target_rate.estimate.loss_rate, 0.25);
        EXPECT_EQ(state.target_rate.estimate.jitter_ms, 100);
    }
    int updates = 0;
    controller->SetUpdateCallback([&](const auto&) { ++updates; });
    transport->Feedback(Rr(11));
    EXPECT_EQ(updates, 0);
}

TEST(SendSideTransportTest, InvalidCompoundDoesNotConsumeTheValidFeedbackPrefix)
{
    auto transport = std::make_shared<FeedbackTransport>();
    rtsp::RtpSenderTrack track(TrackConfig(11), transport);
    const auto packet = Rtp();
    ASSERT_TRUE(track.InputRtpPacket(packet.data(), packet.size()));
    auto feedback = Twcc(0, {true});
    auto invalid = feedback;
    invalid.push_back(0);
    transport->Feedback(invalid);
    EXPECT_FALSE(transport->GetSendSideController()->GetNetworkState().HasUpdates());
    transport->Feedback(feedback);
    EXPECT_TRUE(transport->GetSendSideController()->GetNetworkState().HasUpdates());
}

TEST(SendSideTransportTest, RttSupplementPreservesTwccRateAndTransportLoss)
{
    auto transport = std::make_shared<FeedbackTransport>();
    rtsp::RtpSenderTrack track(TrackConfig(11), transport);
    const auto packet = Rtp();
    ASSERT_TRUE(track.InputRtpPacket(packet.data(), packet.size()));
    transport->Feedback(Twcc(0, {true}));
    auto controller = transport->GetSendSideController();
    const auto before = controller->GetNetworkState();
    media::WeakNetFeedback rr;
    rr.now_ms = 2100;
    rr.rtt_ms = 180;
    rr.loss_rate = 0.5;
    controller->OnReceiverFeedback(rr);
    const auto after = controller->GetNetworkState();
    EXPECT_EQ(after.target_rate.target_bitrate_bps, before.target_rate.target_bitrate_bps);
    EXPECT_EQ(after.target_rate.estimate.rtt_ms, 180);
    EXPECT_DOUBLE_EQ(after.target_rate.estimate.loss_rate, 0.0);
}

TEST(SendSideTransportTest, ReceiverFeedbackWithoutTwccUpdatesLossWithoutRtt)
{
    media::SendSideController controller;
    media::WeakNetFeedback rr;
    rr.now_ms = 2100;
    rr.loss_rate = 0.25;
    controller.OnReceiverFeedback(rr);
    const auto state = controller.GetNetworkState();
    ASSERT_TRUE(state.HasUpdates());
    EXPECT_DOUBLE_EQ(state.target_rate.estimate.loss_rate, 0.25);
}

TEST(SendSideTransportTest, ReceiverFeedbackFallsBackAtTwccTimeout)
{
    media::SendSideController controller;
    media::PacketSendInfo packet;
    packet.transport_sequence = 0;
    packet.send_time_ms = 1000;
    packet.size_bytes = 1200;
    controller.OnPacketSent(packet);
    const auto twcc = Twcc(0, {true});
    ASSERT_TRUE(controller.OnRtcpPacket(twcc.data(), twcc.size(), 2000));
    ASSERT_TRUE(controller.GetNetworkState().HasUpdates());

    media::WeakNetFeedback rr;
    rr.loss_rate = 0.5;
    rr.now_ms = 2999;
    controller.OnReceiverFeedback(rr);
    EXPECT_DOUBLE_EQ(controller.GetNetworkState().target_rate.estimate.loss_rate, 0.0);

    rr.now_ms = 3000;
    controller.OnReceiverFeedback(rr);
    EXPECT_DOUBLE_EQ(controller.GetNetworkState().target_rate.estimate.loss_rate, 0.5);
}

TEST(SendSideTransportTest, PeriodicTimeoutNotifiesOnceAndRetainsRecentSendsAndSenderIdentity)
{
    media::SendSideController controller;
    controller.RegisterSender(11, 90000);
    auto send = [&](uint64_t at) {
        media::PacketSendInfo packet;
        packet.transport_sequence = controller.SequenceAllocator()->Allocate().extended_sequence;
        packet.send_time_ms = at;
        packet.size_bytes = 1200;
        controller.OnPacketSent(packet);
    };
    send(1000); // TWCC sequence 0, acknowledged below.
    auto twcc = Twcc(0, {true});
    ASSERT_TRUE(controller.OnRtcpPacket(twcc.data(), twcc.size(), 2000));
    send(1500); // Sequence 1: must expire before its late feedback arrives.
    send(6900); // Sequence 2: still useful when feedback recovers.
    const auto epoch = controller.GetBandwidthBudget().path_epoch;
    int clears = 0, updates = 0, notifications = 0;
    controller.SetUpdateCallback([&](const auto& update) {
        ++updates;
        if (!update.HasUpdates()) ++clears;
        controller.GetNetworkState(); // Callback is outside the controller lock.
    });
    controller.AddBudgetObserver([&] {
        ++notifications;
        controller.GetBandwidthBudget();
    });
    const auto before_timeout = controller.ProcessIntervalAndGetBudget(6999);
    ASSERT_TRUE(before_timeout);
    EXPECT_EQ(before_timeout->measured_at_ms, 2000U);
    EXPECT_EQ(updates, 0);
    EXPECT_FALSE(controller.ProcessIntervalAndGetBudget(7000));
    const auto after_timeout = controller.ProcessIntervalAndGetBudget(7001);
    ASSERT_TRUE(after_timeout);
    EXPECT_FALSE(after_timeout->estimate_valid);
    EXPECT_EQ(after_timeout->measured_at_ms, 0U);
    EXPECT_EQ(clears, 1);
    EXPECT_EQ(notifications, 1);
    EXPECT_FALSE(controller.GetNetworkState().HasUpdates());
    EXPECT_TRUE(after_timeout->network_available);
    EXPECT_EQ(after_timeout->path_epoch, epoch);
    EXPECT_EQ(controller.SequenceAllocator()->PeekNextExtendedSequence(), 3);

    twcc = Twcc(1, {true});
    ASSERT_TRUE(controller.OnRtcpPacket(twcc.data(), twcc.size(), 7002));
    EXPECT_EQ(updates, 1);
    EXPECT_FALSE(controller.GetNetworkState().HasUpdates());
    twcc = Twcc(2, {true});
    ASSERT_TRUE(controller.OnRtcpPacket(twcc.data(), twcc.size(), 7010));
    EXPECT_EQ(updates, 2);
    EXPECT_EQ(notifications, 2);
    ASSERT_TRUE(controller.GetNetworkState().HasUpdates());
    EXPECT_EQ(controller.GetNetworkState().target_rate.estimate.bandwidth_bps, 0U);
    const auto rr = Rr(11);
    ASSERT_TRUE(controller.OnRtcpPacket(rr.data(), rr.size(), 8020));
    EXPECT_DOUBLE_EQ(controller.GetNetworkState().target_rate.estimate.loss_rate, 0.25);
}

TEST(SendSideTransportTest, LateUnmatchedFeedbackCannotRenewStateOrResurrectExpiredSends)
{
    media::SendSideController controller;
    media::PacketSendInfo packet;
    packet.transport_sequence = 0;
    packet.send_time_ms = 1000;
    packet.size_bytes = 1200;
    controller.OnPacketSent(packet);
    const auto first = Twcc(0, {true});
    ASSERT_TRUE(controller.OnRtcpPacket(first.data(), first.size(), 2000));
    packet.transport_sequence = 1;
    packet.send_time_ms = 2100;
    controller.OnPacketSent(packet);
    int clears = 0;
    controller.SetUpdateCallback([&](const auto& update) { if (!update.HasUpdates()) ++clears; });
    // Duplicate TWCC and unknown SSRCs are not valid liveness samples.
    ASSERT_TRUE(controller.OnRtcpPacket(first.data(), first.size(), 5999));
    const auto unknown = Rr(99);
    ASSERT_TRUE(controller.OnRtcpPacket(unknown.data(), unknown.size(), 6999));
    EXPECT_EQ(clears, 0);
    // No timer call: the receive path must expire state before matching history.
    const auto late = Twcc(1, {true});
    ASSERT_TRUE(controller.OnRtcpPacket(late.data(), late.size(), 8000));
    EXPECT_EQ(clears, 1);
    EXPECT_FALSE(controller.GetNetworkState().HasUpdates());
    controller.OnProcessInterval(9000);
    EXPECT_EQ(clears, 1);
}

TEST(SendSideTransportTest, ConcurrentAudioVideoHistoryAcceptsTransportWideFeedback)
{
    media::SendSideController controller;
    auto send = [&] {
        for (int i = 0; i < 100; ++i)
        {
            media::PacketSendInfo packet;
            packet.transport_sequence = controller.SequenceAllocator()->Allocate().extended_sequence;
            packet.send_time_ms = 1000 + packet.transport_sequence * 10;
            packet.size_bytes = 1200;
            controller.OnPacketSent(packet);
        }
    };
    std::thread audio(send);
    std::thread video(send);
    audio.join();
    video.join();
    EXPECT_EQ(controller.SequenceAllocator()->PeekNextExtendedSequence(), 200);
    const auto feedback = Twcc(0, std::vector<bool>(200, true));
    EXPECT_TRUE(controller.OnRtcpPacket(feedback.data(), feedback.size(), 3100));
    EXPECT_TRUE(controller.GetNetworkState().HasUpdates());
    EXPECT_DOUBLE_EQ(controller.GetNetworkState().target_rate.estimate.loss_rate, 0.0);
}

TEST(SendSideTransportDiagnostics, ReportsMatchedLostAndRepeatedTwccWithoutDoubleCounting)
{
    media::SendSideController controller;
    for (int i = 0; i < 2; ++i)
    {
        media::PacketSendInfo packet;
        packet.transport_sequence = i; packet.send_time_ms = 1000 + i * 10; packet.size_bytes = 1200;
        controller.OnPacketSent(packet);
    }
    const auto feedback = Twcc(0, {true, false});
    ASSERT_TRUE(controller.OnRtcpPacket(feedback.data(), feedback.size(), 1100));
    ASSERT_TRUE(controller.OnRtcpPacket(feedback.data(), feedback.size(), 1200));
    const auto diagnostic = controller.GetDiagnostics(1200);
    EXPECT_EQ(diagnostic.twcc_reports_total, 2U);
    EXPECT_EQ(diagnostic.matched_feedback_packets_total, 2U);
    EXPECT_EQ(diagnostic.received_feedback_packets_total, 1U);
    EXPECT_EQ(diagnostic.unmatched_twcc_packets_total, 2U);
    EXPECT_EQ(diagnostic.confirmed_media_received_packets_total, 1U);
    EXPECT_EQ(diagnostic.confirmed_media_lost_packets_total, 1U);
    EXPECT_EQ(diagnostic.controller.twcc_time_ms, 1100U);
    EXPECT_STREQ(diagnostic.controller.feedback_source, "twcc");
    EXPECT_DOUBLE_EQ(diagnostic.controller.loss_rate.value_or(-1), 0.5);
}

TEST(SendSideTransportDiagnostics, LateMediaReceiptSharesOriginalLossWindow)
{
    media::SendSideController controller;
    for (int sequence = 0; sequence < 3; ++sequence)
    {
        media::PacketSendInfo packet;
        packet.transport_sequence = sequence;
        packet.send_time_ms = 1000 + sequence * 10;
        packet.size_bytes = 1200;
        controller.OnPacketSent(packet);
    }

    const auto first = Twcc(0, {true, false, false});
    const auto correction = Twcc(1, {true, false}, 2);
    ASSERT_TRUE(controller.OnRtcpPacket(first.data(), first.size(), 1100));
    ASSERT_TRUE(controller.OnRtcpPacket(correction.data(), correction.size(), 1199));
    EXPECT_DOUBLE_EQ(controller.GetDiagnostics(1199).controller.loss_rate.value_or(-1), 0.0);

    controller.OnProcessInterval(1200);
    controller.OnProcessInterval(1300);
    const auto diagnostic = controller.GetDiagnostics(1300);
    EXPECT_EQ(diagnostic.matched_feedback_packets_total, 3U);
    EXPECT_EQ(diagnostic.received_feedback_packets_total, 2U);
    EXPECT_EQ(diagnostic.confirmed_media_received_packets_total, 2U);
    EXPECT_EQ(diagnostic.confirmed_media_lost_packets_total, 1U);
    EXPECT_EQ(diagnostic.controller.twcc_time_ms, 1199U);
    EXPECT_DOUBLE_EQ(diagnostic.controller.loss_rate.value_or(-1), 1.0 / 3.0);
}

TEST(SendSideTransportDiagnostics, FullyRepairedWindowAndRouteChangeLeaveNoPendingLoss)
{
    media::SendSideController controller;
    media::PacketSendInfo packet;
    packet.transport_sequence = 0;
    packet.send_time_ms = 1000;
    packet.size_bytes = 1200;
    controller.OnPacketSent(packet);

    const auto missing = Twcc(0, {false});
    const auto received = Twcc(0, {true});
    ASSERT_TRUE(controller.OnRtcpPacket(missing.data(), missing.size(), 1100));
    EXPECT_FALSE(controller.GetNetworkState().HasUpdates());
    ASSERT_TRUE(controller.OnRtcpPacket(received.data(), received.size(), 1199));
    controller.OnProcessInterval(1200);
    EXPECT_DOUBLE_EQ(controller.GetDiagnostics(1200).controller.loss_rate.value_or(-1), 0.0);

    packet.transport_sequence = 1;
    packet.send_time_ms = 1210;
    controller.OnPacketSent(packet);
    const auto next_missing = Twcc(1, {false});
    ASSERT_TRUE(controller.OnRtcpPacket(next_missing.data(), next_missing.size(), 1230));
    controller.OnNetworkRouteChanged();
    controller.OnProcessInterval(1330);
    const auto diagnostic = controller.GetDiagnostics(1330);
    EXPECT_FALSE(diagnostic.controller.feedback_valid);
    EXPECT_EQ(diagnostic.confirmed_media_lost_packets_total, 0U);
    EXPECT_EQ(diagnostic.matched_feedback_packets_total, 1U);
}

TEST(SendSideTransportDiagnostics, LateProbeReceiptRepairsClusterWithoutAddingAnotherBweSample)
{
    media::SendSideController controller;
    const auto epoch = controller.PathEpoch();
    media::ProbePlan requested{200000, 140, 13 * 300};
    requested.generation = controller.GetBandwidthBudget().probe_generation;
    const auto plan = controller.StartProbe(requested, 1000, epoch);
    ASSERT_TRUE(plan);

    for (int i = 0; i < 13; ++i)
    {
        media::PacketSendInfo packet;
        packet.transport_sequence = i;
        packet.send_time_ms = 1000 + i * 10;
        packet.size_bytes = 264;
        packet.is_probe = true;
        packet.probe_cluster_id = plan->cluster_id;
        ASSERT_TRUE(controller.OnPacketSentForPath(packet, epoch));
    }

    int updates = 0;
    controller.SetUpdateCallback([&](const auto&) { ++updates; });
    const auto send_feedback = [&](uint16_t base, const std::vector<bool>& received, uint64_t at_ms) {
        const auto feedback = Twcc(base, received);
        ASSERT_TRUE(controller.OnRtcpPacket(feedback.data(), feedback.size(), at_ms));
    };
    send_feedback(0, {false}, 1060);
    send_feedback(0, {false}, 1070);
    auto diagnostics = controller.GetDiagnostics(1070);
    EXPECT_EQ(updates, 1);
    EXPECT_EQ(diagnostics.matched_feedback_packets_total, 1U);
    EXPECT_EQ(diagnostics.unmatched_twcc_packets_total, 0U);
    EXPECT_EQ(diagnostics.controller.twcc_time_ms, 1060U);

    send_feedback(0, {true}, 1080);
    diagnostics = controller.GetDiagnostics(1080);
    EXPECT_EQ(updates, 1);
    EXPECT_EQ(diagnostics.matched_feedback_packets_total, 1U);
    EXPECT_EQ(diagnostics.received_feedback_packets_total, 1U);
    EXPECT_EQ(diagnostics.confirmed_media_received_packets_total, 0U);
    EXPECT_EQ(diagnostics.corrected_probe_packets_total, 1U);
    EXPECT_EQ(diagnostics.controller.twcc_time_ms, 1060U);
    EXPECT_DOUBLE_EQ(diagnostics.controller.loss_rate.value_or(-1), 0.0);
    send_feedback(0, {true}, 1090);
    EXPECT_EQ(controller.GetDiagnostics(1090).unmatched_twcc_packets_total, 1U);

    send_feedback(1, std::vector<bool>(12, true), 1140);
    controller.OnProbeEvent({media::ProbeEventType::Finished, *plan, epoch, 1140, 13 * 300});
    const auto result = controller.LastProbeResult();
    ASSERT_TRUE(result);
    EXPECT_EQ(result->outcome, media::ProbeOutcome::Succeeded);
    EXPECT_EQ(result->evidence.lost, 0U);
}

TEST(SendSideTransportDiagnostics, CorrectedProbeLossDoesNotBlockAValidEstimate)
{
    media::NetworkControllerConfig config;
    config.bitrate = {80000, 100000, 2000000};
    media::SendSideController controller(config);
    const auto epoch = controller.PathEpoch();
    media::ProbePlan requested{200000, 300, 22 * 300};
    requested.generation = controller.GetBandwidthBudget().probe_generation;
    const auto plan = controller.StartProbe(requested, 1000, epoch);
    ASSERT_TRUE(plan);

    for (int i = 0; i < 22; ++i)
    {
        media::PacketSendInfo packet;
        packet.transport_sequence = i;
        packet.send_time_ms = 1000 + i * 10;
        packet.size_bytes = 264;
        packet.is_probe = true;
        packet.probe_cluster_id = plan->cluster_id;
        ASSERT_TRUE(controller.OnPacketSentForPath(packet, epoch));
    }

    const auto initial_feedback = Twcc(0, std::vector<bool>(21, true));
    ASSERT_TRUE(controller.OnRtcpPacket(initial_feedback.data(), initial_feedback.size(), 1250));
    // The last Padding packet is reported missing in a separate TWCC report.
    const auto missing_feedback = Twcc(21, {false});
    ASSERT_TRUE(controller.OnRtcpPacket(missing_feedback.data(), missing_feedback.size(), 1260));
    controller.OnProbeEvent({media::ProbeEventType::Finished, *plan, epoch, 1300, 22 * 300});
    ASSERT_FALSE(controller.LastProbeResult());
    const auto previous_budget = controller.GetBandwidthBudget();

    // First report starts at 74 ms. The late last packet arrived 210 ms later.
    const auto correction = Twcc(21, {true}, 4, 112);
    ASSERT_TRUE(controller.OnRtcpPacket(correction.data(), correction.size(), 1310));
    const auto result = controller.LastProbeResult();
    ASSERT_TRUE(result);
    EXPECT_EQ(result->outcome, media::ProbeOutcome::Succeeded);
    EXPECT_EQ(result->evidence.receive_span_ms, 210U);
    const auto budget = controller.GetBandwidthBudget();
    EXPECT_TRUE(budget.estimate_valid);
    EXPECT_GT(budget.target_bps, previous_budget.target_bps);
    EXPECT_EQ(budget.measured_at_ms, 1260U);
    const auto diagnostics = controller.GetDiagnostics(1310);
    EXPECT_EQ(diagnostics.controller.twcc_time_ms, 1260U);
    EXPECT_DOUBLE_EQ(diagnostics.controller.loss_rate.value_or(-1), 0.0);
}

TEST(SendSideTransportDiagnostics, RrOnlySenderCountsActualCompletionsWithoutInventingTwcc)
{
    auto transport = std::make_shared<FeedbackTransport>();
    auto controller = transport->GetSendSideController();
    rtsp::RtpSenderTrack sender(TrackConfig(22, 0), transport);
    const auto packet = Rtp();
    ASSERT_TRUE(sender.InputRtpPacket(packet.data(), packet.size()));
    EXPECT_EQ(controller->GetDiagnostics(1000).sent_packets_total, 1U);
    EXPECT_EQ(controller->GetDiagnostics(1000).sent_rtp_bytes_total, transport->packets.front().size());
    EXPECT_EQ(controller->SequenceAllocator()->PeekNextExtendedSequence(), 0);
    const auto feedback = Twcc(0, {true});
    ASSERT_TRUE(controller->OnRtcpPacket(feedback.data(), feedback.size(), 1100));
    EXPECT_EQ(controller->GetDiagnostics(1100).matched_feedback_packets_total, 0U);
    EXPECT_FALSE(controller->GetDiagnostics(1100).controller.feedback_valid);
}
