/**
 * @file SdpNegotiator.cpp
 * @brief Manage offer collisions, SDP origin versions and pending descriptions.
 */

#include "SdpNegotiator.h"
#include "SdpNegotiationInternal.h"
#include "Sdp.h"

#include <atomic>
#include <charconv>
#include <limits>
#include <utility>

namespace sdp
{
namespace
{
/// @brief Parse the entire origin field as an unsigned decimal value.
bool OriginNumber(const std::string& value, uint64_t& result)
{
    if (value.empty()) return false;
    const auto parsed = std::from_chars(value.data(), value.data() + value.size(), result);
    return parsed.ec == std::errc{} && parsed.ptr == value.data() + value.size();
}

/// @brief Require a stable session ID and a newer version when the remote description changes.
bool NewRemoteOrigin(const SdpOrigin& previous, const SdpOrigin& next,
                     const std::string& previousSdp, const std::string& nextSdp)
{
    uint64_t sessionId = 0, version = 0, nextVersion = 0;
    // Typed callers predating origin tracking may omit o=. Once a valid remote
    // origin is committed, unchanged descriptions may retain their version.
    if (!OriginNumber(previous.sess_id, sessionId) || !OriginNumber(previous.sess_version, version)) return true;
    return next.sess_id == previous.sess_id && OriginNumber(next.sess_version, nextVersion) &&
        (nextVersion > version || (nextVersion == version && nextSdp == previousSdp));
}
}

bool SdpNegotiator::Reject(const std::string& error)
{
    last_error_ = error;
    return false;
}

bool SdpNegotiator::SetLocalOrigin(SdpSession& local)
{
    if (origin_version_exhausted_) return Reject("SDP origin version is exhausted");
    auto& origin = local.origin;
    uint64_t version = next_origin_version_;
    if (local_origin_id_.empty() && !origin.sess_version.empty())
    {
        const auto parsed = std::from_chars(origin.sess_version.data(), origin.sess_version.data() + origin.sess_version.size(), version);
        if (parsed.ec != std::errc{} || parsed.ptr != origin.sess_version.data() + origin.sess_version.size())
            return Reject("Invalid local SDP origin version");
    }
    if (local_origin_id_.empty())
    {
        static std::atomic<uint64_t> nextId{1};
        local_origin_id_ = origin.sess_id.empty() ? std::to_string(nextId.fetch_add(1)) : origin.sess_id;
    }
    origin.sess_id = local_origin_id_;
    origin.sess_version = std::to_string(version);
    if (origin.username.empty()) origin.username = "-";
    if (origin.net_type.empty()) origin.net_type = "IN";
    if (origin.addr_type.empty()) origin.addr_type = "IP4";
    if (origin.unicast_address.empty()) origin.unicast_address = "0.0.0.0";
    origin_version_exhausted_ = version == std::numeric_limits<uint64_t>::max();
    if (!origin_version_exhausted_) next_origin_version_ = version + 1;
    return true;
}

bool SdpNegotiator::CreateOffer(const SdpSession& local, SdpSession& offer)
{
    if (state_ != SdpNegotiationState::Stable) return Reject("Another offer/answer transaction is pending");
    SdpSession result;
    std::string error;
    if (!negotiation::BuildOffer(local, has_current_ ? &current_.local : nullptr, result, error))
        return Reject(error);
    if (!SetLocalOrigin(result)) return false;
    auto pending = result;
    offer = result;
    wire_offer_ = std::move(result);
    pending_.local = std::move(pending);
    pending_ready_ = false;
    state_ = SdpNegotiationState::HaveLocalOffer;
    last_error_.clear();
    return true;
}

bool SdpNegotiator::ApplyOffer(const SdpSession& offer)
{
    if (state_ == SdpNegotiationState::HaveLocalOffer) return Reject("Offer collision: roll back the local offer first");
    auto normalized = offer;
    std::string error;
    if (!negotiation::ValidateDescription(normalized, false, has_current_, error)) return Reject(error);
    auto remoteSdp = Sdp::Serialize(normalized);
    if (has_current_ && !NewRemoteOrigin(current_.remote.origin, normalized.origin, current_.remote_sdp, remoteSdp))
        return Reject("Remote SDP origin must retain its session ID and advance its version when content changes");
    if (has_current_ && !negotiation::KeepsMediaOrder(current_.remote, normalized))
        return Reject("Reoffer must retain established m-line identities and order");
    auto wire = normalized;
    pending_.remote = std::move(normalized);
    wire_offer_ = std::move(wire);
    pending_.remote_sdp = std::move(remoteSdp);
    pending_.local = {};
    pending_ready_ = false;
    state_ = SdpNegotiationState::HaveRemoteOffer;
    last_error_.clear();
    return true;
}

bool SdpNegotiator::CreateAnswer(const SdpSession& local, SdpSession& answer, bool singleCodecPerMedia)
{
    if (state_ != SdpNegotiationState::HaveRemoteOffer) return Reject("Apply a remote offer before creating an answer");
    SdpSession result, remote;
    std::string error;
    if (!negotiation::ResolveAnswer(wire_offer_, result, has_current_, remote, error, &local, singleCodecPerMedia))
        return Reject(error);
    if (!SetLocalOrigin(result)) return false;
    answer = result;
    pending_.local = std::move(result);
    pending_.remote = std::move(remote);
    pending_ready_ = true;
    last_error_.clear();
    return true;
}

bool SdpNegotiator::ApplyAnswer(const SdpSession& answer)
{
    if (state_ != SdpNegotiationState::HaveLocalOffer || pending_ready_)
        return Reject("Create a local offer before applying one answer");
    auto normalized = answer;
    std::string error;
    SdpSession local;
    if (!negotiation::ResolveAnswer(wire_offer_, normalized, true, local, error)) return Reject(error);
    auto remoteSdp = Sdp::Serialize(normalized);
    if (has_current_ && !NewRemoteOrigin(current_.remote.origin, normalized.origin, current_.remote_sdp, remoteSdp))
        return Reject("Remote SDP origin must retain its session ID and advance its version when content changes");
    pending_.local = std::move(local);
    pending_.remote = std::move(normalized);
    pending_.remote_sdp = std::move(remoteSdp);
    pending_ready_ = true;
    last_error_.clear();
    return true;
}

bool SdpNegotiator::Commit() noexcept
{
    if (!pending_ready_) return false;
    current_ = std::move(pending_);
    has_current_ = true;
    Rollback();
    return true;
}

void SdpNegotiator::Rollback() noexcept
{
    pending_ = {};
    wire_offer_ = {};
    pending_ready_ = false;
    state_ = SdpNegotiationState::Stable;
    last_error_.clear();
}

} // namespace sdp
