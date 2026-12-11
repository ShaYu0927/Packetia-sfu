#include "SipNonInviteServer.h"

#include "logger.h"

namespace sip
{
namespace
{
constexpr size_t kMaxTransactions = 256;
using State = SipNonInviteServerTransaction::State;
using Event = SipNonInviteServerTransaction::Event;

const char* ToString(State state)
{
    switch (state)
    {
    case State::Idle: return "Idle";
    case State::Trying: return "Trying";
    case State::Completed: return "Completed";
    case State::Terminated: return "Terminated";
    }
    return "Unknown";
}

const char* ToString(Event event)
{
    switch (event)
    {
    case Event::RequestReceived: return "request_received";
    case Event::FinalResponseReady: return "final_response_ready";
    case Event::RetentionExpired: return "retention_expired";
    case Event::TransportClosed: return "transport_closed";
    }
    return "unknown";
}

State AdvanceTransaction(SipNonInviteServerTransaction& transaction, ApplicationMethod method, Event event)
{
    const auto result = transaction.lifecycle.Dispatch(event);
    LOG_EVENT(BaseLogger::DEBUG, "sip_transaction_state", "SIP server transaction state",
        {{"transaction_id", transaction.id}, {"call_id", transaction.call_id}, {"cseq", transaction.cseq},
         {"sip_method", method == ApplicationMethod::Register ? "REGISTER" : "MESSAGE"},
         {"fsm_event", ToString(event)}, {"state_before", ToString(result.before)},
         {"state_after", ToString(result.after)}, {"accepted", result.Accepted()}});
    return result.after;
}
}

std::string SipNonInviteServer::Handle(const SipRequest& request, const SipRequestIdentity& identity,
                                       ApplicationMethod method, const ApplicationHandler& application,
                                       FormatResponse format)
{
    Expire();
    const SipNonInviteTransactionKey transaction_key{identity.sent_by, identity.branch, method};
    auto from = request.headers.get_one("From");
    auto to = request.headers.get_one("To");
    const auto existing = transactions_.find(transaction_key);
    if (existing != transactions_.end())
    {
        auto& transaction = existing->second;
        if (transaction.cseq != identity.cseq || transaction.call_id != identity.call_id ||
            transaction.request_uri != request.uri || transaction.from != from || transaction.to != to)
            return format(request, {400, "Bad Request"}, "packetia-sip");
        if (AdvanceTransaction(transaction, method, Event::RequestReceived) == State::Completed)
            return transaction.final_response;
        return {};
    }

    if (transactions_.size() >= kMaxTransactions)
        return format(request, {503, "Service Unavailable"}, "packetia-sip");

    auto& transaction = transactions_.try_emplace(transaction_key, identity, request,
        std::move(from), std::move(to)).first->second;
    AdvanceTransaction(transaction, method, Event::RequestReceived);
    auto response = Dispatch(transaction, request, method, application);
    std::string_view local_tag = "packetia-sip";
    if (transaction.dialog) local_tag = transaction.dialog->State().local_tag;
    transaction.final_response = format(request, std::move(response), local_tag);
    transaction.expires_at = Clock::now() + kCompletedRetention;
    AdvanceTransaction(transaction, method, Event::FinalResponseReady);
    return transaction.final_response;
}

ApplicationResponse SipNonInviteServer::Dispatch(SipNonInviteServerTransaction& transaction, const SipRequest& request,
                                                 ApplicationMethod method, const ApplicationHandler& application)
{
    const auto remote = ParseSipParty(transaction.from);
    const auto local = ParseSipParty(transaction.to);
    if (remote.uri.empty() || remote.tag.empty() || local.uri.empty()) return {400, "Bad Request"};

    transaction.dialog = dialogs_.Attach(transaction.call_id,
        {std::string(remote.tag), std::string(remote.uri), std::string(local.uri)},
        {SipDialogType::Virtual}, transaction.id, transaction.cseq, local.tag);
    if (!transaction.dialog) return {481, "Call/Transaction Does Not Exist"};

    auto& state = transaction.dialog->State();
    if (transaction.cseq < state.remote_cseq) return {500, "Server Internal Error"};
    state.remote_cseq = transaction.cseq;

    if (!application) return {};
    const auto content_type = request.headers.get_one("Content-Type");
    try
    {
        return application({method, request.uri, transaction.from, transaction.call_id, content_type,
                            request.body, &request.headers});
    }
    catch (...)
    {
        LOG_ERROR("SIP application handler failed");
        return {500, "Server Internal Error"};
    }
}

bool SipNonInviteServer::Expire()
{
    const auto now = Clock::now();
    for (auto it = transactions_.begin(); it != transactions_.end();)
    {
        if (it->second.expires_at > now)
        {
            ++it;
            continue;
        }
        Terminate(it->second, it->first.method, Event::RetentionExpired);
        it = transactions_.erase(it);
    }
    return !transactions_.empty();
}

void SipNonInviteServer::Clear()
{
    for (auto& [key, transaction] : transactions_)
        Terminate(transaction, key.method, Event::TransportClosed);
    transactions_.clear();
}

void SipNonInviteServer::Terminate(SipNonInviteServerTransaction& transaction, ApplicationMethod method,
                                   SipNonInviteServerTransaction::Event event)
{
    AdvanceTransaction(transaction, method, event);
    if (transaction.dialog) dialogs_.Release(*transaction.dialog);
}
}
