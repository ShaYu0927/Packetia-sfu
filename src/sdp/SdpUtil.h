/**
 * @file SdpUtil.h
 * @brief Generic SDP line parser and field decoders.
 */

#ifndef _SDP_UTIL_H_
#define _SDP_UTIL_H_

#include "SdpMode.h"

namespace sdp 
{

/// @brief Parse session fields and track the current media section while reading SDP.
class SdpParser
{
public:
    /// @brief Replace the session only after all input lines have parsed successfully.
    static bool Parse(const std::string& text, SdpSession& session, std::string& err);

private:
    /// @brief Dispatch fields in order and reject duplicate or misplaced session fields.
    static bool ParseLines(const std::vector<SdpLine>& lines, SdpSession& session, std::string& err);

    /// @brief Check that the protocol version is zero.
    static bool ParseVersion(const SdpLine& line, SdpSession& session, std::string& err);
    /// @brief Read the six origin fields and validate the numeric session ID and version.
    static bool ParseOrigin(const SdpLine& line, SdpSession& session, std::string& err);
    /// @brief Read a nonempty session name.
    static bool ParseSessionName(const SdpLine& line, SdpSession& session, std::string& err);
    /// @brief Store connection information at the current session or media scope.
    static bool ParseConnection(const SdpLine& line, SdpSession& session, SdpMedia* current_media, std::string& err);
    /// @brief Validate the unsigned start and stop times.
    static bool ParseTiming(const SdpLine& line, SdpSession& session, std::string& err);
    /// @brief Start a media section and preserve its port count and format order.
    static bool ParseMedia(const SdpLine& line, SdpSession& session, SdpMedia*& current_media, std::string& err);
    /// @brief Store the attribute in its scope and decode media format mappings.
    static bool ParseAttribute(const SdpLine& line, SdpSession& session, SdpMedia* current_media, std::string& err);
    /// @brief Extract the payload type, encoding, RTP clock rate and optional channel count.
    static bool ParseRtpMapValue(const std::string& value, SdpRtpMap& rtpmap, std::string& err);
    /// @brief Separate the payload type from its format parameter string.
    static bool ParseFmtpValue(const std::string& value, SdpFmtp& fmtp, std::string& err);

    /// @brief Split nonempty lines and retain original line numbers for diagnostics.
    static std::vector<SdpLine> SplitLines(const std::string& text);

    /// @brief Split an attribute at the first colon, preserving any later colons.
    static SdpAttribute SplitAttribute(const std::string& text);
};

} // namespace sdp


#endif /* _SDP_UTIL_H_ */
