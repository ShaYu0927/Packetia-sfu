#include <gtest/gtest.h>

#include "RtmpH264Output.h"
#include "rtmp_chunck.h"

#include <algorithm>
#include <cstring>
#include <string_view>
#include <utility>

namespace
{
using namespace protocol::rtmp;

TEST(RtmpChunks, EncodesExtendedHeadersAndDecodesAcrossTcpReads)
{
    RtmpChunkCodec encoder, decoder;
    encoder.SetOutboundChunkSize(3);
    decoder.SetInboundChunkSize(3);
    const RtmpMessage input{400, 0x1000010, 0x01020304, MessageType::kVideo, {1, 2, 3, 4, 5}};
    std::vector<uint8_t> bytes;
    ASSERT_TRUE(encoder.Encode(input, bytes));
    EXPECT_EQ(bytes, (std::vector<uint8_t>{1, 0x50, 1, 255, 255, 255, 0, 0, 5, 9, 4, 3, 2, 1,
        1, 0, 0, 0x10, 1, 2, 3, 0xc1, 0x50, 1, 1, 0, 0, 0x10, 4, 5}));
    std::vector<RtmpMessage> decoded;
    for (const auto byte : bytes) ASSERT_TRUE(decoder.Feed(&byte, 1, decoded));
    ASSERT_EQ(decoded.size(), 1U);
    EXPECT_EQ(decoded.front().chunk_stream_id, input.chunk_stream_id);
    EXPECT_EQ(decoded.front().message_stream_id, input.message_stream_id);
    EXPECT_EQ(decoded.front().timestamp, input.timestamp);
    EXPECT_EQ(decoded.front().payload, input.payload);
}

TEST(RtmpChunks, AppliesChunkSizeBeforeParsingTheNextMessageAndKeepsTimestampDeltas)
{
    RtmpChunkCodec decoder;
    const std::vector<uint8_t> bytes{
        2, 0, 0, 0, 0, 0, 4, 1, 0, 0, 0, 0, 0, 0, 0, 2, // Inbound chunk size = 2.
        3, 0, 0, 30, 0, 0, 3, 9, 1, 0, 0, 0, 10, 11, 0xc3, 12,
        0x43, 0, 0, 2, 0, 0, 1, 9, 13,
        0x83, 0, 0, 3, 14,
        0xc3, 15,
    };
    std::vector<RtmpMessage> decoded;
    ASSERT_TRUE(decoder.Feed(bytes.data(), bytes.size(), decoded));
    ASSERT_EQ(decoded.size(), 5U);
    EXPECT_EQ(decoder.inbound_chunk_size(), 2U);
    EXPECT_EQ(decoded[1].payload, (std::vector<uint8_t>{10, 11, 12}));
    EXPECT_EQ(decoded[1].timestamp, 30U);
    EXPECT_EQ(decoded[2].timestamp, 32U);
    EXPECT_EQ(decoded[3].timestamp, 35U);
    EXPECT_EQ(decoded[4].timestamp, 38U);
    EXPECT_EQ(decoded[4].payload, (std::vector<uint8_t>{15}));
}

class WireTransport final : public IRtmpTransport
{
public:
    RtmpTransportState State() const noexcept override { return state; }
    bool Start(std::weak_ptr<IRtmpTransportSink> sink) override
    {
        receiver = std::move(sink);
        state = RtmpTransportState::Connected;
        return true;
    }
    RtmpTransportSendResult Send(const uint8_t* data, size_t size) override
    {
        outgoing.insert(outgoing.end(), data, data + size);
        return RtmpTransportSendResult::Ok;
    }
    void Close() override { state = RtmpTransportState::Closed; }

    RtmpTransportState state = RtmpTransportState::Created;
    std::weak_ptr<IRtmpTransportSink> receiver;
    std::vector<uint8_t> outgoing;
};

std::vector<uint8_t> AmfPrefix(std::string_view command, double transaction)
{
    std::vector<uint8_t> out{2, 0, static_cast<uint8_t>(command.size())};
    out.insert(out.end(), command.begin(), command.end());
    out.push_back(0);
    uint64_t bits;
    std::memcpy(&bits, &transaction, sizeof(bits));
    for (int shift = 56; shift >= 0; shift -= 8) out.push_back(static_cast<uint8_t>(bits >> shift));
    out.push_back(5); // null command object
    return out;
}

std::vector<uint8_t> StatusResponse(std::string_view command, double transaction, std::string_view code)
{
    auto out = AmfPrefix(command, transaction);
    out.insert(out.end(), {3, 0, 4, 'c', 'o', 'd', 'e', 2, 0, static_cast<uint8_t>(code.size())});
    out.insert(out.end(), code.begin(), code.end());
    out.insert(out.end(), {0, 0, 9});
    return out;
}

bool HasCommand(const RtmpMessage& message, std::string_view name)
{
    const auto& bytes = message.payload;
    return message.type == MessageType::kCommandAmf0 && bytes.size() >= 3 + name.size() &&
           bytes[0] == 2 && bytes[1] == 0 && bytes[2] == name.size() &&
           std::equal(name.begin(), name.end(), bytes.begin() + 3);
}

class RtmpPublishTest : public testing::Test
{
protected:
    std::vector<RtmpMessage> ReadClient()
    {
        std::vector<RtmpMessage> messages;
        auto bytes = std::exchange(wire->outgoing, {});
        peer.Feed(bytes.data(), bytes.size(), messages);
        EXPECT_NE(peer.state(), ProtocolState::kFailed);
        return messages;
    }

