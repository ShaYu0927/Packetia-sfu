/**
 * @file RtpExtensionUnit.cpp
 * @brief Select and validate RTP header extension mappings for offer/answer.
 */

#include "RtpExtensionUnit.h"
#include "SdpNegotiationInternal.h"

#include <algorithm>
#include <utility>

namespace sdp::negotiation
{
bool RtpExtensionUnit::ReadSdp(const SdpMedia& offer, std::string&)
{
    offered_ = offer.headerExtensions;
    local_.clear();
    negotiated_.clear();
    return true;
}

bool RtpExtensionUnit::Negotiate(const SdpMedia& capability, const SdpMedia& draft, std::string&)
{
    local_ = capability.headerExtensions;
    negotiated_.clear();
    for (const auto& offered : offered_)
    {
        // The one-byte RTP extension format reserves IDs 0 and 15.
        if (offered.id < 1 || offered.id > 14) continue;
        const auto local = std::find_if(local_.begin(), local_.end(), [&](const auto& item) {
            return item.uri == offered.uri && item.attributes == offered.attributes;
        });
        if (local == local_.end()) continue;

        const auto allowed = AnswerDirection(offered.direction, local->direction);
        const auto direction = Direction(CanSend(allowed) && CanSend(draft.direction),
                                         CanReceive(allowed) && CanReceive(draft.direction));
        if (direction == MediaDirection::Inactive) continue;
        negotiated_.push_back(offered);
        negotiated_.back().direction = direction;
    }
    return true;
}

void RtpExtensionUnit::FillSdp(SdpMedia& draft) const
{
    draft.headerExtensions = negotiated_;
}

bool RtpExtensionUnit::Apply(const SdpMedia& answer, SdpMedia& effectiveOffer, std::string& error) const
{
    auto extensions = answer.headerExtensions;
    for (auto& selected : extensions)
    {
        const auto offered = std::find_if(offered_.begin(), offered_.end(),
            [&](const auto& item) { return item.id == selected.id; });
        if (offered == offered_.end() || offered->uri != selected.uri ||
            offered->attributes != selected.attributes || !DirectionSubset(offered->direction, selected.direction) ||
            (CanSend(selected.direction) && !CanSend(answer.direction)) ||
            (CanReceive(selected.direction) && !CanReceive(answer.direction)))
        {
            error = "Answer introduced or expanded an RTP header extension";
            return false;
        }
        selected.direction = Reverse(selected.direction);
    }
    effectiveOffer.headerExtensions = std::move(extensions);
    return true;
}
} // namespace sdp::negotiation
