#include <gtest/gtest.h>

#include "MediaStreamRegistry.h"
#include "RtmpEgress.h"

#include <deque>
#include <utility>
#include <vector>

namespace
{
class RtmpEgressTest : public testing::Test
{
protected:
    void SetUp() override
    {
        stream = std::make_shared<media::MediaStream>("publisher");
        ASSERT_TRUE(stream->ReplaceTracks({
            {0, media::MediaType::Video, media::CodecType::H264},
            {1, media::MediaType::Video, media::CodecType::H264},
            {2, media::MediaType::Audio, media::CodecType::Opus, 48000, 2},
        }));
        ASSERT_TRUE(stream->BindTrackEndpoint(0, 10));
        ASSERT_TRUE(stream->BindTrackEndpoint(1, 10));
        ASSERT_TRUE(stream->BindTrackEndpoint(2, 10));
        ASSERT_TRUE(stream->StartPublishing());
        ASSERT_TRUE(registry.Register(stream));
    }

    media::MediaTrackRef Track(media::TrackId id = 0) const { return {stream->GetId(), id}; }

    media::EncodedFrameEvent Frame(media::TrackId id = 0, size_t bytes = 16) const
    {
        auto frame = std::make_shared<media::EncodedFrame>();
        frame->info.track_id = id;
        frame->info.media_type = media::MediaType::Video;
        frame->info.codec = media::CodecType::H264;
        frame->info.timestamp.pts = 9000;
        frame->info.timestamp.time_base_den = 90000;
        frame->frame_type = media::EncodedFrameType::Key;
        frame->video.is_idr = frame->video.has_sps = frame->video.has_pps = true;
        frame->buffer = common::SharedBuffer::Take(std::vector<uint8_t>(bytes, 0x65));
        media::EncodedFrameSource source;
        source.endpoint_id = 10;
        source.media_stream_id = stream->GetId();
        source.track_id = id;
        return {std::move(source), std::move(frame)};
    }

    bool Start(service::RtmpEgress& egress, media::MediaTrackRef track)
    {
        return egress.Start(track, registry,
            [this](auto task) { tasks.push_back(std::move(task)); return true; },
            [this](auto event) { output.push_back(std::move(event)); });
    }

    void RunOutput()
    {
        while (!tasks.empty())
        {
            auto task = std::move(tasks.front());
            tasks.pop_front();
            task();
        }
    }

    media::MediaStreamRegistry registry;
    std::shared_ptr<media::EncodedFrameRouter> router = std::make_shared<media::EncodedFrameRouter>();
    media::MediaStream::Ptr stream;
    std::deque<std::function<void()>> tasks;
    std::vector<media::EncodedFrameEvent> output;
};

TEST_F(RtmpEgressTest, DeliversOnlyTheSelectedH264TrackOnTheOutputExecutor)
{
    service::RtmpEgress egress(router);
    EXPECT_FALSE(Start(egress, Track(2)));
    ASSERT_TRUE(Start(egress, Track()));
    EXPECT_FALSE(Start(egress, Track(1)));

    EXPECT_EQ(router->Publish(Frame(1)), 0U);
    const auto frame = Frame();
    EXPECT_EQ(router->Publish(frame), 1U);
    EXPECT_TRUE(output.empty());

    RunOutput();
    ASSERT_EQ(output.size(), 1U);
    EXPECT_EQ(output.front().frame, frame.frame); // Keep codec metadata and timestamp with the original buffer.
}

TEST_F(RtmpEgressTest, BoundsPendingFramesAndCancelsOldWorkAcrossRestart)
{
    service::RtmpEgress egress(router, {128, 1});
    ASSERT_TRUE(Start(egress, Track()));
    EXPECT_EQ(router->Publish(Frame(0, 129)), 0U);
    EXPECT_EQ(router->Publish(Frame()), 1U);
    EXPECT_EQ(router->Publish(Frame()), 0U);

    egress.Stop();
    EXPECT_EQ(router->Publish(Frame()), 0U);
    ASSERT_TRUE(Start(egress, Track(1)));
    const auto frame = Frame(1);
    EXPECT_EQ(router->Publish(frame), 1U);
    RunOutput();
    ASSERT_EQ(output.size(), 1U);
    EXPECT_EQ(output.front().frame, frame.frame);
}

TEST_F(RtmpEgressTest, RemovingTheSourceTrackCancelsPendingOutput)
{
    service::RtmpEgress egress(router);
    ASSERT_TRUE(Start(egress, Track()));
    EXPECT_EQ(router->Publish(Frame()), 1U);
    ASSERT_TRUE(registry.RemoveTrack(Track()));
    EXPECT_EQ(router->Publish(Frame()), 0U);

    RunOutput();
    EXPECT_TRUE(output.empty());
    EXPECT_EQ(router->GetStats().active_subscriptions, 0U);
}
}