    void SetUp() override
    {
        session->SetHandler(publisher);
        ASSERT_TRUE(session->Start());
        ASSERT_TRUE(ReadClient().empty()); // C0 + C1.
        auto reply = peer.TakeOutboundData();
        ASSERT_FALSE(reply.empty());
        ASSERT_TRUE(session->OnRtmpBytes(reply.data(), reply.size()));
        const auto commands = ReadClient(); // C2 followed by connect.
        ASSERT_EQ(commands.size(), 1U);
        EXPECT_TRUE(HasCommand(commands.front(), "connect"));
        EXPECT_EQ(commands.front().message_stream_id, 0U);
    }

    bool Reply(std::vector<uint8_t> payload, uint32_t stream = 0)
    {
        std::vector<uint8_t> bytes;
        peer.Encode({3, 0, stream, MessageType::kCommandAmf0, std::move(payload)}, bytes);
        return !bytes.empty() && session->OnRtmpBytes(bytes.data(), bytes.size());
    }

    std::shared_ptr<WireTransport> wire = std::make_shared<WireTransport>();
    RtmpSession::Ptr session = std::make_shared<RtmpSession>(wire, EndpointRole::kClient);
    std::shared_ptr<RtmpPublisher> publisher = std::make_shared<RtmpPublisher>(
        RtmpPublishTarget{"live", "camera", "rtmp://127.0.0.1/live"});
    RtmpProtocol peer{EndpointRole::kServer};
};

media::EncodedFrame Video(std::vector<uint8_t> bytes, uint32_t stamp)
{
    media::EncodedFrame frame;
    frame.info.media_type = media::MediaType::Video;
    frame.info.codec = media::CodecType::H264;
    frame.info.timestamp = {stamp, stamp, 1, 90000};
    frame.rtp = {42, stamp, 0, 0, 1};
    frame.bitstream = media::EncodedBitstream::AnnexB;
    frame.buffer = common::SharedBuffer::Take(std::move(bytes));
    return frame;
}

TEST_F(RtmpPublishTest, PublishesAfterServerAcceptsAndStartsVideoAtAnIdr)
{
    service::RtmpH264Output output(publisher);
    ASSERT_TRUE(output.Write(Video({0, 0, 1, 0x61, 1}, 0xfffff000)));
    EXPECT_TRUE(ReadClient().empty());
    ASSERT_TRUE(Reply(StatusResponse("_result", 1, "NetConnection.Connect.Success")));
    const auto create = ReadClient();
    ASSERT_EQ(create.size(), 1U);
    EXPECT_TRUE(HasCommand(create.front(), "createStream"));
    auto created = AmfPrefix("_result", 2);
    created.insert(created.end(), {0, 0x40, 0x1c, 0, 0, 0, 0, 0, 0}); // stream id 7
    ASSERT_TRUE(Reply(std::move(created)));
    const auto publish = ReadClient();
    ASSERT_EQ(publish.size(), 1U);
    EXPECT_TRUE(HasCommand(publish.front(), "publish"));
    EXPECT_EQ(publish.front().message_stream_id, 7U);
    EXPECT_FALSE(publisher->SendVideo(0, {1}));

    ASSERT_TRUE(Reply(StatusResponse("onStatus", 0, "NetStream.Publish.Start"), 7));
    EXPECT_EQ(publisher->GetState(), RtmpPublisher::State::Live);
    ASSERT_TRUE(output.Write(Video({0, 0, 1, 0x61, 1}, 0xfffff000)));
    EXPECT_TRUE(ReadClient().empty());
    ASSERT_TRUE(output.Write(Video({0, 0, 0, 1, 0x67, 0x42, 0, 0x1f,
                                    0, 0, 1, 0x68, 0x80, 0, 0, 1, 0x65, 0x88}, 0xfffffff0)));
    ASSERT_TRUE(output.Write(Video({0, 0, 1, 0x61, 2}, 0x0e00)));
    const auto video = ReadClient();
    ASSERT_EQ(video.size(), 3U);
    for (const auto& message : video) {
        EXPECT_EQ(message.type, MessageType::kVideo);
        EXPECT_EQ(message.message_stream_id, 7U);
    }
    EXPECT_EQ(video[0].payload, (std::vector<uint8_t>{0x17, 0, 0, 0, 0, 1, 0x42, 0, 0x1f,
        0xff, 0xe1, 0, 4, 0x67, 0x42, 0, 0x1f, 1, 0, 2, 0x68, 0x80}));
    EXPECT_EQ(video[1].payload, (std::vector<uint8_t>{0x17, 1, 0, 0, 0, 0, 0, 0, 2, 0x65, 0x88}));
    EXPECT_EQ(video[2].payload, (std::vector<uint8_t>{0x27, 1, 0, 0, 0, 0, 0, 0, 2, 0x61, 2}));
    EXPECT_EQ(video[0].timestamp, 0U);
    EXPECT_EQ(video[2].timestamp, 40U);
}

TEST_F(RtmpPublishTest, RejectingConnectClosesTheSessionBeforeMedia)
{
    EXPECT_FALSE(Reply(StatusResponse("_error", 1, "NetConnection.Connect.Rejected")));
    EXPECT_EQ(publisher->GetState(), RtmpPublisher::State::Failed);
    EXPECT_EQ(wire->State(), RtmpTransportState::Closed);
    EXPECT_FALSE(publisher->SendVideo(0, {1}));
}
}
