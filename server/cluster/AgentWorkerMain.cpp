#include "LocalAgentWorker.h"
#include "WebSocketAgentRoomClient.h"
#ifdef PACKETIA_AGENT_ASR
#include "agent/VoiceAgentSession.h"
#endif
#include "AgentRpcConfig.h"
#include "agent_worker.grpc.pb.h"
#include "ControlHttpClient.h"
#include "logger.h"
#include <grpcpp/grpcpp.h>
#include <openssl/crypto.h>
#include <algorithm>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>

namespace
{
namespace ai = service::ai;
namespace rpc = packetia::agent::v1;
using Kind = ai::AgentWorkerEvent::Kind;

constexpr std::size_t kMaxTranscriptBytes = 4096;
constexpr auto kCustomerSupportTimeout = std::chrono::seconds(5);
volatile std::sig_atomic_t stopping = 0;
void StopSignal(int) { stopping = 1; }

unsigned SessionCapacity()
{
    const auto* setting = std::getenv("PACKETIA_AGENT_MAX_SESSIONS");
    if (!setting) return ai::rpc_config::kMaxWorkerSessions;
    const std::string_view value(setting);
    unsigned capacity = 0;
    const auto result = std::from_chars(value.data(), value.data() + value.size(), capacity);
    if (result.ec != std::errc{} || result.ptr != value.data() + value.size() ||
        !capacity || capacity > ai::rpc_config::kMaxWorkerSessions)
        throw std::invalid_argument("PACKETIA_AGENT_MAX_SESSIONS must be between 1 and 128");
    return capacity;
}

std::string RegistrationUrl()
{
    const auto* setting = std::getenv("PACKETIA_AGENT_CONTROL_URL");
    if (!setting || !*setting) return {};
    const std::string_view url(setting);
    constexpr std::string_view scheme = "http://";
    if (url.substr(0, scheme.size()) != scheme)
        throw std::invalid_argument("PACKETIA_AGENT_CONTROL_URL must use http://127.0.0.1:<port>");
    ai::rpc_config::RequireLoopbackAddress(url.substr(scheme.size()));
    return std::string(url) + ai::rpc_config::kRegistrationPath;
}

class WorkerService final : public rpc::AgentWorker::CallbackService,
                            public std::enable_shared_from_this<WorkerService>
{
    class Session final : public grpc::ServerBidiReactor<rpc::SessionJob, rpc::SessionJoined>,
                          public std::enable_shared_from_this<Session>
    {
    public:
        explicit Session(WorkerService& service) : service_(service) {}

        static Session* Start(WorkerService& service, bool authorized)
        {
            auto session = std::make_shared<Session>(service);
            session->rpc_lifetime_ = session;
            if (authorized) session->StartRead(&session->request_);
            else session->Complete({grpc::StatusCode::UNAUTHENTICATED, "Agent RPC token rejected"});
            return session.get();
        }

    private:
        void OnReadDone(bool ok) override
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (status_) return;
            if (!id_.empty())
            {
                unexpected_request_ = ok;
                StopRoom();
                return;
            }
            if (!ok || request_.session_id().empty() || request_.room_id().empty() ||
                request_.agent_id().empty() || request_.signaling_url().empty() || request_.join_token().empty())
            {
                Complete({grpc::StatusCode::INVALID_ARGUMENT, "Agent job is missing required fields"});
                return;
            }
            if (service_.asr_enabled_ && request_.audio_join_token().empty())
            {
                Complete({grpc::StatusCode::ABORTED, "agent_audio_token_missing"});
                return;
            }

            const auto status = service_.Claim(request_.session_id());
            if (!status.ok())
            {
                Complete(status);
                return;
            }
            id_ = std::move(*request_.mutable_session_id());
            ai::AgentWorkerJob job{id_, std::move(*request_.mutable_room_id()),
                std::move(*request_.mutable_agent_id()), std::move(*request_.mutable_signaling_url()),
                service_.asr_enabled_ ? std::move(*request_.mutable_audio_join_token()) :
                    std::move(*request_.mutable_join_token()), {}};
            if (!service_.worker_.StartSession(std::move(job), [weak = weak_from_this()](ai::AgentWorkerEvent event) {
                if (const auto session = weak.lock()) session->OnWorkerEvent(std::move(event));
            }))
            {
                Complete({grpc::StatusCode::UNAVAILABLE, "Worker is stopped"});
                return;
            }
            StartRead(&request_);
        }

        void OnWriteDone(bool ok) override
        {
            std::lock_guard<std::mutex> lock(mutex_);
            writing_ = false;
            if (status_) Finish(*status_);
            else if (!ok) StopRoom();
        }

        void OnCancel() override
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (status_) return;
            if (id_.empty()) Complete({grpc::StatusCode::CANCELLED, "Agent RPC cancelled"});
            else StopRoom();
        }

