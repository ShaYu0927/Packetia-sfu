#ifndef PACKETIA_PROTOCOL_SIP_SIPSESSION_H_
#define PACKETIA_PROTOCOL_SIP_SIPSESSION_H_

#include "SipApplication.h"
#include "SipNonInviteServer.h"
#include "TcpSession.h"
#include "sip.h"

#include <map>
#include <memory>
#include <optional>
#include <string>

namespace sip
{

class SipSession : public itcp_sess::ISessionBase,
                   public std::enable_shared_from_this<SipSession>
{
public:
    using Ptr = std::shared_ptr<SipSession>;

    explicit SipSession(TcpConnection::Ptr conn, ApplicationHandler application_handler = {},
                        InviteHandler invite_handler = {}, std::shared_ptr<TaskScheduler> application_scheduler = {});
    ~SipSession();

    bool OnRead(TcpConnection::Ptr conn, BufferReader& buffer) override;
    void OnClosed(int reason) override;
    void Start() override;

private:
    enum class ConsumeResult
    {
        Consumed,
        NeedMore,
        Error
    };

    using InviteKey = SipRequestIdentity;
    using InviteTransactions = std::map<InviteKey, SipInviteServerTransaction>;

    ConsumeResult TryConsumeOne(BufferReader& buffer);
    bool ParseMessage(const char* data, size_t len, SipMessage& out);
    void Dispatch(SipMessage msg);
    void HandleNonInvite(const SipRequest& request, ApplicationMethod method);
    static std::optional<SipRequestIdentity> ParseRequestIdentity(const SipRequest& request);
    static std::string FormatApplicationResponse(const SipRequest& request, ApplicationResponse response,
                                                 std::string_view local_tag);
    void HandleInvite(SipRequest request);
    void HandleCancel(const SipRequest& request);
    void HandleAck(const SipRequest& request);
    void FinishInvite(const InviteKey& key, uint64_t id, ApplicationResponse response);
    void ArmInviteTimer(const InviteKey& key, SipInviteServerTransaction& transaction, uint32_t delay_ms);
    void ReleaseInvite(InviteTransactions::iterator entry);
    bool PostInviteEvent(InviteEvent event);
    static std::string FormatResponse(const SipRequest& req, int status_code, const std::string& reason,
                                      const std::string& extra_headers, const std::string& body,
                                      std::string_view local_tag);
    void SendResponse(const SipRequest& req, int status_code, const std::string& reason,
                      const std::string& extra_headers = "", const std::string& body = "",
                      std::string_view local_tag = "packetia-sip");
    void SendRaw(const std::string& data);

private:
    TcpConnection::Ptr conn_;
    ApplicationHandler application_handler_;
    std::shared_ptr<const InviteHandler> invite_handler_;
    std::shared_ptr<TaskScheduler> application_scheduler_;
    SipDialogStore dialogs_;
    InviteTransactions invites_;
    SipNonInviteServer non_invites_;
    TimeId non_invite_timer_ = 0;
};

} // namespace sip

#endif // PACKETIA_PROTOCOL_SIP_SIPSESSION_H_
