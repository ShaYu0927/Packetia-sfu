/**
 * @file RtpCodecUnit.h
 * @brief RTP codec selection for an individual audio or video section.
 */

#pragma once

#include "MediaProcessUnit.h"

namespace sdp::negotiation
{
/// @brief Track offered, locally supported and negotiated codecs for one m-line.
class RtpCodecUnit final : public IMediaProcessUnit
{
public:
    /// @brief Limit the answer to the first compatible format when singleCodec is true.
    explicit RtpCodecUnit(bool singleCodec) : singleCodec_(singleCodec) {}

    /// @brief Read codecs in m-line order and merge wildcard feedback into each format.
    bool ReadSdp(const SdpMedia& offer, std::string& error) override;
    /// @brief Match local codecs in offer preference order and intersect RTCP feedback.
    bool Negotiate(const SdpMedia& capability, const SdpMedia& draft, std::string& error) override;
    /// @brief Write selected payload types or retain the original formats on rejection.
    void FillSdp(SdpMedia& draft) const override;
    /// @brief Verify codec and feedback choices and reconstruct the offerer's receive parameters.
    bool Apply(const SdpMedia& answer, SdpMedia& effectiveOffer, std::string& error) const override;

private:
    bool singleCodec_;
    std::vector<RtpCodecParameters> offered_;
    std::vector<RtpCodecParameters> local_;
    std::vector<RtpCodecParameters> negotiated_;
};
} // namespace sdp::negotiation
