#pragma once

#include <cstdint>
#include <map>
#include <string>

namespace config
{
struct SipRegistrationOptions
{
    std::string realm = "packetia-sip";
    uint32_t default_expires_seconds = 3600;
    std::map<std::string, std::string, std::less<>> users; // Device ID to MD5 HA1.
};
}
