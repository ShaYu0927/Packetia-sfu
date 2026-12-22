// Adapted from SRS v7.0-r0, srs_utest_manual_protocol3.cpp (MIT, see LICENSE).
#include "Sdp.h"

#include <gtest/gtest.h>

#include <string>

namespace
{
struct AttributeCase
{
    const char* name;
    const char* line;
};

class SrsSdp : public testing::TestWithParam<AttributeCase> {};

INSTANTIATE_TEST_SUITE_P(Media, SrsSdp, testing::Values(
    AttributeCase{"RtcpMux", "a=rtcp-mux"},
    AttributeCase{"RtcpReducedSize", "a=rtcp-rsize"},
    AttributeCase{"SendOnly", "a=sendonly"},
    AttributeCase{"RecvOnly", "a=recvonly"},
    AttributeCase{"SendRecv", "a=sendrecv"},
    AttributeCase{"Inactive", "a=inactive"},
    AttributeCase{"AudioLevelExtension", "a=extmap:1 urn:ietf:params:rtp-hdrext:ssrc-audio-level"},
    AttributeCase{"TimestampOffsetExtension", "a=extmap:2 urn:ietf:params:rtp-hdrext:toffset"},
    AttributeCase{"RtcpAddress", "a=rtcp:9 IN IP4 224.2.17.12"},
    AttributeCase{"Nack", "a=rtcp-fb:96 nack"},
    AttributeCase{"NackPli", "a=rtcp-fb:96 nack pli"},
    AttributeCase{"H264Profile", "a=fmtp:96 profile-level-id=42e01e"},
    AttributeCase{"VideoMid", "a=mid:video"},
    AttributeCase{"NumericMid", "a=mid:0"},
    AttributeCase{"StreamAndTrack", "a=msid:stream_id track_id"},
    AttributeCase{"StreamOnly", "a=msid:stream_only"},
    AttributeCase{"Cname", "a=ssrc:12345 cname:test_cname"},
    AttributeCase{"SsrcMsid", "a=ssrc:12345 msid:stream_id track_id"},
    AttributeCase{"SsrcMslabel", "a=ssrc:12345 mslabel:media_stream"},
    AttributeCase{"SsrcLabel", "a=ssrc:12345 label:video_track"},
    AttributeCase{"SecondCname", "a=ssrc:67890 cname:another_cname"}),
    [](const testing::TestParamInfo<AttributeCase>& info) { return info.param.name; });

TEST_P(SrsSdp, RoundTrip)
{
    const std::string attribute = GetParam().line;
    using namespace sdp;
    const std::string mid = attribute.find("a=mid:") == 0 ? attribute.substr(6) : "video";
    std::string wire =
        "v=0\r\no=- 123456 654321 IN IP4 127.0.0.1\r\ns=Test Session\r\nt=0 0\r\n"
        "m=video 9 UDP/TLS/RTP/SAVPF 96\r\nc=IN IP4 0.0.0.0\r\n"
        "a=rtpmap:96 H264/90000\r\n";
    if (attribute.find("a=mid:") != 0) wire += "a=mid:video\r\n";
    if (attribute != "a=rtcp-mux") wire += "a=rtcp-mux\r\n";
    wire += attribute + "\r\n";
    for (int pass = 0; pass < 2; ++pass)
    {
        SdpSession parsed;
        std::string error;
        ASSERT_TRUE(Sdp::Parse(wire, SdpProfile::WebRtc, SdpType::Offer, parsed, error))
            << attribute << " " << error;
        ASSERT_EQ(parsed.medias.size(), 1u);
        const auto& video = parsed.medias.front();
        EXPECT_EQ(video.mid, mid);
        EXPECT_TRUE(video.rtcpMux);
        ASSERT_EQ(video.codecs.size(), 1u);
        EXPECT_EQ(video.codecs.front().payloadType, 96);
        wire = Sdp::Serialize(parsed);
        if (attribute.find("a=extmap:") == 0)
        {
            // Packetia serializes the default /sendrecv explicitly.
            ASSERT_EQ(video.headerExtensions.size(), 1u);
            const auto& ext = video.headerExtensions.front();
            EXPECT_EQ(ext.direction, MediaDirection::SendRecv);
            EXPECT_EQ("a=extmap:" + std::to_string(ext.id) + " " + ext.uri, attribute);
        }
        else
            EXPECT_NE(wire.find("\r\n" + attribute + "\r\n"), std::string::npos) << wire;
    }
}
} // namespace
