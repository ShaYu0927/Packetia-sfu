/**
 * @file MediaProcessUnit.cpp
 * @brief Register media units and sequence the steps of an offer/answer exchange.
 */

#include "MediaProcessUnit.h"
#include "RtpCodecUnit.h"
#include "RtpExtensionUnit.h"

namespace sdp::negotiation
{
MediaProcess::MediaProcess(bool singleCodec)
{
    units_.push_back(std::make_unique<RtpCodecUnit>(singleCodec));
    units_.push_back(std::make_unique<RtpExtensionUnit>());
}

bool MediaProcess::ReadSdp(const SdpMedia& offer, std::string& error)
{
    for (auto& unit : units_)
        if (!unit->ReadSdp(offer, error)) return false;
    return true;
}

bool MediaProcess::BuildAnswer(const SdpMedia& capability, SdpMedia& draft, std::string& error)
{
    for (auto& unit : units_)
    {
        if (!unit->Negotiate(capability, draft, error)) return false;
        unit->FillSdp(draft);
        if (draft.codecs.empty()) break;
    }
    return true;
}

bool MediaProcess::Apply(const SdpMedia& answer, SdpMedia& effectiveOffer, std::string& error) const
{
    for (const auto& unit : units_)
        if (!unit->Apply(answer, effectiveOffer, error)) return false;
    return true;
}
} // namespace sdp::negotiation
