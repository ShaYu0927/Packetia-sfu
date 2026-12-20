#include "GrpcAgentWorkerClient.h"
#include "logger.h"
#include "agent/AgentRpcConfig.h"
#include "agent_worker.grpc.pb.h"
#include <grpcpp/grpcpp.h>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <unordered_map>
#include <utility>

namespace service::ai
{
namespace
{
namespace rpc = packetia::agent::v1;
using Kind = AgentWorkerEvent::Kind;

class GrpcAgentWorkerClient final : public AgentWorkerRegistry
{
    using Clock = std::chrono::steady_clock;

    struct Worker
    {
        explicit Worker(const std::string& target)
            : address(target),
              stub(rpc::AgentWorker::NewStub(grpc::CreateChannel(target, grpc::InsecureChannelCredentials()))) {}

        const std::string address;

        const std::unique_ptr<rpc::AgentWorker::Stub> stub;
        Clock::time_point expires_at;
        std::size_t capacity = 0;
        std::size_t reserved = 0;
    };

    class Session final : public grpc::ClientBidiReactor<rpc::SessionJob, rpc::SessionJoined>
    {
    public:
        Session(GrpcAgentWorkerClient& owner, std::shared_ptr<Worker> worker, AgentWorkerJob job, EventHandler handler)
            : worker_(std::move(worker)), owner_(owner), handler_(std::move(handler))
        {
            request_.set_session_id(std::move(job.session_id));
            request_.set_room_id(std::move(job.room_id));
            request_.set_agent_id(std::move(job.agent_id));
            request_.set_signaling_url(std::move(job.signaling_url));
            request_.set_join_token(std::move(job.join_token));
            request_.set_audio_join_token(std::move(job.audio_join_token));
        }

        void Run()
        {
            context_.AddMetadata(rpc_config::kTokenHeader, owner_.token_);
            worker_->stub->async()->RunSession(&context_, this);
            AddHold();
            StartRead(&joined_);
            StartWrite(&request_);
            StartCall();
        }

        void RequestStop()
        {
            stop_requested_ = true;
            if (job_sent_) CloseWrites();
        }

        void Cancel() { context_.TryCancel(); }

        const std::shared_ptr<Worker> worker_;

    private:
        void OnWriteDone(bool ok) override
        {
            std::lock_guard<std::mutex> lock(owner_.mutex_);
            request_.clear_join_token();
            request_.clear_audio_join_token();
            job_sent_ = ok;
            if (!ok) ReleaseWriteHold();
            else if (stop_requested_) CloseWrites();
        }

        void OnReadDone(bool ok) override
        {
            if (!ok)
            {
                std::lock_guard<std::mutex> lock(owner_.mutex_);
                ReleaseWriteHold();
                return;
            }
            handler_({Kind::Joined, std::move(*joined_.mutable_participant_id()), {}});
            StartRead(&joined_);
        }

        void OnDone(const grpc::Status& status) override
        {
            LOG_EVENT(status.ok() ? BaseLogger::INFO : BaseLogger::ERR,
                      "agent_worker_rpc_finished", "Agent session RPC finished",
                      {{"session_id", request_.session_id()}, {"worker_address", worker_->address},
                       {"grpc_status", static_cast<int>(status.error_code())}});
            if (status.ok()) handler_({Kind::Stopped, {}, {}});
            else
            {
                std::string error = "agent_worker_unavailable";
                switch (status.error_code())
                {
                case grpc::StatusCode::ABORTED: error = status.error_message(); break;
                case grpc::StatusCode::RESOURCE_EXHAUSTED: error = "agent_worker_capacity_reached"; break;
                case grpc::StatusCode::UNAUTHENTICATED: error = "agent_worker_unauthorized"; break;
                case grpc::StatusCode::ALREADY_EXISTS: error = "agent_id_conflict"; break;
                default: break;
                }
                handler_({Kind::Failed, {}, std::move(error)});
            }
            const auto id = request_.session_id();
            owner_.RemoveSession(id, status.error_code() == grpc::StatusCode::UNAVAILABLE);
        }

        void CloseWrites()
        {
            if (!write_held_) return;
            StartWritesDone();
            ReleaseWriteHold();
        }

        void ReleaseWriteHold()
        {
            if (std::exchange(write_held_, false)) RemoveHold();
        }

        GrpcAgentWorkerClient& owner_;
        EventHandler handler_;
        grpc::ClientContext context_;
        rpc::SessionJob request_;
        rpc::SessionJoined joined_;
        bool write_held_ = true;
        bool job_sent_ = false;
        bool stop_requested_ = false;
    };

public:
    explicit GrpcAgentWorkerClient(std::string token) : token_(std::move(token)) {}

