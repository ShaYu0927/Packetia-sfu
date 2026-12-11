#ifndef PACKETIA_PROTOCOL_SIP_SIPAPPLICATION_H_
#define PACKETIA_PROTOCOL_SIP_SIPAPPLICATION_H_

#include "sip.h"

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

namespace sip
{

enum class ApplicationMethod { Register, Message };

struct ApplicationRequest
{
    ApplicationMethod method;
    std::string_view request_uri;
    std::string_view from;
    std::string_view call_id;
    std::string_view content_type;
    std::string_view body;
    const SipHeaders* headers = nullptr; // Borrowed for the duration of the application callback.
};

struct ApplicationResponse
{
    int status_code = 501;
    std::string reason = "Not Implemented";
    std::vector<SipHeader> headers;
};

using ApplicationHandler = std::function<ApplicationResponse(const ApplicationRequest&)>;

enum class InviteEventType { Incoming, Cancelled, TimedOut, TransportClosed };

// Returns whether the command was queued. SIP applies it only while the INVITE
// is pending. Only incoming events carry a reply command and offer fields.
using RejectInvite = std::function<bool(ApplicationResponse)>;

struct InviteEvent
{
    InviteEventType type;
    uint64_t id;
    std::string request_uri;
    std::string from;
    std::string call_id;
    std::string content_type;
    std::string body;
    RejectInvite reject;
};

using InviteHandler = std::function<void(InviteEvent)>;

} // namespace sip

#endif // PACKETIA_PROTOCOL_SIP_SIPAPPLICATION_H_
