#pragma once

#include "DigestVerifier.h"
#include "SipApplication.h"
#include "SipRegistrationOptions.h"
#include <chrono>
#include <mutex>

namespace server
{
// A configured camera owns one current contact. The registrar outlives TCP sessions.
class SipRegistrar
{
public:
    explicit SipRegistrar(const config::SipRegistrationOptions& options);
    sip::ApplicationResponse Register(const sip::ApplicationRequest& request);

private:
    using Clock = std::chrono::steady_clock;

    struct Binding
    {
        std::string contact;
        Clock::time_point expires_at;
    };

    struct Device
    {
        Device(const std::string& credential, const std::string& realm);

        std::string ha1;
        service::auth::DigestVerifier digest;
        std::optional<Binding> binding;
        std::string call_id;
        uint32_t cseq = 0;
    };

    const uint32_t default_expires_seconds_;
    std::mutex mutex_;
    std::map<std::string, Device, std::less<>> devices_;
};
}