        void OnDone() override
        {
            if (!id_.empty()) service_.Release(id_);
            auto lifetime = std::move(rpc_lifetime_);
        }

        void OnWorkerEvent(ai::AgentWorkerEvent event)
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (status_) return;
            if (event.kind == Kind::Joined)
            {
                if (stop_requested_ || writing_) return;
                service_.MarkJoined(id_);
                joined_.set_participant_id(std::move(event.participant_id));
                writing_ = true;
                StartWrite(&joined_);
            }
            else if (unexpected_request_)
                Complete({grpc::StatusCode::INVALID_ARGUMENT, "Only one job is allowed per stream"});
            else if (event.kind == Kind::Failed)
                Complete({grpc::StatusCode::ABORTED, event.error});
            else Complete(grpc::Status::OK);
        }

        void StopRoom()
        {
            if (std::exchange(stop_requested_, true)) return;
            service_.Deactivate(id_);
            service_.worker_.StopSession(id_);
        }

        void Complete(grpc::Status status)
        {
            if (!id_.empty()) service_.Deactivate(id_);
            status_ = std::move(status);
            if (!writing_) Finish(*status_);
        }

        WorkerService& service_;
        std::shared_ptr<Session> rpc_lifetime_;
        std::mutex mutex_;
        std::string id_;
        rpc::SessionJob request_;
        rpc::SessionJoined joined_;
        std::optional<grpc::Status> status_;
        bool writing_ = false;
        bool stop_requested_ = false;
        bool unexpected_request_ = false;
    };

public:
    WorkerService(ai::AgentWorker& worker, std::string token,
                  std::unique_ptr<rpc::CustomerSupport::Stub> customer_support, bool asr_enabled,
                  unsigned capacity)
        : worker_(worker), token_(std::move(token)), customer_support_(std::move(customer_support)),
          asr_enabled_(asr_enabled), capacity_(capacity) {}

    void OnTranscript(const std::string& id, uint64_t turn_id, std::string text)
    {
        auto request = std::make_shared<rpc::CustomerMessage>();
        auto reply = std::make_shared<rpc::CustomerReply>();
        request->set_session_id(id);
        request->set_turn_id(turn_id);
        request->set_text(std::move(text));
        ForwardTranscript(request.get(), reply.get(), std::chrono::system_clock::time_point::max(),
            [request, reply](grpc::Status result) {
                if (!result.ok() && result.error_code() != grpc::StatusCode::CANCELLED)
                    std::clog << "Agent transcript delivery failed (gRPC " << result.error_code() << ")\n";
            });
    }

