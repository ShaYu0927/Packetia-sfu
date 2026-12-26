/**
 * @file RtpCodecUnit.cpp
 * @brief Match RTP codecs and check feedback for each payload type.
 */

#include "RtpCodecUnit.h"
#include "SdpCodec.h"

#include <algorithm>
#include <utility>

namespace sdp::negotiation
{
namespace
{
/// @brief Compare the feedback type and its optional parameter.
bool SameFeedback(const RtcpFeedback& a, const RtcpFeedback& b)
{
    return a.type == b.type && a.parameter == b.parameter;
}

/// @brief Combine wildcard feedback and codec-specific entries without adding duplicates.
std::vector<RtcpFeedback> EffectiveFeedback(const std::vector<RtcpFeedback>& common,
                                           const std::vector<RtcpFeedback>& codec)
{
    auto result = common;
    for (const auto& item : codec)
        if (std::none_of(result.begin(), result.end(), [&](const auto& value) { return SameFeedback(item, value); }))
            result.push_back(item);
    return result;
}

/// @brief Keep shared feedback entries in the order advertised by the peer.
std::vector<RtcpFeedback> FeedbackIntersection(const std::vector<RtcpFeedback>& remote,
                                              const std::vector<RtcpFeedback>& local)
{
    std::vector<RtcpFeedback> result;
    for (const auto& item : remote)
        if (std::any_of(local.begin(), local.end(), [&](const auto& value) { return SameFeedback(item, value); }) &&
            std::none_of(result.begin(), result.end(), [&](const auto& value) { return SameFeedback(item, value); }))
            result.push_back(item);
    return result;
}

/// @brief Find an offered codec by payload type or return nullptr.
const RtpCodecParameters* FindCodec(const std::vector<RtpCodecParameters>& codecs, int pt)
{
    const auto found = std::find_if(codecs.begin(), codecs.end(),
        [pt](const auto& codec) { return codec.payloadType == pt; });
    return found == codecs.end() ? nullptr : &*found;
}
} // namespace

bool RtpCodecUnit::ReadSdp(const SdpMedia& offer, std::string&)
{
    offered_.clear();
    local_.clear();
    negotiated_.clear();
    for (const auto& format : offer.fmts)
    {
        const auto it = std::find_if(offer.codecs.begin(), offer.codecs.end(),
            [&](const auto& codec) { return std::to_string(codec.payloadType) == format; });
        if (it == offer.codecs.end()) continue;
        offered_.push_back(*it);
        offered_.back().rtcpFeedback = EffectiveFeedback(offer.rtcpFeedback, it->rtcpFeedback);
    }
    return true;
}

bool RtpCodecUnit::Negotiate(const SdpMedia& capability, const SdpMedia&, std::string&)
{
    local_ = capability.codecs;
    for (auto& codec : local_)
        codec.rtcpFeedback = EffectiveFeedback(capability.rtcpFeedback, codec.rtcpFeedback);

    negotiated_.clear();
    for (const auto& offered : offered_)
    {
        for (const auto& supported : local_)
        {
            RtpCodecParameters codec;
            if (!SdpCodec::Negotiate(offered, supported, codec)) continue;
            codec.rtcpFeedback = FeedbackIntersection(offered.rtcpFeedback, supported.rtcpFeedback);
            negotiated_.push_back(std::move(codec));
            break;
        }
        if (singleCodec_ && !negotiated_.empty()) break;
    }
    return true;
}

void RtpCodecUnit::FillSdp(SdpMedia& draft) const
{
    draft.codecs = negotiated_;
    if (draft.codecs.empty()) return; // A rejected m-line keeps the offered formats.
    draft.fmts.clear();
    for (const auto& codec : draft.codecs) draft.fmts.push_back(std::to_string(codec.payloadType));
}

bool RtpCodecUnit::Apply(const SdpMedia& answer, SdpMedia& effectiveOffer, std::string& error) const
{
    std::vector<RtpCodecParameters> result;
    for (const auto& codec : answer.codecs)
    {
        const auto* original = FindCodec(offered_, codec.payloadType);
        if (!original || !SdpCodec::IsAnswer(*original, codec))
        {
            error = "Answer codec or format parameters exceed the offer";
            return false;
        }
        for (const auto& feedback : EffectiveFeedback(answer.rtcpFeedback, codec.rtcpFeedback))
        {
            const auto& allowed = original->rtcpFeedback;
            if (std::none_of(allowed.begin(), allowed.end(), [&](const auto& item) { return SameFeedback(feedback, item); }))
            {
                error = "Answer introduced RTCP feedback";
                return false;
            }
        }
        // Reverse the negotiation to retain the offerer's Opus and H264 receive preferences.
        RtpCodecParameters effective;
        if (!SdpCodec::Negotiate(codec, *original, effective))
        {
            error = "Selected codec cannot be applied to the offer direction";
            return false;
        }
        effective.rtcpFeedback = codec.rtcpFeedback;
        result.push_back(std::move(effective));
    }
    effectiveOffer.codecs = std::move(result);
    effectiveOffer.fmts = answer.fmts;
    effectiveOffer.rtcpFeedback = answer.rtcpFeedback;
    return true;
}
} // namespace sdp::negotiation
