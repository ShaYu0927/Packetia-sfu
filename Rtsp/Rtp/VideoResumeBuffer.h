#pragma once

#include "RtpTypes.h"
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <utility>
#include <vector>

namespace rtsp
{
// Assembles a contiguous IDR access unit for a paused or recovering subscription.
// H265 accepts IDR (19/20), not CRA with possible leading pictures.
class VideoResumeBuffer
{
public:
    using Packet = std::vector<uint8_t>;
    using Frame = std::vector<Packet>;
    // While paused, keep the completed IDR and its contiguous RTP tail for TakeCached().
    Frame Push(CodecId codec, const uint8_t* data, size_t size, uint64_t now_ms, bool paused = false);
    Frame TakeCached(uint64_t now_ms);
    void Reset();
    void Restart() { ClearFrame(); }
private:
    std::optional<uint32_t> timestamp_;
    std::optional<uint32_t> discarded_timestamp_;
    std::optional<uint16_t> first_, last_, key_;
    uint64_t started_ms_ = 0;
    size_t bytes_ = 0;
    std::map<uint16_t, Packet> packets_;
    // Replay older aggregates before newer individual parameter updates.
    std::vector<std::pair<uint8_t, Packet>> parameters_;
    struct CachedVideo
    {
        Frame packets;
        uint64_t keyframe_ms;
        size_t bytes;
    };
    std::optional<CachedVideo> cached_;
    std::optional<uint16_t> latest_paused_sequence_;

    void ClearFrame();
    void ExtendCache(uint16_t sequence, const uint8_t* data, size_t size, uint64_t now_ms);
    void ExpireCache(uint64_t now_ms);
};
}
