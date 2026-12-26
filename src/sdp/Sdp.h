/**
 * @file Sdp.h
 * @brief Public SDP parsing, codec assignment and serialization APIs.
 */

#ifndef _SDP_H_
#define _SDP_H_

#include "SdpMode.h"


namespace sdp {


/// @brief Classify syntax and field errors reported during parsing.
enum class SdpErrorCode
{
    None = 0,
    InvalidSyntax,
    InvalidVersion,
    InvalidOrigin,
    InvalidSessionName,
    InvalidConnection,
    InvalidTiming,
    InvalidMedia,
    InvalidAttribute,
    UnsupportedField,
};

/// @brief Carry the parsed session or diagnostics for a failed parse.
struct SdpParseResult
{
    bool ok = false;
    SdpSession session;
    SdpErrorCode code = SdpErrorCode::None;
    size_t line = 0;
    std::string message;
};

/// @brief Convert between SDP text and the session model for a chosen profile.
class Sdp
{
public:
    /// @brief Parse a session and return its description or an error code and message.
    static SdpParseResult Parse(const std::string& text, SdpProfile profile = SdpProfile::Generic);
    /// @brief Parse a signaled description, replacing output only on success.
    static bool Parse(const std::string& text, SdpProfile profile, SdpType type, SdpSession& output, std::string& error);
    /// @brief Validate codecs and synchronize payload order, format mappings and parameters.
    static void SetCodecs(SdpMedia& media, std::vector<RtpCodecParameters> codecs);
    /// @brief Serialize the session and its ordered media sections using the selected profile.
    static std::string Serialize(const SdpSession& session);
};

}


#endif /* _SDP_H_ */
