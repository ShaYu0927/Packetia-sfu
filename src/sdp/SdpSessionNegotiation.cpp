/**
 * @file SdpSessionNegotiation.cpp
 * @brief Build and validate session descriptions across all media sections.
 */

#include "SdpNegotiationInternal.h"
#include "MediaProcessUnit.h"
#include "SdpCodec.h"

#include <algorithm>
#include <charconv>
#include <map>
#include <set>
#include <utility>

namespace sdp::negotiation
{
/// @brief Check whether a MID belongs to the BUNDLE group.
static bool HasMid(const BundleParameters& bundle, const std::string& mid)
{
    return std::find(bundle.mids.begin(), bundle.mids.end(), mid) != bundle.mids.end();
}

bool ValidCredentials(const IceParameters& ice)
{
    const auto valid = [](const std::string& value, size_t minimum)
    {
        return value.size() >= minimum && value.size() <= 256 &&
            value.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789+/") == std::string::npos;
    };
    return valid(ice.ufrag, 4) && valid(ice.pwd, 22);
}

bool ValidDtls(const DtlsParameters& dtls)
{
    return !dtls.fingerprints.empty() && std::all_of(dtls.fingerprints.begin(), dtls.fingerprints.end(),
        [](const auto& fingerprint) { return !fingerprint.algorithm.empty() && !fingerprint.value.empty(); });
}

/// @brief Compare DTLS roles and fingerprints independent of fingerprint order.
static bool SameDtls(const DtlsParameters& a, const DtlsParameters& b)
{
    return a.setup == b.setup && a.fingerprints.size() == b.fingerprints.size() &&
        std::is_permutation(a.fingerprints.begin(), a.fingerprints.end(), b.fingerprints.begin(),
            [](const auto& x, const auto& y) { return x.algorithm == y.algorithm && x.value == y.value; });
}

void InheritTransport(SdpMedia& media, const SdpSession& session)
{
    if (media.ice.ufrag.empty()) media.ice.ufrag = session.ice.ufrag;
    if (media.ice.pwd.empty()) media.ice.pwd = session.ice.pwd;
    if (media.ice.candidates.empty()) media.ice.candidates = session.ice.candidates;
    media.ice.iceLite = media.ice.iceLite || session.ice.iceLite;
    if (media.dtls.fingerprints.empty()) media.dtls.fingerprints = session.dtls.fingerprints;
    if (media.dtls.setup == DtlsSetup::Unspecified) media.dtls.setup = session.dtls.setup;
}

bool ValidateDescription(SdpSession& description, bool answer, bool allowEmpty, std::string& error)
{
    const auto reject = [&](const char* value) { error = value; return false; };
    if (description.type != (answer ? SdpType::Answer : SdpType::Offer) || description.medias.empty())
        return reject("Expected a normalized offer/answer with media descriptions");
    description.profile = SdpProfile::WebRtc;
    std::set<std::string> mids;
    const SdpMedia* transport = nullptr;
    size_t active = 0;
    for (auto& media : description.medias)
    {
        if (media.mid.empty() || media.mid.find_first_of(" \t\r\n") != std::string::npos ||
            !mids.insert(media.mid).second || media.fmts.empty() ||
            media.port < 0 || media.port > 65535 || media.portCount != 1)
            return reject("Invalid or duplicate mid, media port or formats");
        if (media.direction != MediaDirection::SendRecv && media.direction != MediaDirection::SendOnly &&
            media.direction != MediaDirection::RecvOnly && media.direction != MediaDirection::Inactive)
            return reject("Invalid media direction");
        if (media.bundleOnly && (answer || media.port != 0 || !HasMid(description.bundle, media.mid)))
            return reject("Invalid bundle-only media");
        if (!Active(media)) continue;
        if (!RtpMedia(media))
        {
            if (answer) return reject("Only RTP media can be accepted");
            continue; // Unknown offered media are preserved as rejected m-lines.
        }
        if (media.proto != "UDP/TLS/RTP/SAVPF" || !media.rtcpMux)
            return reject("Only UDP DTLS-SRTP with rtcp-mux is supported");
        if (!description.bundle.mids.empty() && !HasMid(description.bundle, media.mid))
            return reject("All active RTP media must share the BUNDLE transport");
        InheritTransport(media, description);
        if (!ValidCredentials(media.ice)) return reject("Invalid ICE credentials");
        if (!ValidDtls(media.dtls) || (media.dtls.setup != DtlsSetup::Active && media.dtls.setup != DtlsSetup::Passive &&
            (answer || media.dtls.setup != DtlsSetup::ActPass)))
            return reject("Missing fingerprint or unsupported DTLS setup role");
        if (transport && (media.ice.ufrag != transport->ice.ufrag || media.ice.pwd != transport->ice.pwd ||
            !SameDtls(media.dtls, transport->dtls)))
            return reject("BUNDLE media must use identical transport parameters");
        transport = &media;
        ++active;
        std::set<int> formats, codecs, extensions;
        for (const auto& format : media.fmts)
        {
            int pt = -1;
            const auto parsed = std::from_chars(format.data(), format.data() + format.size(), pt);
            if (parsed.ec != std::errc{} || parsed.ptr != format.data() + format.size() ||
                pt < 0 || pt > 127 || (pt >= 64 && pt <= 95) || format != std::to_string(pt) || !formats.insert(pt).second)
                return reject("Invalid or duplicate RTP format in m= line");
        }
        for (const auto& codec : media.codecs)
            if (!formats.count(codec.payloadType) || codec.encodingName.empty() || codec.clockRate <= 0 ||
                codec.channels < 0 || !codecs.insert(codec.payloadType).second)
                return reject("Invalid RTP codec or payload type");
        if (formats != codecs) return reject("Every active RTP format needs a codec description");
        for (auto& extension : media.headerExtensions)
        {
            if (extension.id < 1 || extension.id > 255 || extension.uri.empty() || !extensions.insert(extension.id).second)
                return reject("Invalid or duplicate RTP header extension");
            if (extension.direction != MediaDirection::SendRecv && extension.direction != MediaDirection::SendOnly &&
                extension.direction != MediaDirection::RecvOnly && extension.direction != MediaDirection::Inactive)
                return reject("Invalid RTP header extension direction");
            // Browsers commonly omit extmap direction on one-way media.
            // Extensions can only flow in directions enabled by that m-line.
            extension.direction = Direction(CanSend(extension.direction) && CanSend(media.direction),
                CanReceive(extension.direction) && CanReceive(media.direction));
        }
    }
    std::set<std::string> bundled;
    for (const auto& mid : description.bundle.mids)
        if (!mids.count(mid) || !bundled.insert(mid).second) return reject("BUNDLE references an unknown or duplicate mid");
    if ((!allowEmpty && active == 0) || (active > 1 && description.bundle.mids.empty()))
        return reject("Expected one RTP transport (use BUNDLE for multiple media)");
    return true;
}

/// @brief Check payload types, MID extensions, extension IDs and SSRCs shared across BUNDLE.
static bool ValidBundlePayloads(const SdpSession& description, std::string& error)
{
    std::map<int, std::pair<const SdpMedia*, const RtpCodecParameters*>> payloads;
    std::map<int, std::string> extensions;
    std::set<uint32_t> ssrcs;
    for (const auto& media : description.medias)
    {
        if (!Active(media)) continue;
        for (const auto& codec : media.codecs)
        {
            const auto found = payloads.emplace(codec.payloadType, std::make_pair(&media, &codec));
            if (found.second) continue;
            const auto& previous = *found.first->second.second;
            if (!SdpCodec::SameFormat(previous, codec))
            { error = "Shared BUNDLE payload types must identify the same RTP format"; return false; }
            const auto hasMid = [](const SdpMedia& item)
            {
                return item.direction == MediaDirection::Inactive ||
                    std::any_of(item.headerExtensions.begin(), item.headerExtensions.end(), [&](const auto& extension)
                    {
                        return extension.uri == "urn:ietf:params:rtp-hdrext:sdes:mid" && extension.id <= 14 &&
                            (!CanSend(item.direction) || CanSend(extension.direction)) &&
                            (!CanReceive(item.direction) || CanReceive(extension.direction));
                    });
            };
            if (!hasMid(*found.first->second.first) || !hasMid(media))
            { error = "Shared BUNDLE payload types require a negotiated MID extension"; return false; }
        }
        for (const auto& extension : media.headerExtensions)
        {
            const auto found = extensions.emplace(extension.id, extension.uri);
            if (!found.second && found.first->second != extension.uri)
            { error = "BUNDLE header extension IDs must identify the same URI"; return false; }
        }
        for (const auto& source : media.ssrcs)
            if (!ssrcs.insert(source.ssrc).second)
            { error = "SSRCs must be unique across accepted BUNDLE media"; return false; }
    }
    return true;
}

/// @brief Compare the MID, media kind and transport protocol of two m-lines.
static bool SameMediaIdentity(const SdpMedia& a, const SdpMedia& b)
{
    return a.mid == b.mid && a.media == b.media && a.proto == b.proto;
}

bool KeepsMediaOrder(const SdpSession& previous, const SdpSession& next)
{
    if (next.medias.size() < previous.medias.size()) return false;
    for (size_t index = 0; index < previous.medias.size(); ++index)
        if (!SameMediaIdentity(previous.medias[index], next.medias[index])) return false;
    return true;
}

/// @brief Set the WebRTC profile and supply missing session and connection defaults.
static void SessionDefaults(SdpSession& session)
{
    session.profile = SdpProfile::WebRtc;
    if (session.session_name.empty()) session.session_name = "-";
    if (session.timing.empty()) session.timing = "0 0";
    if (session.connection.empty()) session.connection = "IN IP4 0.0.0.0";
    if (session.conn.address.empty()) session.conn = {"IN", "IP4", "0.0.0.0"};
}

bool BuildOffer(const SdpSession& local, const SdpSession* current, SdpSession& result, std::string& error)
{
    const auto reject = [&](const char* value) { error = value; return false; };
    result = local;
    result.type = SdpType::Offer;
    SessionDefaults(result);
    std::set<std::string> mids;
    for (auto& media : result.medias)
    {
        if (media.mid.empty() || !mids.insert(media.mid).second) return reject("Local offers require unique explicit mids");
        if (!Active(media)) media.direction = MediaDirection::Inactive;
        if (media.fmts.empty())
            for (const auto& codec : media.codecs) media.fmts.push_back(std::to_string(codec.payloadType));
    }
    if (current)
    {
        // RFC 3264 keeps established m-line positions stable across reoffers.
        // Omitted MIDs pause without stopping the browser's transceiver.
        std::vector<SdpMedia> ordered;
        const auto transport = std::find_if(result.medias.begin(), result.medias.end(),
            [](const auto& media) { return Active(media) && RtpMedia(media); });
        for (const auto& previous : current->medias)
        {
            const auto replacement = std::find_if(result.medias.begin(), result.medias.end(),
                [&](const auto& media) { return media.mid == previous.mid; });
            if (replacement != result.medias.end())
            {
                if (!SameMediaIdentity(previous, *replacement)) return reject("An established mid cannot change media kind or protocol");
                ordered.push_back(*replacement);
            }
            else
            {
                auto paused = previous;
                paused.bundleOnly = false; paused.direction = MediaDirection::Inactive;
                // An omitted line still shares the new offer's transport role.
                if (transport != result.medias.end())
                {
                    paused.ice = transport->ice;
                    paused.dtls = transport->dtls;
                }
                else
                {
                    if (!result.ice.ufrag.empty()) paused.ice = result.ice;
                    if (!result.dtls.fingerprints.empty()) paused.dtls = result.dtls;
                }
                InheritTransport(paused, result);
                ordered.push_back(std::move(paused));
            }
        }
        for (const auto& media : result.medias)
            if (std::none_of(current->medias.begin(), current->medias.end(),
                    [&](const auto& previous) { return previous.mid == media.mid; })) ordered.push_back(media);
        result.medias = std::move(ordered);
    }
    std::set<std::string> bundled;
    for (const auto& mid : result.bundle.mids)
        if (!bundled.insert(mid).second || std::none_of(result.medias.begin(), result.medias.end(),
                [&](const auto& media) { return media.mid == mid; })) return reject("Invalid local BUNDLE mids");
    result.bundle.mids.clear();
    // Rebuild BUNDLE from the active RTP lines after reordering and rejection.
    const auto active = std::count_if(result.medias.begin(), result.medias.end(), [](const auto& media) { return Active(media) && RtpMedia(media); });
    if (active > 1 || !bundled.empty() || (current && !current->bundle.mids.empty()))
        for (const auto& media : result.medias)
            if (Active(media) && RtpMedia(media)) result.bundle.mids.push_back(media.mid);
    return ValidateDescription(result, false, current != nullptr, error) && ValidBundlePayloads(result, error);
}

/// @brief Match local capabilities by MID before falling back to media kind.
static bool BuildAnswer(const SdpSession& offer, const SdpSession& local, std::vector<MediaProcess>& processes,
                        SdpSession& result, std::string& error)
{
    std::set<std::string> mids, kinds;
    for (const auto& capability : local.medias)
        if (capability.mid.empty() ? !kinds.insert(capability.media).second : !mids.insert(capability.mid).second)
            { error = "Duplicate local media capability"; return false; }
    result = local;
    result.type = SdpType::Answer;
    result.medias.clear();
    result.bundle.mids.clear();
    SessionDefaults(result);
    for (size_t i = 0; i < offer.medias.size(); ++i)
    {
        const auto& remote = offer.medias[i];
        SdpMedia media;
        media.mid = remote.mid; media.media = remote.media; media.proto = remote.proto;
        media.fmts = remote.fmts;
        media.direction = MediaDirection::Inactive;
        auto capability = std::find_if(local.medias.begin(), local.medias.end(),
            [&](const auto& item) { return item.mid == remote.mid; });
        // A named capability takes precedence over a kind-wide fallback, even
        // when it explicitly rejects the m-line with port=0.
        if (capability == local.medias.end())
            capability = std::find_if(local.medias.begin(), local.medias.end(),
                [&](const auto& item) { return item.mid.empty() && item.media == remote.media; });
        if (Active(remote) && RtpMedia(remote) && capability != local.medias.end() &&
            capability->media == remote.media && (capability->mid.empty() || Active(*capability)))
        {
            if (!NegotiateMedia(processes[i], remote, *capability, result, media, error)) return false;
            if (Active(media)) result.dtls = media.dtls;
        }
        result.medias.push_back(std::move(media));
    }
    for (const auto& mid : offer.bundle.mids)
        if (std::any_of(result.medias.begin(), result.medias.end(),
                [&](const auto& media) { return media.mid == mid && Active(media); })) result.bundle.mids.push_back(mid);
    return true;
}

bool ResolveAnswer(const SdpSession& offer, SdpSession& answer, bool allowEmpty,
                   SdpSession& effectiveOffer, std::string& error, const SdpSession* local, bool singleCodec)
{
    std::vector<MediaProcess> processes;
    processes.reserve(offer.medias.size());
    for (const auto& media : offer.medias)
        if (!processes.emplace_back(singleCodec).ReadSdp(media, error)) return false;
    if (local && !BuildAnswer(offer, *local, processes, answer, error)) return false;
    if (!ValidateDescription(answer, true, allowEmpty, error)) return false;
    const auto reject = [&](const char* value) { error = value; return false; };
    if (offer.medias.size() != answer.medias.size() || !KeepsMediaOrder(offer, answer))
        return reject("Answer must retain offered m-line identities and order");
    for (const auto& mid : answer.bundle.mids)
        if (!HasMid(offer.bundle, mid)) return reject("Answer introduced a BUNDLE mid");
    if (!ValidBundlePayloads(answer, error)) return false;

    // Keep the offerer's own sources and transport while projecting accepted capabilities.
    effectiveOffer = offer;
    effectiveOffer.bundle = answer.bundle;
    for (size_t i = 0; i < offer.medias.size(); ++i)
    {
        auto& media = effectiveOffer.medias[i];
        if (!ResolveMedia(processes[i], offer.medias[i], answer.medias[i], media, error)) return false;
        if (media.port) effectiveOffer.dtls.setup = media.dtls.setup;
    }
    return true;
}
} // namespace sdp::negotiation
