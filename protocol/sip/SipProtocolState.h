#pragma once

#include "SipApplication.h"
#include "StateController.h"
#include "TimeUtil.h"

#include <chrono>
#include <map>
#include <optional>
#include <set>
#include <tuple>

namespace sip
{
// 从顶层 Via、Call-ID 和 CSeq 取出的请求标识。INVITE 表使用这四个字段查找事务。
struct SipRequestIdentity
{
    std::string sent_by;
    std::string branch;
    std::string call_id;
    uint32_t cseq;

    bool operator<(const SipRequestIdentity& other) const
    {
        return std::tie(sent_by, branch, call_id, cseq) <
            std::tie(other.sent_by, other.branch, other.call_id, other.cseq);
    }
};

// 非 INVITE 服务端事务由顶层 Via 和请求方法定位，Call-ID 和 CSeq 用于复核。
struct SipNonInviteTransactionKey
{
    std::string sent_by;
    std::string branch;
    ApplicationMethod method;

    bool operator<(const SipNonInviteTransactionKey& other) const
    {
        return std::tie(sent_by, branch, method) < std::tie(other.sent_by, other.branch, other.method);
    }
};

// 同一个 Call-ID 下，按对端 tag 和双方 URI 区分信令会话。
struct SipSessionPeer
{
    std::string remote_tag;
    std::string remote_uri;
    std::string local_uri;

    bool operator<(const SipSessionPeer& other) const
    {
        return std::tie(remote_tag, remote_uri, local_uri) <
            std::tie(other.remote_tag, other.remote_uri, other.local_uri);
    }
};

enum class SipDialogType { Virtual, Invite };

struct SipDialogKey
{
    SipDialogType type;
    uint64_t id = 0; // Virtual Dialog 在同一信令会话内共用，INVITE 使用来电事务 ID。

    bool operator<(const SipDialogKey& other) const
    {
        return std::tie(type, id) < std::tie(other.type, other.id);
    }
};

struct SipDialog
{
    std::string local_tag;              // 本端响应的 To-tag。
    uint32_t remote_cseq;                // 已处理的最大入站 CSeq。
    std::set<uint64_t> transaction_ids;  // 仍关联到这个 Dialog 的事务 ID。
};

using SipDialogTable = std::map<SipDialogKey, SipDialog>;

// SIP 信令会话记录某一对端身份下的 Dialog，由所属 Call 持有。
struct SipSignalingSession
{
    SipDialogTable dialogs;
};

using SipSignalingSessionTable = std::map<SipSessionPeer, SipSignalingSession>;

struct SipCall
{
    SipSignalingSessionTable sessions;
};

using SipCallTable = std::map<std::string, SipCall, std::less<>>; // 以报文 Call-ID 为键。

// 事务持有三个层级的表引用，直到 Release 解除关联。
struct SipDialogRef
{
    SipCallTable::iterator call;
    SipSignalingSessionTable::iterator session;
    SipDialogTable::iterator position;
    uint64_t transaction_id;

    SipDialog& State() const { return position->second; }
};

uint64_t NextSipTransactionId();

// 一个 TCP 接入会话内，INVITE 和非 INVITE 事务共同使用的 Call 表。
class SipDialogStore
{
public:
    SipDialogStore() = default;
    SipDialogStore(const SipDialogStore&) = delete;
    SipDialogStore& operator=(const SipDialogStore&) = delete;

    std::optional<SipDialogRef> Attach(const std::string& call_id, SipSessionPeer peer, SipDialogKey key,
                                      uint64_t transaction_id, uint32_t cseq, std::string_view expected_tag = {});
    void Release(const SipDialogRef& ref);

private:
    SipCallTable calls_;
};

struct SipNonInviteServerTransaction
{
    enum class State { Idle, Trying, Completed, Terminated };
    enum class Event { RequestReceived, FinalResponseReady, RetentionExpired, TransportClosed };
    using Lifecycle = utils::StateController<State, Event, SipNonInviteServerTransaction>;

    SipNonInviteServerTransaction(const SipRequestIdentity& identity, const SipRequest& request,
                                  std::string from_header, std::string to_header);

    uint64_t id;
    std::string call_id;
    uint32_t cseq;
    std::string request_uri;
    std::string from;
    std::string to;
    std::optional<SipDialogRef> dialog;
    // 最终响应报文供 Completed 状态重发使用。
    std::string final_response;
    std::chrono::steady_clock::time_point expires_at = std::chrono::steady_clock::time_point::max();
    Lifecycle lifecycle;
};

struct SipInviteServerTransaction
{
    uint64_t id;
    SipRequest request;
    SipDialogRef dialog;
    std::optional<ApplicationResponse> final_response;
    TimeId timer = 0;       // 等待应用应答或失败响应 ACK 的定时器。
    bool announced = false; // 应用是否已收到来电事件。
};
}