private:
    grpc::ServerBidiReactor<rpc::SessionJob, rpc::SessionJoined>* RunSession(
        grpc::CallbackServerContext* context) override
    {
        return Session::Start(*this, Authorized(*context));
    }

    grpc::ServerUnaryReactor* SubmitTranscript(grpc::CallbackServerContext* context,
        const rpc::CustomerMessage* request, rpc::CustomerReply* reply) override
    {
        auto* reactor = context->DefaultReactor();
        if (!Authorized(*context))
            reactor->Finish({grpc::StatusCode::UNAUTHENTICATED, "Agent RPC token rejected"});
        else
            ForwardTranscript(request, reply, context->deadline(),
                [reactor](grpc::Status result) { reactor->Finish(std::move(result)); });
        return reactor;
    }

    void ForwardTranscript(const rpc::CustomerMessage* request, rpc::CustomerReply* reply,
        std::chrono::system_clock::time_point deadline, std::function<void(grpc::Status)> complete)
    {
        grpc::Status status;
        if (request->session_id().empty() || !request->turn_id() ||
                 request->text().size() > kMaxTranscriptBytes ||
                 request->text().find_first_not_of(" \t\r\n") == std::string::npos)
            status = {grpc::StatusCode::INVALID_ARGUMENT, "Expected session_id, positive turn_id and transcript text"};
        else if (!customer_support_)
            status = {grpc::StatusCode::UNAVAILABLE, "Customer support service is not configured"};
        if (!status.ok())
        {
            complete(std::move(status));
            return;
        }

        auto call = std::make_shared<grpc::ClientContext>();
        call->set_deadline(std::min(deadline, std::chrono::system_clock::now() + kCustomerSupportTimeout));
        status = BeginTurn(request->session_id(), call);
        if (!status.ok())
        {
            complete(std::move(status));
            return;
        }
        customer_support_->async()->HandleCustomerMessage(call.get(), request, reply,
            [self = shared_from_this(), call, id = request->session_id(), complete = std::move(complete)]
            (grpc::Status result) {
                if (!self->EndTurn(id, call))
                    result = {grpc::StatusCode::CANCELLED, "Agent session ended"};
                else if (!result.ok())
                    result = {result.error_code(), "Customer support RPC failed"};
                complete(std::move(result));
            });
    }

    bool Authorized(const grpc::CallbackServerContext& context) const
    {
        const auto& metadata = context.client_metadata();
        const auto token = metadata.find(ai::rpc_config::kTokenHeader);
        return token != metadata.end() && token->second.size() == token_.size() &&
            CRYPTO_memcmp(token->second.data(), token_.data(), token_.size()) == 0;
    }

    grpc::Status Claim(const std::string& id)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (active_.size() >= capacity_)
            return {grpc::StatusCode::RESOURCE_EXHAUSTED, "Worker session capacity reached"};
        if (!active_.try_emplace(id).second)
            return {grpc::StatusCode::ALREADY_EXISTS, "Worker session already exists"};
        return grpc::Status::OK;
    }

    void Release(const std::string& id)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        active_.erase(id);
    }

    void MarkJoined(const std::string& id)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        active_.at(id).joined = true;
    }

    void Deactivate(const std::string& id)
    {
        std::shared_ptr<grpc::ClientContext> turn;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto& session = active_.at(id);
            session.joined = false;
            turn = std::move(session.turn);
        }
        if (turn) turn->TryCancel();
    }

    grpc::Status BeginTurn(const std::string& id, const std::shared_ptr<grpc::ClientContext>& call)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto session = active_.find(id);
        if (session == active_.end() || !session->second.joined)
            return {grpc::StatusCode::FAILED_PRECONDITION, "Agent session is not running"};
        if (session->second.turn)
            return {grpc::StatusCode::RESOURCE_EXHAUSTED, "Agent session already has a pending message"};
        session->second.turn = call;
        return grpc::Status::OK;
    }

    bool EndTurn(const std::string& id, const std::shared_ptr<grpc::ClientContext>& call)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto session = active_.find(id);
        if (session == active_.end() || session->second.turn != call) return false;
        session->second.turn.reset();
        return true;
    }

    struct ActiveSession
    {
        bool joined = false;
        std::shared_ptr<grpc::ClientContext> turn;
    };

    ai::AgentWorker& worker_;
    const std::string token_;
    const std::unique_ptr<rpc::CustomerSupport::Stub> customer_support_;
    const bool asr_enabled_;
    const unsigned capacity_;
    std::mutex mutex_;
    std::unordered_map<std::string, ActiveSession> active_;
};
}

