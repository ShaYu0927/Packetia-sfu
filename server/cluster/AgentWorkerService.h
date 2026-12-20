#pragma once

#include "AgentWorker.h"
#include "logger.h"
#include "AgentTranscriptSession.h"
#include "agent/AgentRpcConfig.h"
#include <grpcpp/grpcpp.h>
#include <openssl/crypto.h>
#include <condition_variable>
#include <optional>
#include <unordered_map>

namespace server::cluster::agent
{
namespace ai = service::ai;
namespace rpc = packetia::agent::v1;
using Kind = ai::AgentWorkerEvent::Kind;
using Transcripts = AgentTranscriptSession;
inline constexpr std::size_t kMaxTranscriptBytes = 4096;

class WorkerService final : public rpc::AgentWorker::CallbackService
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
            LOG_EVENT(BaseLogger::INFO, "agent_worker_session_accepted", "Worker accepted session",
                      {{"session_id", id_}, {"room_id", request_.room_id()}});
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
                LOG_EVENT(BaseLogger::INFO, "agent_worker_session_joined", "Worker joined room",
                          {{"session_id", id_}, {"participant_id", joined_.participant_id()}});
                writing_ = true;
                StartWrite(&joined_);
            }
            else if (unexpected_request_)
                Complete({grpc::StatusCode::INVALID_ARGUMENT, "Only one job is allowed per stream"});
            else if (event.kind == Kind::Failed)
            {
                LOG_EVENT(BaseLogger::ERR, "agent_worker_room_failed", "Agent room client failed",
                          {{"session_id", id_}, {"reason", event.error}});
                Complete({grpc::StatusCode::ABORTED, event.error});
            }
            else Complete(grpc::Status::OK);
        }

        void StopRoom()
        {
            if (std::exchange(stop_requested_, true)) return;
            service_.Deactivate(id_);
            LOG_EVENT(BaseLogger::INFO, "agent_worker_session_leaving", "Worker requested room leave",
                      {{"session_id", id_}});
            service_.worker_.StopSession(id_);
        }

        void Complete(grpc::Status status)
        {
            if (!id_.empty())
            {
                LOG_EVENT(status.ok() ? BaseLogger::INFO : BaseLogger::ERR,
                          "agent_worker_session_finished", "Worker finished session",
                          {{"session_id", id_}, {"grpc_status", static_cast<int>(status.error_code())}});
                service_.Deactivate(id_);
            }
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

    void MarkReady()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (phase_ == Phase::Starting) phase_ = Phase::Ready;
    }

    // Close admission before notifying Control, even if the HTTP request fails.
    std::size_t BeginDrain()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        phase_ = Phase::Draining;
        return active_.size();
    }

    bool WaitForIdle(std::chrono::steady_clock::time_point deadline)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        return idle_.wait_until(lock, deadline, [this] { return active_.empty(); });
    }

    void OnTranscript(const std::string& id, uint64_t turn_id, std::string text)
    {
        rpc::CustomerMessage request;
        request.set_session_id(id);
        request.set_turn_id(turn_id);
        request.set_text(std::move(text));
        ForwardTranscript(Transcripts::Source::Asr, std::move(request), std::chrono::system_clock::time_point::max(),
            [id, turn_id](grpc::Status result, rpc::CustomerReply) {
                if (!result.ok() && result.error_code() != grpc::StatusCode::CANCELLED)
                    LOG_EVENT(BaseLogger::ERR, "agent_transcript_failed", "Agent transcript forwarding failed",
                              {{"session_id", id}, {"turn_id", turn_id},
                               {"grpc_status", static_cast<int>(result.error_code())}});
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
            ForwardTranscript(Transcripts::Source::Manual, *request, context->deadline(),
                [reactor, reply](grpc::Status result, rpc::CustomerReply response) {
                    if (result.ok()) *reply = std::move(response);
                    reactor->Finish(std::move(result));
                });
        return reactor;
    }

    void ForwardTranscript(Transcripts::Source source, rpc::CustomerMessage request,
        std::chrono::system_clock::time_point deadline, std::function<void(grpc::Status, rpc::CustomerReply)> complete)
    {
        if (request.session_id().empty() || !request.turn_id() ||
            request.text().size() > kMaxTranscriptBytes ||
            request.text().find_first_not_of(" \t\r\n") == std::string::npos)
        {
            complete({grpc::StatusCode::INVALID_ARGUMENT, "Expected session_id, positive turn_id and transcript text"}, {});
            return;
        }
        if (!customer_support_)
        {
            complete({grpc::StatusCode::UNAVAILABLE, "Customer support service is not configured"}, {});
            return;
        }
        std::shared_ptr<Transcripts> transcripts;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto session = active_.find(request.session_id());
            if (session != active_.end()) transcripts = session->second;
        }
        if (!transcripts)
        {
            complete({grpc::StatusCode::FAILED_PRECONDITION, "Agent session is not running"}, {});
            return;
        }
        transcripts->Submit(source, std::move(request), deadline, std::move(complete));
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
        if (phase_ != Phase::Ready)
            return {grpc::StatusCode::UNAVAILABLE, "Worker is not accepting sessions"};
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
        if (active_.empty()) idle_.notify_all();
    }

    void MarkJoined(const std::string& id)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto& transcripts = active_.at(id);
        if (customer_support_ && !transcripts)
            transcripts = std::make_shared<Transcripts>(customer_support_);
    }

    void Deactivate(const std::string& id)
    {
        std::shared_ptr<Transcripts> transcripts;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            transcripts = std::move(active_.at(id));
        }
        if (transcripts) transcripts->Stop();
    }

    ai::AgentWorker& worker_;
    const std::string token_;
    const std::shared_ptr<rpc::CustomerSupport::Stub> customer_support_;
    const bool asr_enabled_;
    const unsigned capacity_;
    enum class Phase { Starting, Ready, Draining };
    Phase phase_ = Phase::Starting;
    std::condition_variable idle_;
    std::mutex mutex_;
    std::unordered_map<std::string, std::shared_ptr<Transcripts>> active_;
};
}
