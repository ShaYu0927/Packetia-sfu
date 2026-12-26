/**
 * @file SdpMediaNegotiation.cpp
 * @brief Negotiate media parameters and project accepted values into the pending offer.
 */

#include "SdpNegotiationInternal.h"
#include "MediaProcessUnit.h"
#include "Simulcast.h"

#include <algorithm>
#include <utility>

namespace sdp::negotiation
{
namespace
{
/// @brief Check that the answer selects a complementary DTLS role.
bool DtlsAnswer(DtlsSetup offer, DtlsSetup answer)
{
    return (offer == DtlsSetup::ActPass && (answer == DtlsSetup::Active || answer == DtlsSetup::Passive)) ||
        (offer == DtlsSetup::Active && answer == DtlsSetup::Passive) ||
        (offer == DtlsSetup::Passive && answer == DtlsSetup::Active);
}

/// @brief Return the opposite endpoint role for an active or passive DTLS connection.
DtlsSetup PeerRole(DtlsSetup role)
{
    return role == DtlsSetup::Active ? DtlsSetup::Passive : DtlsSetup::Active;
}

/// @brief Provide the offer and local media and session defaults to legacy callbacks.
struct MediaContext
{
    const SdpMedia& remote;
    const SdpMedia& capability;
    const SdpSession& local;
};

/// @brief Pair a draft-building callback with its answer validator during unit migration.
struct MediaUnit
{
    bool (*negotiate)(const MediaContext&, SdpMedia&, std::string&);
    bool (*validate)(const SdpMedia&, const SdpMedia&, std::string&);
};

/// @brief Check for an active transport-wide sequence number extension.
bool HasTransportCc(const SdpMedia& media)
{
    return std::any_of(media.headerExtensions.begin(), media.headerExtensions.end(), [](const auto& ext) {
        return ext.direction != MediaDirection::Inactive &&
            ext.uri == "http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01";
    });
}

/// @brief Select a compatible DTLS role and populate ICE and RTCP transport settings.
bool NegotiateTransport(const MediaContext& context, SdpMedia& media, std::string& error)
{
    const auto& [remote, capability, local] = context;
    const auto reject = [&](const char* value) { error = value; return false; };
    media.ice = capability.ice;
    media.dtls = capability.dtls;
    InheritTransport(media, local);
    if (!ValidCredentials(media.ice) || media.ice.candidates.empty() || !ValidDtls(media.dtls))
        return reject("Configure local ICE credentials, candidates and DTLS fingerprint first");
    const auto desired = media.dtls.setup;
    media.dtls.setup = desired == DtlsSetup::Active || desired == DtlsSetup::Passive ? desired :
        (remote.dtls.setup == DtlsSetup::Active ? DtlsSetup::Passive : DtlsSetup::Active);
    if (!DtlsAnswer(remote.dtls.setup, media.dtls.setup)) return reject("Offer DTLS role conflicts with the local role");
    media.rtcpMux = true;
    media.rtcpRsize = remote.rtcpRsize && capability.rtcpRsize;
    return true;
}

/// @brief Check that the negotiated extension permits receiving RTP stream identifiers.
bool CanReceiveRid(const SdpMedia& media)
{
    return std::any_of(media.headerExtensions.begin(), media.headerExtensions.end(),
        [](const auto& ext) {
            return ext.uri == kRidUri && CanReceive(ext.direction);
        });
}

/// @brief Answer an eligible video offer with the same two RIDs in receive order.
bool NegotiateSimulcast(const MediaContext& context, SdpMedia& media, std::string& error)
{
    const auto& remote = context.remote;
    if (media.media != "video" || media.direction != MediaDirection::RecvOnly ||
        !remote.HasAttribute("simulcast") || !CanReceiveRid(media)) return true;
    const auto ids = SimulcastRids(remote, "send");
    if (ids.empty())
    {
        error = "Expected two active simulcast send RIDs";
        return false;
    }
    for (const auto& id : ids) media.attributes.push_back({"rid", id + " recv"});
    media.attributes.push_back({"simulcast", "recv " + ids.front() + ";" + ids.back()});
    return true;
}

/// @brief Check the DTLS role and reduced-size RTCP choice against the offer.
bool ValidateTransport(const SdpMedia& offered, const SdpMedia& accepted, std::string& error)
{
    const auto reject = [&](const char* value) { error = value; return false; };
    if (!DtlsAnswer(offered.dtls.setup, accepted.dtls.setup)) return reject("Answer DTLS role does not complement the offer");
    if (accepted.rtcpRsize && !offered.rtcpRsize) return reject("Answer introduced reduced-size RTCP");
    return true;
}

/// @brief Require accepted simulcast RIDs to match the offered pair and negotiated extension.
bool ValidateSimulcast(const SdpMedia& offered, const SdpMedia& accepted, std::string& error)
{
    const auto reject = [&](const char* value) { error = value; return false; };
    if (accepted.HasAttribute("simulcast") || accepted.HasAttribute("rid"))
    {
        const auto rids = SimulcastRids(accepted, "recv");
        if (accepted.media != "video" || !CanReceiveRid(accepted) || rids.empty() ||
            rids != SimulcastRids(offered, "send"))
            return reject("Answer contains unoffered or unsupported simulcast RIDs");
    }
    return true;
}

/// @brief Drop transport-cc feedback when the sequence number extension is unavailable.
bool NegotiateFeedback(const MediaContext&, SdpMedia& media, std::string&)
{
    if (!HasTransportCc(media))
        for (auto& codec : media.codecs)
            codec.rtcpFeedback.erase(std::remove_if(codec.rtcpFeedback.begin(), codec.rtcpFeedback.end(),
                [](const auto& item) { return item.type == "transport-cc"; }), codec.rtcpFeedback.end());
    return true;
}

/// @brief Reject transport-cc feedback without an active sequence number extension.
bool ValidateFeedback(const SdpMedia&, const SdpMedia& accepted, std::string& error)
{
    if (HasTransportCc(accepted)) return true;
    const auto usesTransportCc = [](const auto& feedback) {
        return std::any_of(feedback.begin(), feedback.end(), [](const auto& item) { return item.type == "transport-cc"; });
    };
    for (const auto& codec : accepted.codecs)
        if (usesTransportCc(accepted.rtcpFeedback) || usesTransportCc(codec.rtcpFeedback))
        {
            error = "Transport feedback requires the transport-wide sequence extension";
            return false;
        }
    return true;
}

/// @brief Run transport, feedback and RID callbacks after the media units build the draft.
constexpr MediaUnit kLegacyUnits[] = {
    {NegotiateTransport, ValidateTransport},
    {NegotiateFeedback, ValidateFeedback},
    {NegotiateSimulcast, ValidateSimulcast},
};

/// @brief Check formats and direction before validating the accepted media capabilities.
bool ValidateMediaAnswer(const SdpMedia& offered, const SdpMedia& accepted, std::string& error)
{
    const auto reject = [&](const char* value) { error = value; return false; };
    for (const auto& format : accepted.fmts)
        if (std::find(offered.fmts.begin(), offered.fmts.end(), format) == offered.fmts.end())
            return reject("Answer introduced an RTP format");
    if (!Active(accepted))
    {
        if (accepted.direction != MediaDirection::Inactive) return reject("Rejected answer media must be inactive");
        return true;
    }
    if (!Active(offered) || !RtpMedia(offered)) return reject("Answer activated a rejected or unsupported m-line");
    if (!DirectionSubset(offered.direction, accepted.direction)) return reject("Answer direction exceeds the offer");
    for (const auto& unit : kLegacyUnits)
        if (!unit.validate(offered, accepted, error)) return false;
    return true;
}
} // namespace

bool NegotiateMedia(MediaProcess& process, const SdpMedia& remote, const SdpMedia& capability,
                    const SdpSession& local, SdpMedia& media, std::string& error)
{
    media.direction = AnswerDirection(remote.direction, capability.direction);
    if (!process.BuildAnswer(capability, media, error)) return false;
    if (media.codecs.empty())
    {
        media.direction = MediaDirection::Inactive;
        return true;
    }
    media.port = 9;
    media.conn = {"IN", "IP4", "0.0.0.0"};
    const MediaContext context{remote, capability, local};
    for (const auto& unit : kLegacyUnits)
        if (!unit.negotiate(context, media, error)) return false;
    if (CanSend(media.direction))
    {
        media.ssrcs = capability.ssrcs;
        media.ssrcGroups = capability.ssrcGroups;
        media.msids = capability.msids;
    }
    return true;
}

bool ResolveMedia(const MediaProcess& process, const SdpMedia& offeredMedia, const SdpMedia& selected,
                  SdpMedia& media, std::string& error)
{
    if (!ValidateMediaAnswer(offeredMedia, selected, error)) return false;
    media.bundleOnly = false;
    media.port = selected.port == 0 ? 0 : (media.port == 0 ? 9 : media.port);
    media.direction = Reverse(selected.direction);
    media.rtcpRsize = selected.rtcpRsize;
    if (!process.Apply(selected, media, error)) return false;
    if (media.port) media.dtls.setup = PeerRole(selected.dtls.setup);
    if (!selected.HasAttribute("simulcast"))
        media.attributes.erase(std::remove_if(media.attributes.begin(), media.attributes.end(),
            [](const auto& attr) { return attr.key == "rid" || attr.key == "simulcast"; }), media.attributes.end());
    if (!CanSend(media.direction))
    {
        media.ssrcs.clear(); media.ssrcGroups.clear(); media.msids.clear();
    }
    return true;
}
} // namespace sdp::negotiation