    GrpcAgentWorkerClient(const std::string& address, std::string token)
        : token_(std::move(token)), fixed_worker_(std::make_shared<Worker>(address)) {}

    ~GrpcAgentWorkerClient() override { Stop(); }

    bool Start() override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return !std::exchange(accepting_, true);
    }

    void Stop() override
    {
        std::unique_lock<std::mutex> lock(mutex_);
        accepting_ = false;
        for (auto& entry : sessions_) entry.second->RequestStop();
        const auto empty = [this] { return sessions_.empty(); };
        if (!drained_.wait_for(lock, std::chrono::seconds(3), empty))
        {
            for (auto& entry : sessions_) entry.second->Cancel();
            drained_.wait(lock, empty);
        }
    }

    bool StartSession(AgentWorkerJob job, EventHandler handler) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!accepting_ || sessions_.count(job.session_id)) return false;
        const auto worker = fixed_worker_ ? fixed_worker_ : SelectWorker(Clock::now());
        if (!worker) return false;
        const auto id = job.session_id;
        auto session = std::make_unique<Session>(*this, worker, std::move(job), std::move(handler));
        const auto inserted = sessions_.emplace(id, std::move(session));
        ++worker->reserved;
        LOG_EVENT(BaseLogger::INFO, "agent_worker_selected", "Selected Agent Worker",
                  {{"session_id", id}, {"worker_address", worker->address}, {"reserved", worker->reserved}});
        inserted.first->second->Run();
        return true;
    }

    void RenewWorker(const std::string& address, std::size_t capacity) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto now = Clock::now();
        PruneWorkers(now);
        const auto found = workers_.find(address);
        if (!capacity && found == workers_.end()) return;
        auto worker = found == workers_.end() ?
            workers_.emplace(address, std::make_shared<Worker>(address)).first : found;
        if (worker->second->capacity != capacity || worker->second->expires_at <= now)
            LOG_EVENT(BaseLogger::INFO, "agent_worker_capacity", "Agent Worker capacity updated",
                      {{"worker_address", address}, {"capacity", capacity}});
        worker->second->capacity = capacity;
        worker->second->expires_at = now + rpc_config::kWorkerLease;
    }

    void StopSession(const std::string& id) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto found = sessions_.find(id);
        if (found != sessions_.end()) found->second->RequestStop();
    }

private:
    void PruneWorkers(Clock::time_point now)
    {
        for (auto it = workers_.begin(); it != workers_.end();)
            if (!it->second->reserved && it->second->expires_at <= now)
            {
                LOG_EVENT(BaseLogger::INFO, "agent_worker_lease_expired", "Agent Worker lease expired",
                          {{"worker_address", it->first}});
                it = workers_.erase(it);
            }
            else
                ++it;
    }

    std::shared_ptr<Worker> SelectWorker(Clock::time_point now)
    {
        PruneWorkers(now);
        std::shared_ptr<Worker> selected;
        for (const auto& entry : workers_)
        {
            const auto& worker = entry.second;
            if (worker->expires_at <= now || worker->reserved >= worker->capacity) continue;
            if (!selected || worker->reserved * selected->capacity < selected->reserved * worker->capacity)
                selected = worker;
        }
        return selected;
    }

    void RemoveSession(const std::string& id, bool unavailable)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto session = sessions_.find(id);
        const auto& worker = session->second->worker_;
        --worker->reserved;
        if (unavailable && !fixed_worker_) worker->expires_at = Clock::now();
        sessions_.erase(session);
        if (sessions_.empty()) drained_.notify_all();
    }

    const std::string token_;
    const std::shared_ptr<Worker> fixed_worker_;
    std::mutex mutex_;
    std::condition_variable drained_;
    std::unordered_map<std::string, std::unique_ptr<Session>> sessions_;
    std::unordered_map<std::string, std::shared_ptr<Worker>> workers_;
    bool accepting_ = false;
};
}

std::shared_ptr<AgentWorker> MakeGrpcAgentWorkerClient(std::string address)
{
    rpc_config::RequireLoopbackAddress(address);
    return std::make_shared<GrpcAgentWorkerClient>(address, rpc_config::Token());
}

std::shared_ptr<AgentWorkerRegistry> MakeGrpcAgentWorkerRegistry(std::string token)
{
    return std::make_shared<GrpcAgentWorkerClient>(std::move(token));
}
}
