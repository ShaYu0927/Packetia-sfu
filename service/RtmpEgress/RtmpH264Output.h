#pragma once

#include "MediaFrame.h"
#include "rtmp_publisher.h"

#include <optional>

namespace service
{
// Own one instance per RTMP publication, on the same serial executor as the publisher.
class RtmpH264Output final
{
public:
    explicit RtmpH264Output(std::shared_ptr<protocol::rtmp::RtmpPublisher> publisher);
    // Skips frames before Publish.Start or before a decodable IDR. Returns false on output failure.
    bool Write(const media::EncodedFrame& frame);

private:
    const std::shared_ptr<protocol::rtmp::RtmpPublisher> publisher_;
    std::vector<uint8_t> sps_;
    std::vector<uint8_t> pps_;
    std::vector<uint8_t> sent_config_;
    uint32_t source_ssrc_ = 0;
    std::optional<media::FrameTimestamp> origin_;
    std::optional<uint32_t> last_rtp_dts_;
    uint64_t elapsed_rtp_ticks_ = 0;
    uint32_t last_timestamp_ms_ = 0;
};
}
