#include "SipProtocolState.h"

#include <atomic>
#include <utility>

namespace sip
{
namespace
{
std::atomic<uint64_t> next_virtual_dialog_id{1};
std::atomic<uint64_t> next_transaction_id{1};
}

uint64_t NextSipTransactionId()
{
    return next_transaction_id.fetch_add(1, std::memory_order_relaxed);
}

SipNonInviteServerTransaction::SipNonInviteServerTransaction(const SipRequestIdentity& identity,
    const SipRequest& request, std::string from_header, std::string to_header)
    : id(NextSipTransactionId()), call_id(identity.call_id), cseq(identity.cseq), request_uri(request.uri),
      from(std::move(from_header)), to(std::move(to_header)),
      lifecycle(*this, State::Idle, {
          Lifecycle::On(State::Idle, Event::RequestReceived, State::Trying),
          Lifecycle::Stay(State::Trying, Event::RequestReceived),
          Lifecycle::On(State::Trying, Event::FinalResponseReady, State::Completed),
          Lifecycle::Stay(State::Completed, Event::RequestReceived),
          Lifecycle::On(State::Completed, Event::RetentionExpired, State::Terminated),
          Lifecycle::On(State::Trying, Event::TransportClosed, State::Terminated),
          Lifecycle::On(State::Completed, Event::TransportClosed, State::Terminated),
      })
{
}

std::optional<SipDialogRef> SipDialogStore::Attach(const std::string& call_id, SipSessionPeer peer, SipDialogKey key,
                                                 uint64_t transaction_id, uint32_t cseq,
                                                 std::string_view expected_tag)
{
    if (!expected_tag.empty())
    {
        const auto call = calls_.find(call_id);
        if (call == calls_.end()) return {};
        const auto session = call->second.sessions.find(peer);
        if (session == call->second.sessions.end()) return {};
        const auto dialog = session->second.dialogs.find(key);
        if (dialog == session->second.dialogs.end() || dialog->second.local_tag != expected_tag) return {};
        dialog->second.transaction_ids.insert(transaction_id);
        return SipDialogRef{call, session, dialog, transaction_id};
    }

    const auto call = calls_.try_emplace(call_id).first;
    const auto session = call->second.sessions.try_emplace(std::move(peer)).first;
    auto& dialogs = session->second.dialogs;
    auto dialog = dialogs.find(key);
    if (dialog == dialogs.end())
    {
        std::string tag;
        if (key.type == SipDialogType::Virtual)
            tag = "packetia-sip-v-" + std::to_string(next_virtual_dialog_id.fetch_add(1, std::memory_order_relaxed));
        else
            tag = "packetia-sip-" + std::to_string(key.id);
        dialog = dialogs.emplace(key, SipDialog{std::move(tag), cseq}).first;
    }
    dialog->second.transaction_ids.insert(transaction_id);
    return SipDialogRef{call, session, dialog, transaction_id};
}

void SipDialogStore::Release(const SipDialogRef& ref)
{
    auto& transactions = ref.State().transaction_ids;
    transactions.erase(ref.transaction_id);
    if (!transactions.empty()) return;
    auto& dialogs = ref.session->second.dialogs;
    dialogs.erase(ref.position);
    if (!dialogs.empty()) return;
    auto& sessions = ref.call->second.sessions;
    sessions.erase(ref.session);
    if (sessions.empty()) calls_.erase(ref.call);
}
}
