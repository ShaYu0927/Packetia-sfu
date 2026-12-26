#include "RtmpEgress.h"
#include "MediaStreamRegistry.h"

#include <utility>

namespace service
{
class RtmpEgress::FrameQueue final : public media::IEncodedFrameSink
{
public:
    FrameQueue(Post post, Output output, utils::ChannelLimits limits)
        : channel_(std::move(post), std::move(output),
                   std::make_shared<utils::ChannelBudget>(limits.max_bytes, limits.max_messages), limits)
    {
    }

    bool SubmitFrame(const media::EncodedFrameEvent& event) override
    {
        const auto& frame = event.frame;
        if (!frame || frame->info.media_type != media::MediaType::Video ||
            frame->info.codec != media::CodecType::H264 || !frame->IsComplete())
            return false;
        return channel_.Send(event, frame->StorageSize()) == utils::ChannelResult::Accepted;
    }

    void Close() { channel_.Close(); }

private:
    utils::BoundedChannel<media::EncodedFrameEvent> channel_;
};

RtmpEgress::RtmpEgress(std::shared_ptr<media::EncodedFrameRouter> router, utils::ChannelLimits limits)
    : router_(std::move(router)), limits_(limits)
{
}

RtmpEgress::~RtmpEgress()
{
    Stop();
}

bool RtmpEgress::Start(media::MediaTrackRef track, media::MediaStreamRegistry& registry,
                       Post post, Output output)
{
    if (!router_ || !track.Valid() || !post || !output || !limits_.max_bytes || !limits_.max_messages)
        return false;

    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (queue_) return false;
    const auto source = registry.FindTrack(track);
    if (!source || source->description.type != media::MediaType::Video ||
        source->description.codec != media::CodecType::H264)
        return false;

    auto queue = std::make_shared<FrameQueue>(std::move(post), std::move(output), limits_);
    const auto subscription = router_->Subscribe(queue, track, registry, "rtmp-egress",
        [weak = std::weak_ptr<FrameQueue>(queue)] {
            if (const auto current = weak.lock()) current->Close();
        });
    if (!subscription) return false;

    subscription_ = subscription;
    queue_ = std::move(queue);
    return true;
}

void RtmpEgress::Stop()
{
    std::shared_ptr<FrameQueue> queue;
    {
        std::lock_guard<std::mutex> lock(lifecycle_mutex_);
        if (!queue_) return;
        queue = std::move(queue_);
        queue->Close();
        router_->Unsubscribe(std::exchange(subscription_, 0));
    }
}
}
