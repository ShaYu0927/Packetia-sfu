#pragma once

#include "BoundedChannel.h"
#include "EncodedFrameRouter.h"

#include <functional>
#include <memory>
#include <mutex>

namespace service
{
// Hands complete H.264 frames from one published track to the output executor.
class RtmpEgress final
{
public:
    using Post = std::function<bool(std::function<void()>)>;
    using Output = std::function<void(media::EncodedFrameEvent)>;

    explicit RtmpEgress(std::shared_ptr<media::EncodedFrameRouter> router,
                        utils::ChannelLimits limits = {});
    ~RtmpEgress();

    // Post must queue work on a serial output executor without waiting or calling it inline.
    bool Start(media::MediaTrackRef track, media::MediaStreamRegistry& registry,
               Post post, Output output);
    // Stops new delivery and discards queued frames. An active output callback may finish.
    void Stop();

private:
    class FrameQueue;
    const std::shared_ptr<media::EncodedFrameRouter> router_;
    const utils::ChannelLimits limits_;
    std::mutex lifecycle_mutex_;
    std::shared_ptr<FrameQueue> queue_;
    media::EncodedFrameRouter::SubscriptionId subscription_ = 0;
};
}