int main(int argc, char** argv)
{
    if (argc > 2)
    {
        std::cerr << "Usage: " << argv[0] << " [127.0.0.1:PORT]\n";
        return 2;
    }
    std::signal(SIGINT, StopSignal);
    std::signal(SIGTERM, StopSignal);
    try
    {
        const std::string address = argc == 2 ? argv[1] : ai::rpc_config::kDefaultAddress;
        ai::rpc_config::RequireLoopbackAddress(address);
        auto token = ai::rpc_config::Token();
        const auto capacity = SessionCapacity();
        const auto registration = RegistrationUrl();
        std::unique_ptr<rpc::CustomerSupport::Stub> customer_support;
        if (const auto* target = std::getenv("PACKETIA_CUSTOMER_SUPPORT_ADDRESS"); target && *target)
        {
            ai::rpc_config::RequireLoopbackAddress(target);
            customer_support = rpc::CustomerSupport::NewStub(grpc::CreateChannel(target, grpc::InsecureChannelCredentials()));
        }
        auto& logger = InitializeLogger("agent-worker");
        std::weak_ptr<WorkerService> transcript_service;
        std::shared_ptr<ai::AgentRoomClient> room_client;
        const auto* asr_target = std::getenv("PACKETIA_AGENT_ASR_ADDRESS");
        const bool asr_enabled = asr_target && *asr_target;
        if (asr_enabled)
        {
#ifdef PACKETIA_AGENT_ASR
            ai::rpc_config::RequireLoopbackAddress(asr_target);
            if (!customer_support) throw std::runtime_error("Agent ASR requires PACKETIA_CUSTOMER_SUPPORT_ADDRESS");
            const int port = std::atoi(asr_target + std::string_view("127.0.0.1:").size());
            room_client = ai::MakeVoiceAgentRoomClient(port,
                [&transcript_service](const std::string& id, uint64_t turn, std::string text) {
                    if (auto service = transcript_service.lock()) service->OnTranscript(id, turn, std::move(text));
                });
#else
            throw std::runtime_error("Agent ASR requires libdatachannel and libopus at build time");
#endif
        }
        else room_client = ai::MakeAgentRoomClient();
        auto worker = ai::MakeLocalAgentWorker(std::move(room_client));
        auto service = std::make_shared<WorkerService>(*worker, token, std::move(customer_support), asr_enabled, capacity);
        transcript_service = service;
        if (!worker->Start()) throw std::runtime_error("cannot start Agent room client");
        grpc::ServerBuilder builder;
        builder.AddChannelArgument(GRPC_ARG_ALLOW_REUSEPORT, 0);
        builder.SetMaxReceiveMessageSize(16 * 1024);
        builder.AddListeningPort(address, grpc::InsecureServerCredentials());
        builder.RegisterService(service.get());
        auto server = builder.BuildAndStart();
        if (!server) throw std::runtime_error("cannot bind Agent RPC listener");
        logger.Ready(__FILE__, __LINE__);
        logger.flush();
        auto next_heartbeat = std::chrono::steady_clock::now();
        while (!stopping)
        {
            const auto now = std::chrono::steady_clock::now();
            if (!registration.empty() && now >= next_heartbeat)
            {
                server::cluster::PostControlJson(registration, token, {{"address", address}, {"capacity", capacity}}, 1000);
                next_heartbeat = now + ai::rpc_config::kHeartbeatInterval;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (!registration.empty())
            server::cluster::PostControlJson(registration, token, {{"address", address}, {"capacity", 0}}, 1000);
        server->Shutdown(std::chrono::system_clock::now());
        server->Wait();
        server.reset();
        worker->Stop();
        return 0;
    }
    catch (const std::exception& error)
    {
        std::cerr << "Agent worker startup failed: " << error.what() << '\n';
        return 1;
    }
}
