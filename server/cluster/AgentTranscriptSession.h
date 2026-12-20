#pragma once

#include "agent_worker.grpc.pb.h"
#include <algorithm>
#include <chrono>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <utility>

namespace server::cluster
{
// One instance per room admission. Old RPC completions cannot reach a new session.
class AgentTranscriptSession final : public std::enable_shared_from_this<AgentTranscriptSession>
{
    using Message = packetia::agent::v1::CustomerMessage;
    using Reply = packetia::agent::v1::CustomerReply;
    using Support = packetia::agent::v1::CustomerSupport;
    using Clock = std::chrono::system_clock;
    using Completion = std::function<void(grpc::Status, Reply)>;

    struct Turn
    {
        Message message;
        Clock::time_point deadline;
        Completion complete;
    };

public:
    enum class Source { Manual, Asr };

    explicit AgentTranscriptSession(std::shared_ptr<Support::Stub> support)
        : support_(std::move(support)) {}

    void Submit(Source source, Message message, Clock::time_point deadline, Completion complete)
    {
        Turn turn{std::move(message), std::min(deadline, Clock::now() + std::chrono::seconds(5)),
                  std::move(complete)};
        grpc::Status status;
        std::deque<Turn> expired;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stopped_)
                status = {grpc::StatusCode::CANCELLED, "Agent session ended"};
            else if (turn.deadline <= Clock::now())
                status = {grpc::StatusCode::DEADLINE_EXCEEDED, "Agent transcript already expired"};
            else if (!active_)
            {
                StartLocked(std::move(turn));
                return;
            }
            else if (source == Source::Manual)
                status = {grpc::StatusCode::RESOURCE_EXHAUSTED, "Agent session already has a pending message"};
            else
            {
                CollectExpired(expired);
                if (waiting_.size() >= kMaxWaiting)
                    status = {grpc::StatusCode::RESOURCE_EXHAUSTED, "Agent transcript queue full"};
                else
                    waiting_.push_back(std::move(turn));
            }
        }
        CompleteExpired(expired);
        if (!status.ok()) turn.complete(std::move(status), {});
    }

    void Stop()
    {
        std::deque<Turn> cancelled;
        std::shared_ptr<grpc::ClientContext> call;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopped_ = true;
            cancelled.swap(waiting_);
            call = active_;
        }
        if (call) call->TryCancel();
        for (auto& turn : cancelled)
            turn.complete({grpc::StatusCode::CANCELLED, "Agent session ended"}, {});
    }

private:
    void StartLocked(Turn turn)
    {
        active_ = std::make_shared<grpc::ClientContext>();
        active_->set_deadline(turn.deadline);
        auto request = std::make_shared<Message>(std::move(turn.message));
        auto reply = std::make_shared<Reply>();
        support_->async()->HandleCustomerMessage(active_.get(), request.get(), reply.get(),
            [self = shared_from_this(), request, reply, complete = std::move(turn.complete)](grpc::Status result) {
                self->Finish(std::move(result), std::move(*reply), complete);
            });
    }

    void Finish(grpc::Status result, Reply reply, const Completion& complete)
    {
        std::deque<Turn> expired;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            active_.reset();
            if (stopped_)
                result = {grpc::StatusCode::CANCELLED, "Agent session ended"};
            else if (!result.ok())
                result = {result.error_code(), "Customer support RPC failed"};

            CollectExpired(expired);
            if (!waiting_.empty())
            {
                auto next = std::move(waiting_.front());
                waiting_.pop_front();
                StartLocked(std::move(next));
            }
        }
        complete(std::move(result), std::move(reply));
        CompleteExpired(expired);
    }

    // Caller holds mutex_. Deadlines need not follow arrival order.
    void CollectExpired(std::deque<Turn>& expired)
    {
        const auto now = Clock::now();
        for (auto it = waiting_.begin(); it != waiting_.end();)
        {
            if (it->deadline > now)
            {
                ++it;
                continue;
            }
            expired.push_back(std::move(*it));
            it = waiting_.erase(it);
        }
    }

    static void CompleteExpired(std::deque<Turn>& expired)
    {
        for (auto& turn : expired)
            turn.complete({grpc::StatusCode::DEADLINE_EXCEEDED, "Agent transcript expired in queue"}, {});
    }

    static constexpr std::size_t kMaxWaiting = 3;
    const std::shared_ptr<Support::Stub> support_;
    std::mutex mutex_;
    bool stopped_ = false;
    std::shared_ptr<grpc::ClientContext> active_;
    std::deque<Turn> waiting_;
};
}
