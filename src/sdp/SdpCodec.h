/**
 * @file SdpCodec.h
 * @brief RTP codec builders, format comparison and offer/answer matching.
 */

#ifndef PACKETIA_SDP_CODEC_H_
#define PACKETIA_SDP_CODEC_H_

#include "SdpMode.h"

#include <cstdint>
#include <optional>
#include <vector>

namespace sdp
{

/// @brief H.264 profile, packetization mode and optional SPS/PPS units.
struct H264CodecConfig
{
    uint32_t profileLevelId = 0x42e01f;
    int packetizationMode = 1;
    bool levelAsymmetryAllowed = true;
    // Raw NAL units, including their NAL header and without Annex-B prefixes.
    // Supply both or neither. An SPS overrides profileLevelId using its header.
    // Reserved profile bits and known level IDs are checked; full SPS/PPS
    // bitstream validation remains the codec's responsibility.
    std::vector<uint8_t> sps;
    std::vector<uint8_t> pps;
};

/// @brief H.265 profile, tier, level and optional VPS/SPS/PPS units.
struct H265CodecConfig
{
    int profileSpace = 0;
    int profileId = 1;
    bool tierFlag = false; // High tier requires Level 4 or higher (levelId >= 120).
    int levelId = 93;
    // Raw NAL units without Annex-B prefixes. Profile values remain explicit;
    // the builder checks NAL headers but does not parse HEVC parameter sets.
    std::vector<uint8_t> vps;
    std::vector<uint8_t> sps;
    std::vector<uint8_t> pps;
};

/// @brief Optional Opus sender properties and receiver preferences.
struct OpusCodecConfig
{
    std::optional<int> maxAverageBitrate;
    std::optional<int> maxPlaybackRate;
    std::optional<int> spropMaxCaptureRate;
    std::optional<int> minPtime;
    std::optional<bool> stereo;
    std::optional<bool> spropStereo;
    std::optional<bool> useInbandFec;
    std::optional<bool> useDtx;
    std::optional<bool> cbr;
};

/// @brief AAC-LC sampling frequency and channel layout for AAC-hbr.
struct AacCodecConfig
{
    // AAC-LC only, using an indexed MPEG-4 sampling frequency. Channel counts
    // 1..6 and 8 map to ASC channelConfiguration 1..7; PCE layouts are omitted.
    // AudioSpecificConfig and the AAC Audio Profile level follow rate/layout.
    // AAC-hbr fixes sizeLength/indexLength/indexDeltaLength to 13/3/3.
    int sampleRate = 48000;
    int channels = 2;
};

/// @brief AMR-WB frame packing, channel count and optional mode restrictions.
struct AmrWbCodecConfig
{
    int channels = 1; // RFC 4867 channel layouts: 1..6.
    bool octetAlign = true;
    std::vector<int> modeSet;
    std::optional<bool> crc;
    std::optional<bool> robustSorting;
    // Maximum frame-blocks in an interleaving group; positive when present.
    std::optional<int> interleaving;
};

/// @brief Build and match RTP format descriptions independently of media I/O.
/// Callers allocate PTs and can use Sdp::SetCodecs to install descriptions.
/// A format description alone does not imply encoder or decoder support.
/// Builders throw std::invalid_argument for invalid settings or PTs outside 0..127.
class SdpCodec
{
public:
    /// @brief Negotiate compatible codec parameters while preserving the offered PT.
    /// Failure leaves negotiated unchanged. RtpCodecUnit handles RTCP feedback.
    /// Repair codecs require a separate RTP implementation.
    static bool Negotiate(const RtpCodecParameters& remote, const RtpCodecParameters& local,
                          RtpCodecParameters& negotiated);
    /// @brief Check format identity and H.264 level constraints against the offer.
    /// Opus receive preferences may differ between peers.
    static bool IsAnswer(const RtpCodecParameters& offer, const RtpCodecParameters& answer);
    /// @brief Compare format identity independently of PT, fmtp order and feedback.
    static bool SameFormat(const RtpCodecParameters& a, const RtpCodecParameters& b);
    /// @brief Remove the Opus receive FEC preference before reusing a format for sending.
    static bool ClearOpusInbandFec(RtpCodecParameters& codec);
    /// @brief Build H.264 parameters and derive the profile and level when an SPS is present.
    static RtpCodecParameters H264(int payloadType, const H264CodecConfig& config = {});
    /// @brief Build H.265 parameters with explicit profile, tier and level.
    static RtpCodecParameters H265(int payloadType, const H265CodecConfig& config = {});
    /// @brief Build an Opus description using only the supplied optional preferences.
    static RtpCodecParameters Opus(int payloadType, const OpusCodecConfig& config = {});
    /// @brief Derive an AAC-LC AudioSpecificConfig from the sampling rate and channel count.
    static RtpCodecParameters Aac(int payloadType, const AacCodecConfig& config = {});
    /// @brief Build AMR-WB parameters after checking mode and packing constraints.
    static RtpCodecParameters AmrWb(int payloadType, const AmrWbCodecConfig& config = {});
};

} // namespace sdp

#endif // PACKETIA_SDP_CODEC_H_
