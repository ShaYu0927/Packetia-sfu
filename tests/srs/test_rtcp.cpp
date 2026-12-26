// Adapted from SRS v7.0-r0, srs_utest_ai05.cpp and srs_utest_manual_rtc.cpp.
// Copyright (c) 2013-2025 Winlin. See LICENSE for the MIT terms.
#include "RtcpFeedback.h"
#include "RtcpHealper.h"
#include "RtcpNack.h"
#include "RtcpReciver.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <vector>

namespace
{
struct Observer final : rtcpx::IRtcpObserver
{
    int senderReports = 0, receiverReports = 0, plis = 0;
    void OnSenderReport(uint32_t sender, uint64_t ntp, uint32_t timestamp,
                        uint32_t packets, uint32_t octets) override
    {
        ++senderReports;
        EXPECT_EQ(sender, 0x12345678u);
        EXPECT_EQ(ntp, 0x1122334455667788ULL);
        EXPECT_EQ(timestamp, 0xaabbccddu);
        EXPECT_EQ(packets, 0x1234u);
        EXPECT_EQ(octets, 0x0056789au);
    }
    void OnReceiverReport(uint32_t sender, uint32_t media, uint8_t fraction,
                          int32_t, uint32_t, uint32_t, uint32_t, uint32_t) override
    {
        ++receiverReports;
        EXPECT_EQ(sender, 0x12345678u);
        EXPECT_EQ(media, 0x87654321u);
        EXPECT_EQ(fraction, 0x18);
    }
    void OnPli(uint32_t sender, uint32_t media) override
    {
        ++plis;
        EXPECT_EQ(sender, 0x12345678u);
        EXPECT_EQ(media, 0x87654321u);
    }
    void OnNack(uint32_t, uint32_t, const uint16_t*, size_t) override { ADD_FAILURE(); }
    void OnFir(uint32_t, uint32_t, uint8_t) override { ADD_FAILURE(); }
    void OnBye(uint32_t) override { ADD_FAILURE(); }
    void OnRttUpdated(uint32_t, uint32_t) override { ADD_FAILURE(); }
};

void CheckPacket(const std::vector<uint8_t>& data, bool expected)
{
    Observer observer;
    rtcpx::RtcpReceiverImpl receiver(&observer);
    ASSERT_GE(data.size(), 4u);
    EXPECT_EQ(receiver.OnRtcpPacket(data.data(), data.size()), expected);
    if (!expected)
    {
        auto compound = rtcpx::RtcpFeedback::BuildPli(0x12345678, 0x87654321);
        compound.insert(compound.end(), data.begin(), data.end());
        EXPECT_FALSE(receiver.OnRtcpPacket(compound.data(), compound.size()));
    }
    EXPECT_EQ(observer.senderReports, int(expected && data[1] == 200));
    EXPECT_EQ(observer.receiverReports, int(expected && data[1] == 201));
    EXPECT_EQ(observer.plis, int(expected && data[1] == 206 && (data[0] & 31) == 1));
}

void CheckTwccEnvelope(const std::vector<uint8_t>& data)
{
    rtcpx::RtcpHeader header;
    ASSERT_TRUE(header.Parse(data.data(), data.size()));
    EXPECT_EQ(header.PacketType(), 205);
    EXPECT_EQ(header.CountOrFmt(), 15);
    // SRS only reads the envelope. The sample has too few chunks for 0x5678 statuses.
    rtcpx::RtcpReceiverImpl receiver(nullptr);
    EXPECT_FALSE(receiver.OnRtcpPacket(data.data(), data.size()));
}

TEST(SrsRtcp, App)
{
    CheckPacket({
        0x80, 0xcc, 0x00, 0x03, 0x12, 0x34, 0x56, 0x78,
        0x54, 0x45, 0x53, 0x54, 0x01, 0x02, 0x03, 0x04
    }, true);
}

TEST(SrsRtcp, TruncatedApp)
{
    CheckPacket({
        0x80, 0xcc, 0x00, 0x01
    }, false);
}

TEST(SrsRtcp, SenderReport)
{
    CheckPacket({
        0x80, 0xc8, 0x00, 0x06, 0x12, 0x34, 0x56, 0x78,
        0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
        0xaa, 0xbb, 0xcc, 0xdd, 0x00, 0x00, 0x12, 0x34,
        0x00, 0x56, 0x78, 0x9a
    }, true);
}

TEST(SrsRtcp, TruncatedSenderReport)
{
    CheckPacket({
        0x80, 0xc8, 0x00, 0x02
    }, false);
}

TEST(SrsRtcp, ReceiverReport)
{
    CheckPacket({
        0x81, 0xc9, 0x00, 0x07, 0x12, 0x34, 0x56, 0x78,
        0x87, 0x65, 0x43, 0x21, 0x18, 0x00, 0x00, 0x01,
        0x00, 0x00, 0x12, 0x34, 0x00, 0x00, 0x56, 0x78,
        0xab, 0xcd, 0xef, 0x12, 0x00, 0x00, 0x34, 0x56
    }, true);
}

TEST(SrsRtcp, TruncatedReceiverReport)
{
    CheckPacket({
        0x81, 0xc9, 0x00, 0x01
    }, false);
}

TEST(SrsRtcp, SenderReportMissingSenderInfo)
{
    CheckPacket({
        0x9f, 0xc8, 0x00, 0x01, 0x12, 0x34, 0x56, 0x78
    }, false);
}

TEST(SrsRtcp, SenderReportMissingReportBlocks)
{
    CheckPacket({
        0x9f, 0xc8, 0x00, 0x06, 0x12, 0x34, 0x56, 0x78,
        0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
        0xaa, 0xbb, 0xcc, 0xdd, 0x00, 0x00, 0x12, 0x34,
        0x00, 0x56, 0x78, 0x9a
    }, false);
}

TEST(SrsRtcp, ReceiverReportMissingReportBlock)
{
    CheckPacket({
        0x81, 0xc9, 0x00, 0x02, 0x12, 0x34, 0x56, 0x78,
        0x87, 0x65, 0x43, 0x21
    }, false);
}

TEST(SrsRtcp, ReceiverReportMissingSecondBlock)
{
    CheckPacket({
        0x82, 0xc9, 0x00, 0x07, 0x12, 0x34, 0x56, 0x78,
        0x87, 0x65, 0x43, 0x21, 0x18, 0x00, 0x00, 0x01,
        0x00, 0x00, 0x12, 0x34, 0x00, 0x00, 0x56, 0x78,
        0xab, 0xcd, 0xef, 0x12, 0x00, 0x00, 0x34, 0x56
    }, false);
}

TEST(SrsRtcp, TwccEnvelopeWithIncompleteStatuses)
{
    CheckTwccEnvelope({
        0x8f, 0xcd, 0x00, 0x05, 0x12, 0x34, 0x56, 0x78,
        0x87, 0x65, 0x43, 0x21, 0x12, 0x34, 0x56, 0x78,
        0x9a, 0xbc, 0xde, 0x02, 0x80, 0x00, 0x01, 0x02
    });
}

TEST(SrsRtcp, FeedbackCommonHeader)
{
    CheckPacket({
        0x81, 0xce, 0x00, 0x02, 0x12, 0x34, 0x56, 0x78,
        0x87, 0x65, 0x43, 0x21
    }, true);
}

TEST(SrsRtcp, PictureLossIndication)
{
    CheckPacket({
        0x81, 0xce, 0x00, 0x02, 0x12, 0x34, 0x56, 0x78,
        0x87, 0x65, 0x43, 0x21
    }, true);
}

TEST(SrsRtcp, SliceLossIndication)
{
    CheckPacket({
        0x82, 0xce, 0x00, 0x03, 0x12, 0x34, 0x56, 0x78,
        0x87, 0x65, 0x43, 0x21, 0x12, 0x34, 0x56, 0x78
    }, true);
}

TEST(SrsRtcp, ReferencePictureSelection)
{
    CheckPacket({
        0x83, 0xce, 0x00, 0x04, 0x12, 0x34, 0x56, 0x78,
        0x87, 0x65, 0x43, 0x21, 0x08, 0x96, 0x01, 0x02,
        0x03, 0x04, 0x05, 0x06
    }, true);
}

TEST(SrsRtcp, ExtendedReport)
{
    CheckPacket({
        0x80, 0xcf, 0x00, 0x02, 0x12, 0x34, 0x56, 0x78,
        0x87, 0x65, 0x43, 0x21
    }, true);
}

TEST(SrsRtcp, CompoundSenderAndReceiverReports)
{
    CheckPacket({
        0x80, 0xc8, 0x00, 0x06, 0x12, 0x34, 0x56, 0x78,
        0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
        0xaa, 0xbb, 0xcc, 0xdd, 0x00, 0x00, 0x12, 0x34,
        0x00, 0x56, 0x78, 0x9a, 0x80, 0xc9, 0x00, 0x01,
        0x87, 0x65, 0x43, 0x21
    }, true);
}

TEST(SrsRtcp, CompoundSingleSenderReport)
{
    CheckPacket({
        0x80, 0xc8, 0x00, 0x06, 0x12, 0x34, 0x56, 0x78,
        0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
        0xaa, 0xbb, 0xcc, 0xdd, 0x00, 0x00, 0x12, 0x34,
        0x00, 0x56, 0x78, 0x9a
    }, true);
}

TEST(SrsRtcp, ZeroLengthBye)
{
    CheckPacket({
        0x81, 0xcb, 0x00, 0x00, 0x12, 0x34, 0x56, 0x78
    }, false);
}

TEST(SrsRtcp, ZeroLengthTwcc)
{
    CheckPacket({
        0x8f, 0xcd, 0x00, 0x00, 0x12, 0x34, 0x56, 0x78
    }, false);
}

TEST(SrsRtcp, ShortFeedback)
{
    CheckPacket({
        0x83, 0xcd, 0x00, 0x01, 0x12, 0x34, 0x56, 0x78
    }, false);
}

TEST(SrsRtcp, ShortNack)
{
    CheckPacket({
        0x81, 0xcd, 0x00, 0x01, 0x12, 0x34, 0x56, 0x78
    }, false);
}

TEST(SrsRtcp, ShortPli)
{
    CheckPacket({
        0x81, 0xce, 0x00, 0x01, 0x12, 0x34, 0x56, 0x78
    }, false);
}

TEST(SrsRtcp, ShortSli)
{
    CheckPacket({
        0x82, 0xce, 0x00, 0x01, 0x12, 0x34, 0x56, 0x78
    }, false);
}

TEST(SrsRtcp, ShortRpsi)
{
    CheckPacket({
        0x83, 0xce, 0x00, 0x01, 0x12, 0x34, 0x56, 0x78
    }, false);
}

TEST(SrsRtcp, NackEncode)
{
    for (const auto start : {15, 16, 65520})
    {
        SCOPED_TRACE(start);
        std::vector<uint16_t> lost;
        for (int i = 0; i < (start == 15 ? 30 : 34); ++i)
            lost.push_back(static_cast<uint16_t>(start + i));
        const auto data = rtcpx::RtRtcpNack::Build(10, 11, lost);
        uint32_t sender = 0, media = 0;
        std::vector<uint16_t> parsed;
        ASSERT_TRUE(rtcpx::RtRtcpNack::Parse(data.data(), data.size(), &sender, &media, &parsed));
        EXPECT_EQ(sender, 10u);
        EXPECT_EQ(media, 11u);
        std::sort(lost.begin(), lost.end());
        std::sort(parsed.begin(), parsed.end());
        EXPECT_EQ(parsed, lost);
    }
}
} // namespace
