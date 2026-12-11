#include "SipSession.h"

#include "logger.h"

#include <algorithm>
#include <charconv>
#include <cctype>
#include <cstdlib>
#include <sstream>
#include <utility>
#include <vector>

namespace sip
{
namespace
{
constexpr char kAllowHeader[] = "Allow: INVITE, ACK, CANCEL, BYE, OPTIONS, REGISTER, MESSAGE\r\n";
constexpr uint32_t kInviteDecisionTimeoutMs = 30'000;
constexpr uint32_t kInviteAckTimeoutMs = 64 * 500;
constexpr size_t kMaxInviteTransactions = 128;

std::string ToLower(std::string s)
{
    for (char& c : s)
    {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

void Trim(std::string& s)
{
    auto not_space = [](unsigned char c) { return !std::isspace(c); };
    while (!s.empty() && !not_space(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
    while (!s.empty() && !not_space(static_cast<unsigned char>(s.back()))) s.pop_back();
}

bool SplitOnce(const std::string& s, char delim, std::string& left, std::string& right)
{
    size_t pos = s.find(delim);
    if (pos == std::string::npos) return false;
    left = s.substr(0, pos);
    right = s.substr(pos + 1);
    return true;
}

int FindCrlfCrlf(const char* p, size_t n)
{
    for (size_t i = 0; i + 3 < n; ++i)
    {
        if (p[i] == '\r' && p[i + 1] == '\n' && p[i + 2] == '\r' && p[i + 3] == '\n')
        {
            return static_cast<int>(i);
        }
    }
    return -1;
}

bool ParseContentLengthFromHeader(const char* header, size_t header_len, size_t& out_len)
{
    out_len = 0;
    size_t i = 0;
    while (i < header_len)
    {
        size_t line_end = i;
        while (line_end + 1 < header_len && !(header[line_end] == '\r' && header[line_end + 1] == '\n'))
        {
            ++line_end;
        }

        size_t line_len = line_end > i ? line_end - i : 0;
        if (line_len == 0) break;

        std::string line(header + i, line_len);
        std::string key;
        std::string value;
        if (SplitOnce(line, ':', key, value))
        {
            Trim(key);
            Trim(value);
            key = ToLower(std::move(key));
            if (key == "content-length" || key == "l")
            {
                char* end = nullptr;
                unsigned long len = std::strtoul(value.c_str(), &end, 10);
                if (end == value.c_str()) return false;
                out_len = static_cast<size_t>(len);
                return true;
            }
        }

        i = line_end + 2;
    }
    return true;
}

std::vector<std::string> SplitLines(const std::string& header)
{
    std::vector<std::string> lines;
    size_t pos = 0;
    while (pos <= header.size())
    {
        size_t eol = header.find("\r\n", pos);
        if (eol == std::string::npos)
        {
            lines.push_back(header.substr(pos));
            break;
        }
        lines.push_back(header.substr(pos, eol - pos));
        pos = eol + 2;
    }
    return lines;
}

std::string HeaderOne(const SipHeaders& headers, const std::string& name)
{
    return headers.get_one(name);
}

std::string EnsureToTag(std::string to, std::string_view local_tag)
{
    if (!ParseSipParty(to).tag.empty()) return to;
    to += ";tag=";
    to += local_tag;
    return to;
}
} // namespace

SipSession::SipSession(TcpConnection::Ptr conn, ApplicationHandler application_handler,
                       InviteHandler invite_handler, std::shared_ptr<TaskScheduler> application_scheduler)
    : conn_(std::move(conn)), application_handler_(std::move(application_handler)),
      invite_handler_(invite_handler ? std::make_shared<const InviteHandler>(std::move(invite_handler)) : nullptr),
      application_scheduler_(std::move(application_scheduler)), non_invites_(dialogs_)
{
}

SipSession::~SipSession()
{
    LOG_INFO("SipSession destroyed, fd=", conn_ ? conn_->GetSocket() : -1);
}

void SipSession::Start()
{
    LOG_INFO("SipSession started, fd=", conn_ ? conn_->GetSocket() : -1);
}

void SipSession::OnClosed(int reason)
{
    if (non_invite_timer_) conn_->GetTaskScheduler()->RemoveTimer(non_invite_timer_);
    non_invite_timer_ = 0;
    non_invites_.Clear();
    while (!invites_.empty())
    {
        const auto entry = invites_.begin();
        const auto& transaction = entry->second;
        if (transaction.announced && !transaction.final_response)
            PostInviteEvent({InviteEventType::TransportClosed, transaction.id});
        ReleaseInvite(entry);
    }
    LOG_INFO("SipSession closed, fd=", conn_ ? conn_->GetSocket() : -1, " reason=", reason);
}

bool SipSession::OnRead(TcpConnection::Ptr conn, BufferReader& buffer)
{
    (void)conn;

    constexpr size_t kByteBudget = 256 * 1024;
    constexpr size_t kFrameBudget = 512;
    size_t processed_bytes = 0;
    size_t processed_frames = 0;

    while (buffer.ReadableBytes() > 0)
    {
        if (processed_bytes >= kByteBudget || processed_frames >= kFrameBudget) break;

        size_t before = buffer.ReadableBytes();
        auto result = TryConsumeOne(buffer);
        if (result == ConsumeResult::NeedMore) break;
        if (result == ConsumeResult::Error) return false;

        size_t after = buffer.ReadableBytes();
        if (after >= before) return false;
        processed_bytes += before - after;
        ++processed_frames;
    }

    return true;
}

SipSession::ConsumeResult SipSession::TryConsumeOne(BufferReader& buffer)
{
    size_t n = buffer.ReadableBytes();
    if (n == 0) return ConsumeResult::NeedMore;

    const char* p = buffer.Peek();
    int header_end = FindCrlfCrlf(p, n);
    if (header_end < 0)
    {
        constexpr size_t kMaxHeader = 32 * 1024;
        return n > kMaxHeader ? ConsumeResult::Error : ConsumeResult::NeedMore;
    }

    size_t header_len = static_cast<size_t>(header_end) + 4;
    size_t body_len = 0;
    if (!ParseContentLengthFromHeader(p, header_len, body_len)) return ConsumeResult::Error;

    constexpr size_t kMaxBody = 2 * 1024 * 1024;
    if (body_len > kMaxBody) return ConsumeResult::Error;

    size_t total = header_len + body_len;
    if (n < total) return ConsumeResult::NeedMore;

    SipMessage msg;
    if (!ParseMessage(p, total, msg)) return ConsumeResult::Error;

    Dispatch(std::move(msg));
    buffer.Retrieve(total);
    return ConsumeResult::Consumed;
}

bool SipSession::ParseMessage(const char* data, size_t len, SipMessage& out)
{
    std::string raw(data, len);
    size_t header_end = raw.find("\r\n\r\n");
    if (header_end == std::string::npos) return false;

    std::string header = raw.substr(0, header_end);
    std::string body = raw.substr(header_end + 4);
    auto lines = SplitLines(header);
    if (lines.empty() || lines.front().empty()) return false;

    const std::string& start = lines.front();
    if (start.find("SIP/2.0") == 0)
    {
        std::istringstream iss(start);
        SipResponse resp;
        iss >> resp.version >> resp.status_code;
        std::getline(iss, resp.reason_phrase);
        Trim(resp.reason_phrase);
        resp.body = std::move(body);
        out.type = SipMsgType::Response;
        out.msg = std::move(resp);
        return true;
    }

    std::istringstream iss(start);
    SipRequest req;
    iss >> req.method >> req.uri >> req.version;
    if (req.method.empty() || req.uri.empty() || req.version != "SIP/2.0") return false;

    for (size_t i = 1; i < lines.size(); ++i)
    {
        if (lines[i].empty()) continue;
        std::string key;
        std::string value;
        if (!SplitOnce(lines[i], ':', key, value)) continue;
        Trim(key);
        Trim(value);
        req.headers.add(std::move(key), std::move(value));
    }
    req.headers.build_index();
    req.body = std::move(body);

    out.type = SipMsgType::Request;
    out.msg = std::move(req);
    return true;
}

void SipSession::Dispatch(SipMessage msg)
{
    if (!msg.is_request())
    {
        const SipResponse& resp = std::get<SipResponse>(msg.msg);
        LOG_INFO("SIP response received, status=", resp.status_code, " reason=", resp.reason_phrase);
        return;
    }

    SipRequest& req = std::get<SipRequest>(msg.msg);
    LOG_INFO("SIP request received, method=", req.method, " uri=", req.uri);

    if (req.method == "ACK")
    {
        HandleAck(req);
        return;
    }

    if (req.method == "OPTIONS")
    {
        SendResponse(req, 200, "OK", std::string(kAllowHeader) + "Accept: application/sdp\r\n");
        return;
    }

    if (req.method == "CANCEL")
    {
        HandleCancel(req);
        return;
    }

    if (req.method == "BYE")
    {
        SendResponse(req, 200, "OK");
        return;
    }

    if (req.method == "INVITE")
    {
        HandleInvite(std::move(req));
        return;
    }

    if (req.method == "REGISTER")
    {
        HandleNonInvite(req, ApplicationMethod::Register);
        return;
    }

    if (req.method == "MESSAGE")
    {
        HandleNonInvite(req, ApplicationMethod::Message);
        return;
    }

    SendResponse(req, 501, "Not Implemented", kAllowHeader);
}

void SipSession::HandleNonInvite(const SipRequest& request, ApplicationMethod method)
{
    const auto key = ParseRequestIdentity(request);
    if (!key)
    {
        SendResponse(request, 400, "Bad Request");
        return;
    }

    const auto response = non_invites_.Handle(request, *key, method, application_handler_, FormatApplicationResponse);
    if (!non_invite_timer_)
    {
        non_invite_timer_ = conn_->GetTaskScheduler()->AddTimer([weak = weak_from_this()] {
            const auto session = weak.lock();
            if (!session) return false;
            if (session->non_invites_.Expire()) return true;
            session->non_invite_timer_ = 0;
            return false;
        }, SipNonInviteServer::kCompletedRetention.count());
    }
    SendRaw(response);
}

std::string SipSession::FormatApplicationResponse(const SipRequest& request, ApplicationResponse response,
                                                  std::string_view local_tag)
{
    if (response.status_code < 200 || response.status_code > 699 ||
        response.reason.find_first_of("\r\n") != std::string::npos)
    {
        LOG_ERROR("Invalid SIP application response, status=", response.status_code);
        response = {500, "Server Internal Error"};
    }

    std::string extra_headers = response.status_code == 501 ? kAllowHeader : "";
    for (const auto& header : response.headers)
    {
        if (header.name.empty() || header.name.find_first_not_of(
                "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-.!%*_+`'~") != std::string::npos ||
            header.value.find_first_of("\r\n") != std::string::npos)
        {
            return FormatResponse(request, 500, "Server Internal Error", "", "", local_tag);
        }
        extra_headers += header.name + ": " + header.value + "\r\n";
    }
    return FormatResponse(request, response.status_code, response.reason, extra_headers, "", local_tag);
}

std::optional<SipRequestIdentity> SipSession::ParseRequestIdentity(const SipRequest& request)
{
    const auto via = HeaderOne(request.headers, "Via");
    std::istringstream via_fields(via.substr(0, via.find_first_of(";,")));
    std::string protocol, sent_by;
    if (!(via_fields >> protocol >> sent_by) || ToLower(protocol) != "sip/2.0/tcp") return {};

    const auto top_via = via.substr(0, via.find(','));
    const auto first_parameter = top_via.find(';');
    if (first_parameter == std::string::npos) return {};
    std::istringstream parameters(top_via.substr(first_parameter + 1));
    std::string parameter, branch, name;
    while (std::getline(parameters, parameter, ';'))
    {
        if (!SplitOnce(parameter, '=', name, branch)) continue;
        Trim(name);
        if (ToLower(name) == "branch") break;
        branch.clear();
    }
    Trim(branch);
    if (branch.compare(0, 7, "z9hG4bK") != 0 || branch.size() == 7) return {};

    auto call_id = HeaderOne(request.headers, "Call-ID");
    std::istringstream cseq(HeaderOne(request.headers, "CSeq"));
    std::string number, method, trailing;
    if (call_id.empty() || !(cseq >> number >> method) || method != request.method || cseq >> trailing) return {};
    uint32_t sequence = 0;
    const auto end = number.data() + number.size();
    const auto result = std::from_chars(number.data(), end, sequence);
    if (result.ec != std::errc{} || result.ptr != end || sequence >= (1u << 31)) return {};
    return SipRequestIdentity{ToLower(sent_by), std::move(branch), std::move(call_id), sequence};
}

void SipSession::HandleInvite(SipRequest request)
{
    const auto key = ParseRequestIdentity(request);
    const auto from = HeaderOne(request.headers, "From");
    const auto to = HeaderOne(request.headers, "To");
    if (!key || from.empty() || to.empty())
    {
        SendResponse(request, 400, "Bad Request");
        return;
    }

    const auto existing = invites_.find(*key);
    if (existing != invites_.end())
    {
        const auto& response = existing->second.final_response;
        if (response) SendResponse(existing->second.request, response->status_code, response->reason,
                                   response->status_code == 501 ? kAllowHeader : "", "",
                                   existing->second.dialog.State().local_tag);
        else SendResponse(existing->second.request, 100, "Trying");
        return;
    }

    if (invites_.size() >= kMaxInviteTransactions)
    {
        SendResponse(request, 503, "Service Unavailable");
        return;
    }

    const auto id = NextSipTransactionId();
    InviteEvent event{InviteEventType::Incoming, id, request.uri, from,
        key->call_id, HeaderOne(request.headers, "Content-Type"), std::move(request.body)};
    const auto weak_session = weak_from_this();
    const auto weak_scheduler = conn_->GetTaskScheduler()->weak_from_this();
    event.reject = [weak_session, weak_scheduler, key = *key, id](ApplicationResponse response) {
        const auto scheduler = weak_scheduler.lock();
        return scheduler && scheduler->Post([weak_session, key, id, response = std::move(response)]() mutable {
            if (const auto session = weak_session.lock()) session->FinishInvite(key, id, std::move(response));
        });
    };

    const auto remote = ParseSipParty(from);
    const auto local = ParseSipParty(to);
    const auto dialog = dialogs_.Attach(key->call_id,
        {std::string(remote.tag), std::string(remote.uri), std::string(local.uri)},
        {SipDialogType::Invite, id}, id, key->cseq);
    auto& transaction = invites_.emplace(*key,
        SipInviteServerTransaction{id, std::move(request), *dialog, {}}).first->second;
    ArmInviteTimer(*key, transaction, kInviteDecisionTimeoutMs);
    SendResponse(transaction.request, 100, "Trying");
    if (conn_->IsClosed()) return;
    if (!invite_handler_) FinishInvite(*key, id, {});
    else
    {
        transaction.announced = PostInviteEvent(std::move(event));
        if (!transaction.announced) FinishInvite(*key, id, {503, "Service Unavailable"});
    }
}

void SipSession::HandleCancel(const SipRequest& request)
{
    const auto key = ParseRequestIdentity(request);
    const auto entry = key ? invites_.find(*key) : invites_.end();
    if (entry == invites_.end() || request.uri != entry->second.request.uri ||
        HeaderOne(request.headers, "From") != HeaderOne(entry->second.request.headers, "From") ||
        HeaderOne(request.headers, "To") != HeaderOne(entry->second.request.headers, "To"))
    {
        SendResponse(request, 481, "Call/Transaction Does Not Exist");
        return;
    }

    const auto id = entry->second.id;
    const bool pending = !entry->second.final_response;
    SendResponse(request, 200, "OK", "", "", entry->second.dialog.State().local_tag);
    if (pending && !conn_->IsClosed())
    {
        PostInviteEvent({InviteEventType::Cancelled, id});
        FinishInvite(*key, id, {487, "Request Terminated"});
    }
}

void SipSession::HandleAck(const SipRequest& request)
{
    const auto key = ParseRequestIdentity(request);
    const auto entry = key ? invites_.find(*key) : invites_.end();
    if (entry == invites_.end() || !entry->second.final_response ||
        HeaderOne(request.headers, "From") != HeaderOne(entry->second.request.headers, "From") ||
        HeaderOne(request.headers, "To") != EnsureToTag(HeaderOne(entry->second.request.headers, "To"),
                                                       entry->second.dialog.State().local_tag)) return;

    ReleaseInvite(entry);
}

void SipSession::FinishInvite(const InviteKey& key, uint64_t id, ApplicationResponse response)
{
    const auto entry = invites_.find(key);
    if (entry == invites_.end() || entry->second.id != id || entry->second.final_response) return;

    if (response.status_code < 400 || response.status_code > 699 || response.reason.find_first_of("\r\n") != std::string::npos)
    {
        LOG_ERROR("Invalid SIP INVITE response, status=", response.status_code);
        response = {500, "Server Internal Error"};
    }

    auto& transaction = entry->second;
    transaction.final_response = std::move(response);
    const auto& final = *transaction.final_response;
    ArmInviteTimer(key, transaction, kInviteAckTimeoutMs);
    SendResponse(transaction.request, final.status_code, final.reason, final.status_code == 501 ? kAllowHeader : "",
                 "", transaction.dialog.State().local_tag);
}

void SipSession::ArmInviteTimer(const InviteKey& key, SipInviteServerTransaction& transaction, uint32_t delay_ms)
{
    auto* scheduler = conn_->GetTaskScheduler();
    if (transaction.timer) scheduler->RemoveTimer(transaction.timer);
    transaction.timer = scheduler->AddTimer([weak = weak_from_this(), key, id = transaction.id] {
        const auto session = weak.lock();
        if (!session) return false;
        const auto entry = session->invites_.find(key);
        if (entry == session->invites_.end() || entry->second.id != id) return false;
        if (entry->second.final_response) session->ReleaseInvite(entry);
        else
        {
            session->PostInviteEvent({InviteEventType::TimedOut, id});
            session->FinishInvite(key, id, {480, "Temporarily Unavailable"});
        }
        return false;
    }, delay_ms);
}

void SipSession::ReleaseInvite(InviteTransactions::iterator entry)
{
    conn_->GetTaskScheduler()->RemoveTimer(entry->second.timer);
    dialogs_.Release(entry->second.dialog);
    invites_.erase(entry);
}

bool SipSession::PostInviteEvent(InviteEvent event)
{
    return invite_handler_ && application_scheduler_ &&
        application_scheduler_->Post([handler = invite_handler_, event = std::move(event)]() mutable {
            const auto reject = event.reject;
            try { (*handler)(std::move(event)); }
            catch (...)
            {
                LOG_ERROR("SIP application INVITE handler failed");
                if (reject) reject({500, "Server Internal Error"});
            }
        });
}

void SipSession::SendResponse(const SipRequest& req, int status_code, const std::string& reason,
                              const std::string& extra_headers, const std::string& body, std::string_view local_tag)
{
    SendRaw(FormatResponse(req, status_code, reason, extra_headers, body, local_tag));
}

std::string SipSession::FormatResponse(const SipRequest& req, int status_code, const std::string& reason,
                                      const std::string& extra_headers, const std::string& body,
                                      std::string_view local_tag)
{
    std::ostringstream oss;
    oss << "SIP/2.0 " << status_code << ' ' << reason << "\r\n";

    for (const auto& via : req.headers.get_all("Via"))
    {
        oss << "Via: " << via << "\r\n";
    }

    std::string from = HeaderOne(req.headers, "From");
    std::string to = HeaderOne(req.headers, "To");
    std::string call_id = HeaderOne(req.headers, "Call-ID");
    std::string cseq = HeaderOne(req.headers, "CSeq");

    if (!from.empty()) oss << "From: " << from << "\r\n";
    if (!to.empty()) oss << "To: " << (status_code == 100 ? to : EnsureToTag(to, local_tag)) << "\r\n";
    if (!call_id.empty()) oss << "Call-ID: " << call_id << "\r\n";
    if (!cseq.empty()) oss << "CSeq: " << cseq << "\r\n";

    oss << "Server: Packetia SIP Server\r\n";
    oss << extra_headers;
    oss << "Content-Length: " << body.size() << "\r\n";
    if (!body.empty()) oss << "Content-Type: application/sdp\r\n";
    oss << "\r\n";
    oss << body;

    return oss.str();
}

void SipSession::SendRaw(const std::string& data)
{
    if (!conn_ || data.empty()) return;
    if (conn_->Send(data.data(), static_cast<uint32_t>(data.size())) != TcpConnection::SendResult::Queued)
    {
        LOG_ERROR("SIP response could not be queued; closing connection");
        conn_->Disconnect();
    }
}

} // namespace sip
