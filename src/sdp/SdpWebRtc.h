/**
 * @file SdpWebRtc.h
 * @brief WebRTC profile conversions used by the public SDP parser and serializer.
 */

#ifndef PACKETIA_SDP_WEBRTC_INTERNAL_H_
#define PACKETIA_SDP_WEBRTC_INTERNAL_H_

#include "SdpMode.h"

namespace sdp::detail
{
/// @brief Validate WebRTC session requirements and decode attributes into structured fields.
bool ParseWebRtcAttributes(const std::string& text, SdpSession& session, std::string& error);
/// @brief Rebuild SDP attributes from a copy of the structured WebRTC description.
SdpSession BuildWebRtcAttributes(const SdpSession& session);
}

#endif
