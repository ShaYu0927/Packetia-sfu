#include "MediaProcessUnit.h"
#include "RtpExtensionUnit.h"
#include "SdpCodec.h"
#include <gtest/gtest.h>

namespace sdp::negotiation
{
TEST(MediaProcess, ExtmapKeepsOfferIdAndProjectsDirectionsOnce)
{
    SdpMedia offer, local, draft;
    offer.codecs = local.codecs = {SdpCodec::H264(96)};
    offer.fmts = {"96"};
    offer.headerExtensions = {
        {4, "urn:example:mid", MediaDirection::SendOnly, {}},
        {6, "urn:example:other", MediaDirection::SendRecv, "a"},
        {7, "urn:example:reverse", MediaDirection::RecvOnly, {}},
        {15, "urn:example:long", MediaDirection::SendRecv, {}}
    };
    local.headerExtensions = {
        {1, "urn:example:mid", MediaDirection::RecvOnly, {}},
        {2, "urn:example:other", MediaDirection::SendRecv, "b"},
        {3, "urn:example:reverse", MediaDirection::SendOnly, {}},
        {5, "urn:example:long", MediaDirection::RecvOnly, {}}
    };
    draft.direction = MediaDirection::RecvOnly;
    MediaProcess process(true);
    std::string error;
    ASSERT_TRUE(process.ReadSdp(offer, error)) << error;
    ASSERT_TRUE(process.BuildAnswer(local, draft, error)) << error;
    ASSERT_EQ(draft.headerExtensions.size(), 1U);
    EXPECT_EQ(draft.headerExtensions.front().id, 4);
    EXPECT_EQ(draft.headerExtensions.front().direction, MediaDirection::RecvOnly);
    auto pending = offer;
    ASSERT_TRUE(process.Apply(draft, pending, error)) << error;
    ASSERT_EQ(pending.headerExtensions.size(), 1U);
    EXPECT_EQ(pending.headerExtensions.front().direction, MediaDirection::SendOnly);
}

TEST(RtpExtensionUnit, InvalidAnswerLeavesMappingsIntactAndCanBeRetried)
{
    SdpMedia offer, answer, pending;
    offer.headerExtensions = {{4, "urn:example:mid", MediaDirection::SendOnly, "a"}};
    pending.headerExtensions = {{9, "urn:example:previous", MediaDirection::SendRecv, {}}};
    RtpExtensionUnit unit;
    std::string error;
    ASSERT_TRUE(unit.ReadSdp(offer, error));
    answer.headerExtensions = {{4, "urn:example:mid", MediaDirection::RecvOnly, "b"}};
    EXPECT_FALSE(unit.Apply(answer, pending, error));
    answer.headerExtensions.front().attributes = "a";
    answer.headerExtensions.front().direction = MediaDirection::SendRecv;
    EXPECT_FALSE(unit.Apply(answer, pending, error));
    ASSERT_EQ(pending.headerExtensions.size(), 1U);
    EXPECT_EQ(pending.headerExtensions.front().id, 9);
    answer.headerExtensions.front().direction = MediaDirection::RecvOnly;
    ASSERT_TRUE(unit.Apply(answer, pending, error)) << error;
    ASSERT_EQ(pending.headerExtensions.size(), 1U);
    EXPECT_EQ(pending.headerExtensions.front().id, 4);
}

TEST(MediaProcess, IndependentVideoLinesUseOfferedFormatOrder)
{
    SdpMedia camera, screen, capability;
    camera.media = screen.media = capability.media = "video";
    camera.mid = "camera";
    camera.codecs = {SdpCodec::H264(96), SdpCodec::H264(97)};
    camera.fmts = {"97", "96"};
    screen.mid = "screen";
    screen.codecs = {SdpCodec::H264(102)};
    screen.fmts = {"102"};
    capability.codecs = {SdpCodec::H264(120)};

    MediaProcess first(true), second(true);
    std::string error;
    ASSERT_TRUE(first.ReadSdp(camera, error)) << error;
    ASSERT_TRUE(second.ReadSdp(screen, error)) << error;
    SdpMedia cameraAnswer, screenAnswer;
    ASSERT_TRUE(first.BuildAnswer(capability, cameraAnswer, error)) << error;
    ASSERT_TRUE(second.BuildAnswer(capability, screenAnswer, error)) << error;
    EXPECT_EQ(cameraAnswer.fmts, std::vector<std::string>{"97"});
    EXPECT_EQ(screenAnswer.fmts, std::vector<std::string>{"102"});

    auto pending = camera;
    EXPECT_FALSE(first.Apply(screenAnswer, pending, error));
    EXPECT_EQ(pending.fmts, camera.fmts);
    ASSERT_TRUE(first.Apply(cameraAnswer, pending, error)) << error;
    ASSERT_EQ(pending.codecs.size(), 1U);
    EXPECT_EQ(pending.codecs.front().payloadType, 97);
}

TEST(MediaProcess, NoCommonCodecPreservesRejectedFormats)
{
    SdpMedia offer, local, draft;
    offer.codecs = {SdpCodec::H264(96)};
    offer.fmts = draft.fmts = {"96"};
    local.codecs = {SdpCodec::Opus(111)};
    MediaProcess process(false);
    std::string error;
    ASSERT_TRUE(process.ReadSdp(offer, error)) << error;
    ASSERT_TRUE(process.BuildAnswer(local, draft, error)) << error;
    EXPECT_TRUE(draft.codecs.empty());
    EXPECT_EQ(draft.fmts, offer.fmts);
}
} // namespace sdp::negotiation
