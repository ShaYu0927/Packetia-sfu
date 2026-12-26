// Adapted from SRS v7.0-r0, srs_utest_ai05.cpp (MIT, see LICENSE).
#include "Rtp/RtpHeaderExtensions.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace
{
TEST(SrsRtp, ExtensionLengthBeyondPacket)
{
    for (const auto profile : {0xbede, 0x1000})
    {
        std::vector<uint8_t> data{0x90, 96, 0x22, 0x33, 0, 0, 0, 0, 10, 11, 12, 13,
                                  uint8_t(profile >> 8), uint8_t(profile), 0, 255};
        std::unordered_map<uint8_t, std::string> values;
        EXPECT_FALSE(rtsp::ReadRtpHeaderExtensions(data.data(), data.size(), values));
        data.back() = 1;
        data.insert(data.end(), {uint8_t(profile == 0xbede ? 0x51 : 5), 2, 1, 0});
        ASSERT_TRUE(rtsp::ReadRtpHeaderExtensions(data.data(), data.size(), values));
        EXPECT_EQ(values.at(5).size(), 2u);
    }
}

TEST(SrsRtp, ExtensionElementBeyondBlock)
{
    const uint8_t data[]{0x90, 96, 0x22, 0x33, 0, 0, 0, 0, 10, 11, 12, 13,
                         0xbe, 0xde, 0, 1, 0x1f, 0, 0, 0, 1, 2, 3, 4};
    std::unordered_map<uint8_t, std::string> values;
    EXPECT_FALSE(rtsp::ReadRtpHeaderExtensions(data, sizeof(data), values));
}
} // namespace
