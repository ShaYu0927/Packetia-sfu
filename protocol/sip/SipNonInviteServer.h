#pragma once

#include "SipProtocolState.h"

#include <chrono>
#include <map>

namespace sip
{
// Owned by one SIP TCP session and driven by its I/O scheduler.
class SipNonInviteServer
{
public:
    using FormatResponse = std::string (*)(const SipRequest&, ApplicationResponse, std::string_view);
    static constexpr std::chrono::milliseconds kCompletedRetention{500};

    explicit SipNonInviteServer(SipDialogStore& dialogs) : dialogs_(dialogs) {}
    SipNonInviteServer(const SipNonInviteServer&) = delete;
    SipNonInviteServer& operator=(const SipNonInviteServer&) = delete;

    std::string Handle(const SipRequest& request, const SipRequestIdentity& identity, ApplicationMethod method,
                       const ApplicationHandler& application, FormatResponse format);
    bool Expire();
    void Clear();

private:
    using Clock = std::chrono::steady_clock;
    ApplicationResponse Dispatch(SipNonInviteServerTransaction& transaction, const SipRequest& request,
                                 ApplicationMethod method, const ApplicationHandler& application);
    void Terminate(SipNonInviteServerTransaction& transaction, ApplicationMethod method,
                   SipNonInviteServerTransaction::Event event);

    SipDialogStore& dialogs_;
    std::map<SipNonInviteTransactionKey, SipNonInviteServerTransaction> transactions_;
};
}
