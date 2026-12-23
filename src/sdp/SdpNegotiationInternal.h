/**
 * @file SdpNegotiationInternal.h
 * @brief Shared direction, transport and validation rules for staged SDP exchanges.
 */

#pragma once

#include "SdpMode.h"

namespace sdp::negotiation
{
/// @brief Check whether the described endpoint may send media.
inline bool CanSend(MediaDirection direction)
{
    return direction == MediaDirection::SendRecv || direction == MediaDirection::SendOnly;
}

/// @brief Check whether the described endpoint may receive media.
inline bool CanReceive(MediaDirection direction)
{
    return direction == MediaDirection::SendRecv || direction == MediaDirection::RecvOnly;
}

/// @brief Combine independent send and receive permissions into one SDP direction.
inline MediaDirection Direction(bool send, bool receive)
{
    return send ? (receive ? MediaDirection::SendRecv : MediaDirection::SendOnly)
                : (receive ? MediaDirection::RecvOnly : MediaDirection::Inactive);
}

/// @brief Intersect local permissions with the reciprocal direction of the offer.
inline MediaDirection AnswerDirection(MediaDirection remote, MediaDirection local)
{
    return Direction(CanSend(local) && CanReceive(remote), CanReceive(local) && CanSend(remote));
}

/// @brief Express a media direction from the other endpoint's perspective.
inline MediaDirection Reverse(MediaDirection direction)
{
    return Direction(CanReceive(direction), CanSend(direction));
}

/// @brief Check whether each answer direction is permitted by the offer.
inline bool DirectionSubset(MediaDirection offer, MediaDirection answer)
{
    return (!CanSend(answer) || CanReceive(offer)) && (!CanReceive(answer) || CanSend(offer));
}
/// @brief Treat a zero-port bundle-only offer as eligible for negotiation.
inline bool Active(const SdpMedia& media) { return media.port != 0 || media.bundleOnly; }
/// @brief Identify the supported audio and video media kinds.
inline bool RtpMedia(const SdpMedia& media) { return media.media == "audio" || media.media == "video"; }

/// @brief Supply missing media transport fields from session defaults.
void InheritTransport(SdpMedia& media, const SdpSession& session);
/// @brief Check ICE username fragment and password lengths and character sets.
bool ValidCredentials(const IceParameters& ice);
/// @brief Require at least one fingerprint with an algorithm and value.
bool ValidDtls(const DtlsParameters& dtls);
/// @brief Normalize transport and extension directions and validate the media layout.
bool ValidateDescription(SdpSession& description, bool answer, bool allowEmpty, std::string& error);
/// @brief Check that established m-lines retain their MID, kind, protocol and position.
bool KeepsMediaOrder(const SdpSession& previous, const SdpSession& next);

/// @brief Prepare a local offer with stable media order and an updated BUNDLE group.
bool BuildOffer(const SdpSession& local, const SdpSession* current, SdpSession& result, std::string& error);
/// @brief Validate an answer and compute the effective offer, generating the answer first when local capabilities are supplied.
bool ResolveAnswer(const SdpSession& offer, SdpSession& answer, bool allowEmpty,
                   SdpSession& effectiveOffer, std::string& error,
                   const SdpSession* local = nullptr, bool singleCodec = false);

// Media operations only populate a candidate description. The caller owns commit/rollback.
class MediaProcess;
/// @brief Build one answer m-line using the matching local capability.
bool NegotiateMedia(MediaProcess& process, const SdpMedia& offered, const SdpMedia& capability,
                    const SdpSession& local, SdpMedia& answer, std::string& error);
/// @brief Check one answer m-line and update the corresponding pending offer section.
bool ResolveMedia(const MediaProcess& process, const SdpMedia& offered, const SdpMedia& answer,
                  SdpMedia& effective, std::string& error);
} // namespace sdp::negotiation
