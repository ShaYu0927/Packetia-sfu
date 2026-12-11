#pragma once

#include "Authenticator.h"
#include <functional>

namespace service::auth
{
// Each instance owns its nonce and must be used serially by its caller.
class DigestVerifier
{
public:
    using Clock = std::function<int64_t()>;
    using Ha1Lookup = std::function<std::optional<std::string>(std::string_view)>;

    DigestVerifier(std::string realm, uint32_t nonce_ttl_seconds, bool allow_legacy, Clock clock = {});
    std::string Challenge(bool stale = false, bool renew_used_nonce = false) const;
    AuthError Verify(const AuthRequest& request, const Ha1Lookup& lookup) const;
    const std::string& Realm() const { return realm_; }
    int64_t ExpiresAt() const { return issued_at_ + ttl_; }

private:
    const std::string realm_;
    const uint32_t ttl_;
    const bool allow_legacy_;
    const Clock clock_;
    mutable std::string nonce_;
    mutable int64_t issued_at_ = 0;
    mutable uint32_t last_nc_ = 0;
    mutable bool legacy_used_ = false;
};
}
