/**
 * @file RtpExtensionUnit.h
 * @brief RTP header extension negotiation for one media section.
 */

#ifndef RTP_EXTENSION_UNIT_H
#define RTP_EXTENSION_UNIT_H

#include "MediaProcessUnit.h"

namespace sdp::negotiation
{
/// @brief Match extmap capabilities while preserving the offerer's extension IDs.
class RtpExtensionUnit final : public IMediaProcessUnit
{
public:
    /// @brief Read the offered mappings and discard any previous selection.
    bool ReadSdp(const SdpMedia& offer, std::string& error) override;
    /// @brief Match URI and attributes and limit directions to the draft media.
    bool Negotiate(const SdpMedia& capability, const SdpMedia& draft, std::string& error) override;
    /// @brief Replace the draft mappings with the selected extensions in offer order.
    void FillSdp(SdpMedia& draft) const override;
    /// @brief Validate the answer and express accepted directions from the offerer's perspective.
    bool Apply(const SdpMedia& answer, SdpMedia& effectiveOffer, std::string& error) const override;

private:
    std::vector<RtpHeaderExtensionParameters> offered_;
    std::vector<RtpHeaderExtensionParameters> local_;
    std::vector<RtpHeaderExtensionParameters> negotiated_;
};

} // namespace sdp::negotiation

#endif /* RTP_EXTENSION_UNIT_H */
