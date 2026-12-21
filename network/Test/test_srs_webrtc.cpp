// Scenario source: ossrs/srs v7.0-r0, trunk/src/utest/srs_utest_workflow_rtc_conn.cpp
// WorkflowRtcPlay*WithAnyCodec and WorkflowRtcPlayHevcStreamByAvcOnlyPlayer (#4738).
// Test Packetia's session boundary with explicit capabilities, independent of room policy.
#include "WebRtcSessionFixture.h"
#include "Sdp.h"
#include "SdpCodec.h"

#include <gtest/gtest.h>
#include <algorithm>

namespace
{
using namespace webrtc_test;
using Codecs = std::vector<RtpCodecParameters>;

WebRtcMediaDescription Video(Codecs codecs, MediaDirection direction, uint32_t ssrc = 0)
{
    WebRtcMediaDescription media;
    media.mid = "camera";
    media.media = "video";
    media.port = 9;
    media.proto = "UDP/TLS/RTP/SAVPF";
    media.direction = direction;
    media.rtcpMux = true;
    sdp::Sdp::SetCodecs(media, std::move(codecs));
    if (ssrc) media.ssrcs.push_back({ssrc, {{"cname", "camera"}}});
    return media;
}

WebRtcSessionDescription Remote(WebRtcMediaDescription media)
{
    auto offer = Offer();
    offer.bundle.mids = {media.mid};
    offer.medias = {std::move(media)};
    return offer;
}

WebRtcSessionOptions Local(WebRtcMediaDescription media)
{
    auto options = Options();
    options.singleCodecPerMedia = true;
    options.medias = {std::move(media)};
    return options;
}

std::vector<uint8_t> Packet(uint8_t pt, uint32_t ssrc)
{
    return {0x80, pt, 0, 1, 0, 0, 0, 1, uint8_t(ssrc >> 24), uint8_t(ssrc >> 16),
            uint8_t(ssrc >> 8), uint8_t(ssrc), 0x01};
}

Codecs PlayerCodecs()
{
    return {sdp::SdpCodec::H264(107), sdp::SdpCodec::H265(112), {45, "AV1", 90000, 0, "", {}}};
}

class SrsWebRtcPlay : public testing::TestWithParam<RtpCodecParameters> {};

INSTANTIATE_TEST_SUITE_P(Video, SrsWebRtcPlay, testing::ValuesIn(PlayerCodecs()),
    [](const testing::TestParamInfo<RtpCodecParameters>& info) { return info.param.encodingName; });

TEST_P(SrsWebRtcPlay, WithoutFixedSourceHonorsOfferOrder)
{
    auto offered = PlayerCodecs();
    const auto preferred = std::find_if(offered.begin(), offered.end(), [&](const auto& codec) {
        return codec.encodingName == GetParam().encodingName;
    });
    ASSERT_NE(preferred, offered.end());
    std::iter_swap(offered.begin(), preferred);
    Fixture player(Local(Video(PlayerCodecs(), MediaDirection::SendOnly)));
    player.Start(Remote(Video(offered, MediaDirection::RecvOnly)));
    const auto& answer = player.session->LocalDescription();
    ASSERT_EQ(answer.medias.size(), 1u);
    ASSERT_EQ(answer.medias.front().codecs.size(), 1u);
    EXPECT_EQ(answer.medias.front().codecs.front().encodingName, GetParam().encodingName);
    EXPECT_EQ(answer.medias.front().codecs.front().payloadType, GetParam().payloadType);
}

TEST_P(SrsWebRtcPlay, PublishedCodecConstrainsPlaybackWithIndependentPayloadAndSsrc)
{
    constexpr uint32_t upstream = 0x12345678, downstream = 0x56781234;
    auto source = GetParam();
    source.payloadType = 99;
    Fixture publisher(Local(Video(PlayerCodecs(), MediaDirection::RecvOnly)));
    publisher.Start(Remote(Video({source}, MediaDirection::SendOnly, upstream)));
    publisher.Handshake();
    const auto& published = publisher.session->LocalDescription();
    ASSERT_EQ(published.medias.size(), 1u);
    const auto& codecs = published.medias.front().codecs;
    ASSERT_EQ(codecs.size(), 1u);
    ASSERT_EQ(codecs.front().payloadType, 99);
    ASSERT_EQ(codecs.front().encodingName, source.encodingName);
    publisher.Deliver(Packet(GetParam().payloadType, upstream), publisher.peer);
    EXPECT_TRUE(publisher.sink->packets.empty());
    publisher.Deliver(Packet(99, upstream), publisher.peer);
    ASSERT_EQ(publisher.sink->packets.size(), 1u);

    Fixture player(Local(Video(codecs, MediaDirection::SendOnly, downstream)));
    player.Start(Remote(Video(PlayerCodecs(), MediaDirection::RecvOnly)));
    player.Handshake();
    const auto& answer = player.session->LocalDescription();
    ASSERT_EQ(answer.medias.size(), 1u);
    const auto& track = answer.medias.front();
    EXPECT_EQ(track.direction, MediaDirection::SendOnly);
    ASSERT_EQ(track.codecs.size(), 1u);
    EXPECT_EQ(track.codecs.front().encodingName, source.encodingName);
    EXPECT_EQ(track.codecs.front().payloadType, GetParam().payloadType);
    ASSERT_EQ(track.ssrcs.size(), 1u);
    EXPECT_EQ(track.ssrcs.front().ssrc, downstream);
    EXPECT_FALSE(player.session->SendRtp(Packet(99, downstream)));
    const auto expected = Packet(GetParam().payloadType, downstream);
    ASSERT_TRUE(player.session->SendRtp(expected));
    ASSERT_GE(player.udp->last.size(), expected.size());
    EXPECT_TRUE(std::equal(expected.begin(), expected.end(), player.udp->last.begin()));
}

TEST_P(SrsWebRtcPlay, IncompatiblePlayerCanRetryAfterRollback)
{
    Fixture player(Local(Video({GetParam()}, MediaDirection::SendOnly, 1234)));
    for (const auto& other : PlayerCodecs())
    {
        if (other.encodingName == GetParam().encodingName) continue;
        SCOPED_TRACE(other.encodingName);
        ASSERT_TRUE(player.session->ApplyRemoteOffer(Remote(Video({other}, MediaDirection::RecvOnly))));
        WebRtcSessionDescription answer;
        EXPECT_FALSE(player.session->CreateLocalAnswer(answer));
        EXPECT_TRUE(answer.medias.empty());
        EXPECT_TRUE(player.session->LocalDescription().medias.empty());
        player.session->RollbackNegotiation();
    }
    player.Start(Remote(Video({GetParam()}, MediaDirection::RecvOnly)));
    ASSERT_EQ(player.session->LocalDescription().medias.size(), 1u);
}

// SRS WorkflowRtcManuallyVerifyForPublisherWithVP9 / WithG711Pcmu / WithAV1.
struct PublishCase
{
    RtpCodecParameters audio;
    RtpCodecParameters video;
};

class SrsWebRtcPublish : public testing::TestWithParam<PublishCase> {};

INSTANTIATE_TEST_SUITE_P(Bundle, SrsWebRtcPublish, testing::Values(
    PublishCase{sdp::SdpCodec::Opus(111), {98, "VP9", 90000, 0, "", {}}},
    PublishCase{{0, "PCMU", 8000, 1, "", {}}, sdp::SdpCodec::H264(96)},
    PublishCase{sdp::SdpCodec::Opus(111), {45, "AV1", 90000, 0, "", {}}}),
    [](const testing::TestParamInfo<PublishCase>& info) {
        return info.param.audio.encodingName + "_" + info.param.video.encodingName;
    });

TEST_P(SrsWebRtcPublish, AcceptsNegotiatedPacketsAndRejectsCrossedTracks)
{
    constexpr uint32_t mic = 1001, camera = 2002;
    const auto& codecs = GetParam();
    auto offer = Offer();
    offer.medias.front().direction = MediaDirection::SendOnly;
    offer.medias.front().ssrcs.push_back({mic, {{"cname", "mic"}}});
    sdp::Sdp::SetCodecs(offer.medias.front(), {codecs.audio});
    offer.bundle.mids.push_back("camera");
    offer.medias.push_back(Video({codecs.video}, MediaDirection::SendOnly, camera));

    auto options = Options();
    options.singleCodecPerMedia = true;
    options.medias.front().direction = MediaDirection::RecvOnly;
    sdp::Sdp::SetCodecs(options.medias.front(), {codecs.audio});
    options.medias.push_back(Video({codecs.video}, MediaDirection::RecvOnly));
    Fixture publisher(options);
    publisher.Start(offer);
    publisher.Handshake();
    const auto& answer = publisher.session->LocalDescription();
    ASSERT_EQ(answer.bundle.mids, offer.bundle.mids);
    ASSERT_EQ(answer.medias.size(), 2u);
    for (size_t i = 0; i < answer.medias.size(); ++i)
    {
        const auto& track = answer.medias[i];
        ASSERT_EQ(track.direction, MediaDirection::RecvOnly);
        ASSERT_EQ(track.codecs.size(), 1u);
        EXPECT_EQ(track.codecs.front().encodingName, offer.medias[i].codecs.front().encodingName);
        EXPECT_EQ(track.codecs.front().payloadType, offer.medias[i].codecs.front().payloadType);
    }

    publisher.Deliver(Packet(codecs.video.payloadType, mic), publisher.peer);
    publisher.Deliver(Packet(codecs.audio.payloadType, camera), publisher.peer);
    EXPECT_TRUE(publisher.sink->packets.empty());
    publisher.Deliver(Packet(codecs.audio.payloadType, mic), publisher.peer);
    ASSERT_EQ(publisher.sink->packets.size(), 1u);
    publisher.Deliver(Packet(codecs.video.payloadType, camera), publisher.peer);
    ASSERT_EQ(publisher.sink->packets.size(), 2u);
}
} // namespace
