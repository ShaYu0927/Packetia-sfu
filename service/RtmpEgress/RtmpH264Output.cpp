#include "RtmpH264Output.h"

#include <cmath>
#include <limits>
#include <utility>

namespace service
{
namespace
{
constexpr size_t kVideoHeaderSize = 5;
constexpr size_t kMaxMessageLength = 0xffffff;

size_t StartCodeSize(common::BufferView bytes, size_t pos)
{
    if (bytes.Size() - pos < 3) return 0;
    const auto* data = bytes.Data() + pos;
    if (data[0] || data[1]) return 0;
    if (data[2] == 1) return 3;
    return bytes.Size() - pos >= 4 && !data[2] && data[3] == 1 ? 4 : 0;
}

void PutBe(std::vector<uint8_t>& payload, uint32_t value, unsigned bytes)
{
    for (unsigned i = bytes; i > 0; --i) payload.push_back(static_cast<uint8_t>(value >> ((i - 1) * 8)));
}

struct AccessUnit
{
    std::vector<common::BufferView> nalus;
    bool has_picture = false;
    bool is_idr = false;
};

AccessUnit ParseAnnexB(common::BufferView bytes, std::vector<uint8_t>& sps, std::vector<uint8_t>& pps)
{
    AccessUnit result;
    for (size_t pos = 0; pos < bytes.Size();)
    {
        const auto prefix = StartCodeSize(bytes, pos);
        if (!prefix) { ++pos; continue; }
        const auto begin = pos + prefix;
        pos = begin;
        while (pos < bytes.Size() && !StartCodeSize(bytes, pos)) ++pos;
        if (pos == begin) continue;

        const auto nalu = bytes.Slice(begin, pos - begin);
        const auto type = nalu.Data()[0] & 31;
        if (type == 7) sps.assign(nalu.Data(), nalu.Data() + nalu.Size());
        else if (type == 8) pps.assign(nalu.Data(), nalu.Data() + nalu.Size());
        else result.nalus.push_back(nalu);
        result.has_picture |= type >= 1 && type <= 5;
        result.is_idr |= type == 5;
    }
    return result;
}

std::vector<uint8_t> MakeAvcConfiguration(const std::vector<uint8_t>& sps, const std::vector<uint8_t>& pps)
{
    if (sps.size() < 4 || pps.empty() || sps.size() > 0xffff || pps.size() > 0xffff) return {};
    // AVC sequence header followed by AVCDecoderConfigurationRecord, with 4-byte NAL lengths.
    std::vector<uint8_t> payload{0x17, 0, 0, 0, 0, 1, sps[1], sps[2], sps[3], 0xff, 0xe1};
    PutBe(payload, static_cast<uint32_t>(sps.size()), 2);
    payload.insert(payload.end(), sps.begin(), sps.end());
    payload.push_back(1);
    PutBe(payload, static_cast<uint32_t>(pps.size()), 2);
    payload.insert(payload.end(), pps.begin(), pps.end());
    return payload;
}

long double Milliseconds(long double ticks, const media::FrameTimestamp& time)
{
    return ticks * time.time_base_num * 1000 / time.time_base_den;
}
}

RtmpH264Output::RtmpH264Output(std::shared_ptr<protocol::rtmp::RtmpPublisher> publisher)
    : publisher_(std::move(publisher))
{
}

bool RtmpH264Output::Write(const media::EncodedFrame& frame)
{
    using State = protocol::rtmp::RtmpPublisher::State;
    if (!publisher_ || publisher_->GetState() == State::Failed || publisher_->GetState() == State::Closed)
        return false;
    if (!frame.Valid() || !frame.IsComplete() || frame.info.codec != media::CodecType::H264 ||
        frame.bitstream != media::EncodedBitstream::AnnexB || frame.Size() > kMaxMessageLength - kVideoHeaderSize)
        return false;

    if (source_ssrc_ != frame.rtp.ssrc)
    {
        // Simulcast encodings share a publication track but have independent H.264 and RTP state.
        if (origin_) return true;
        source_ssrc_ = frame.rtp.ssrc;
        sps_.clear();
        pps_.clear();
    }

    const auto access_unit = ParseAnnexB(frame.buffer.View(), sps_, pps_);
    if (!access_unit.has_picture || publisher_->GetState() != State::Live) return true;
    auto config = MakeAvcConfiguration(sps_, pps_);
    const bool changed = config != sent_config_;
    if (config.empty() || ((!origin_ || changed) && !access_unit.is_idr)) return true;

    const auto& time = frame.info.timestamp;
    const bool rtp_clock = frame.rtp.packet_count && time.time_base_num == 1 &&
        time.time_base_den == 90000 && time.dts == frame.rtp.rtp_timestamp;
    if (!origin_)
    {
        origin_ = time;
        if (rtp_clock) last_rtp_dts_ = frame.rtp.rtp_timestamp;
    }
    long double elapsed;
    if (last_rtp_dts_)
    {
        if (!rtp_clock) return false;
        const auto delta = frame.rtp.rtp_timestamp - *last_rtp_dts_;
        if (delta >= 0x80000000U) return false;
        elapsed_rtp_ticks_ += delta;
        last_rtp_dts_ = frame.rtp.rtp_timestamp;
        elapsed = Milliseconds(elapsed_rtp_ticks_, time);
    }
    else if (time.time_base_num == origin_->time_base_num && time.time_base_den == origin_->time_base_den)
    {
        elapsed = Milliseconds(static_cast<long double>(time.dts) - origin_->dts, time);
    }
    else
    {
        elapsed = Milliseconds(time.dts, time) - Milliseconds(origin_->dts, *origin_);
    }
    const auto dts = std::round(elapsed);
    const auto composition = std::round(Milliseconds(static_cast<long double>(time.pts) - time.dts, time));
    if (elapsed < 0 || dts < last_timestamp_ms_ || dts > std::numeric_limits<uint32_t>::max() ||
        composition < -0x800000 || composition > 0x7fffff)
        return false;
    const auto timestamp = static_cast<uint32_t>(dts);

    std::vector<uint8_t> payload{static_cast<uint8_t>(access_unit.is_idr ? 0x17 : 0x27), 1};
    PutBe(payload, static_cast<uint32_t>(static_cast<int32_t>(composition)), 3);
    for (const auto nalu : access_unit.nalus)
    {
        if (nalu.Size() + 4 > kMaxMessageLength - payload.size()) return false;
        PutBe(payload, static_cast<uint32_t>(nalu.Size()), 4);
        payload.insert(payload.end(), nalu.Data(), nalu.Data() + nalu.Size());
    }
    if (changed && !publisher_->SendVideo(timestamp, config)) return false;
    if (!publisher_->SendVideo(timestamp, std::move(payload))) return false;
    if (changed) sent_config_ = std::move(config);
    last_timestamp_ms_ = timestamp;
    return true;
}
}
