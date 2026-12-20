#include "../AgentTranscriptSession.h"
#include <grpcpp/grpcpp.h>
#include <chrono>
#include <condition_variable>
#include <future>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace
{
namespace rpc = packetia::agent::v1;
using Session = server::cluster::AgentTranscriptSession;
using Source = Session::Source;
using Clock = std::chrono::system_clock;
using namespace std::chrono_literals;

void Check(bool ok, const char* message)
{
    if (!ok) throw std::runtime_error(message);
}

class Support final : public rpc::CustomerSupport::Service
{
public:
    grpc::Status HandleCustomerMessage(grpc::ServerContext*, const rpc::CustomerMessage* request,
                                       rpc::CustomerReply* reply) override
    {
        std::unique_lock<std::mutex> lock(mutex_);
        received_.push_back(request->turn_id());
        changed_.notify_all();
        if (request->turn_id() == 1 || request->turn_id() == 10 || request->turn_id() == 13)
            changed_.wait_for(lock, 5s, [&] { return released_ >= request->turn_id(); });
        if (request->turn_id() == 2) return {grpc::StatusCode::UNAVAILABLE, "simulated failure"};
        reply->set_text(request->text());
        return grpc::Status::OK;
    }

    void Expect(std::vector<uint64_t> turns)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        changed_.wait_for(lock, 2s, [&] { return received_.size() >= turns.size(); });
        Check(received_ == turns, "unexpected customer RPC order");
    }

    void Release(uint64_t turn)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        released_ = turn;
        changed_.notify_all();
    }

private:
    std::mutex mutex_;
    std::condition_variable changed_;
    std::vector<uint64_t> received_;
    uint64_t released_ = 0;
};

using Result = std::pair<grpc::StatusCode, std::string>;

std::future<Result> Send(Session& session, uint64_t id, Source source = Source::Asr,
                         Clock::time_point deadline = Clock::time_point::max())
{
    rpc::CustomerMessage message;
    message.set_session_id(id == 9 ? "other" : "room");
    message.set_turn_id(id);
    message.set_text(std::to_string(id));
    auto result = std::make_shared<std::promise<Result>>();
    session.Submit(source, std::move(message), deadline, [result](grpc::Status status, rpc::CustomerReply reply) {
        result->set_value({status.error_code(), reply.text()});
    });
    return result->get_future();
}

void ExpectResult(std::future<Result> result, grpc::StatusCode code, std::string text = {})
{
    Check(result.wait_for(2s) == std::future_status::ready, "missing transcript completion");
    Check(result.get() == Result{code, text}, "unexpected transcript status or text");
}

void TestTranscripts()
{
    Support support;
    grpc::ServerBuilder builder;
    builder.RegisterService(&support);
    auto server = builder.BuildAndStart();
    Check(server != nullptr, "cannot start in-process customer service");
    auto channel = server->InProcessChannel(grpc::ChannelArguments{});
    std::shared_ptr<rpc::CustomerSupport::Stub> stub = rpc::CustomerSupport::NewStub(channel);
    auto session = std::make_shared<Session>(stub);
    auto other = std::make_shared<Session>(stub);

    ExpectResult(Send(*session, 8, Source::Manual, Clock::now() - 1s), grpc::DEADLINE_EXCEEDED);
    auto first = Send(*session, 1, Source::Manual);
    support.Expect({1});
    auto failed = Send(*session, 2);
    const auto deadline = Clock::now() + 150ms;
    auto expired = Send(*session, 3, Source::Asr, deadline);
    auto fourth = Send(*session, 4);
    Check(expired.wait_for(0ms) == std::future_status::timeout, "turn did not queue");
    expired.wait_until(deadline);
    auto replacement = Send(*session, 7);
    ExpectResult(std::move(expired), grpc::DEADLINE_EXCEEDED);
    ExpectResult(Send(*session, 5), grpc::RESOURCE_EXHAUSTED);
    ExpectResult(Send(*session, 6, Source::Manual), grpc::RESOURCE_EXHAUSTED);
    ExpectResult(Send(*other, 9), grpc::OK, "9");
    support.Expect({1, 9});
    support.Release(1);
    ExpectResult(std::move(first), grpc::OK, "1");
    ExpectResult(std::move(failed), grpc::UNAVAILABLE);
    ExpectResult(std::move(fourth), grpc::OK, "4");
    ExpectResult(std::move(replacement), grpc::OK, "7");
    support.Expect({1, 9, 2, 4, 7});

    auto running = Send(*session, 10);
    support.Expect({1, 9, 2, 4, 7, 10});
    auto waiting = Send(*session, 11);
    session->Stop();
    ExpectResult(std::move(waiting), grpc::CANCELLED);
    ExpectResult(std::move(running), grpc::CANCELLED);
    ExpectResult(Send(*session, 12), grpc::CANCELLED);
    support.Release(10);

    // A fresh admission with the same ID must survive the prior call's late return.
    session = std::make_shared<Session>(stub);
    auto slow = Send(*session, 13, Source::Manual, Clock::now() + 300ms);
    support.Expect({1, 9, 2, 4, 7, 10, 13});
    auto stale = Send(*session, 15, Source::Asr, Clock::now() + 100ms);
    auto followup = Send(*session, 14);
    ExpectResult(std::move(slow), grpc::DEADLINE_EXCEEDED);
    ExpectResult(std::move(stale), grpc::DEADLINE_EXCEEDED);
    ExpectResult(std::move(followup), grpc::OK, "14");
    support.Release(13);
    server->Shutdown();
    support.Expect({1, 9, 2, 4, 7, 10, 13, 14});
}
}

int main()
{
    try { TestTranscripts(); }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
