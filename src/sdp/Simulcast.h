/**
 * @file Simulcast.h
 * @brief Helpers for two active RID streams on one RTP media section.
 */

#pragma once

#include "SdpMode.h"
#include <algorithm>

namespace sdp
{
/// @brief RTP header extension URI used to identify the encoding stream.
inline constexpr auto kRidUri = "urn:ietf:params:rtp-hdrext:sdes:rtp-stream-id";

/// @brief Return two unrestricted RIDs in simulcast order, or an empty list for unsupported declarations.
inline std::vector<std::string> SimulcastRids(const SdpMedia& media, const std::string& direction)
{
    std::string list;
    std::vector<std::string> declared;
    for (const auto& attr : media.attributes)
    {
        if (attr.key == "simulcast")
        {
            if (!list.empty() || attr.value.rfind(direction + " ", 0) != 0) return {};
            list = attr.value.substr(direction.size() + 1);
            if (list.empty()) return {};
        }
        if (attr.key == "rid") declared.push_back(attr.value);
    }
    const auto split = list.find(';');
    if (split == std::string::npos || declared.size() != 2) return {};
    std::vector<std::string> ids{list.substr(0, split), list.substr(split + 1)};
    if (ids.front() == ids.back()) return {};
    for (const auto& id : ids)
    {
        if (id.empty() || id.size() > 16 ||
            id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") != std::string::npos ||
            std::find(declared.begin(), declared.end(), id + " " + direction) == declared.end()) return {};
    }
    return ids;
}
}
