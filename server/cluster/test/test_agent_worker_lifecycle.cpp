#include "../AgentWorkerService.h"
#include <atomic>
#include <future>
#include <stdexcept>

namespace
{
namespace ai = service::ai;
namespace rpc = packetia::agent::v1;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

void Check(bool ok, const char* message)
{
    if (!ok) throw std::runtime_error(message);
}

class Worker final : public ai::AgentWorker
{
public:
    bool Start() override { return true; }
    void Stop() override {}
    bool StartSession(ai::AgentWorkerJob job, EventHandler handler) override
    {
        ++attempts;
        if (job.session_id != "live") return false;
        started.set_value(std::move(handler));
        return true;
    }
    void StopSession(const std::string& id) override { stopped.set_value(id); }

    std::atomic<unsigned> attempts{0};
    std::promise<EventHandler> started;
    std::promise<std::string> stopped;
};

rpc::SessionJob Job(const std::string& id)
{
    rpc::SessionJob job;
    job.set_session_id(id);
    job.set_room_id("room");
    job.set_agent_id("agent");
    job.set_signaling_url("ws://localhost");
    job.set_join_token("join");
    return job;
}

void Prepare(grpc::ClientContext& context)
{
    context.AddMetadata(ai::rpc_config::kTokenHeader, "test");
    context.set_deadline(std::chrono::system_clock::now() + 5s);
}

void TestDrain(bool force)
{
    Worker worker;
    server::cluster::agent::WorkerService service(worker, "test", nullptr, false, 2);
    grpc::ServerBuilder builder;
    builder.RegisterService(&service);
    auto server = builder.BuildAndStart();
    Check(server != nullptr, "server startup failed");
    auto stub = rpc::AgentWorker::NewStub(server->InProcessChannel(grpc::ChannelArguments{}));
    auto rejected = [&] {
        grpc::ClientContext context;
        Prepare(context);
        auto stream = stub->RunSession(&context);
        stream->Write(Job("new"));
        stream->WritesDone();
        rpc::SessionJoined reply;
        Check(!stream->Read(&reply), "unexpected admission");
        Check(stream->Finish().error_code() == grpc::UNAVAILABLE, "wrong admission status");
    };
    rejected();
    Check(worker.attempts == 0, "job reached worker before readiness");
    service.MarkReady();
    grpc::ClientContext context;
    Prepare(context);
    auto stream = stub->RunSession(&context);
    Check(stream->Write(Job("live")), "job write failed");
    auto started = worker.started.get_future();
    Check(started.wait_for(2s) == std::future_status::ready, "session did not start");
    auto event = started.get();
    Check(service.BeginDrain() == 1, "joining session not counted");
    service.MarkReady();
    rejected();
    Check(worker.attempts == 1, "new job reached draining worker");
    Check(!service.WaitForIdle(Clock::now()), "drain ignored active session");
    event({ai::AgentWorkerEvent::Kind::Joined, "member", {}});
    rpc::SessionJoined reply;
    Check(stream->Read(&reply) && reply.participant_id() == "member", "lost existing session");

    auto stopped = worker.stopped.get_future();
    auto shutdown = std::async(std::launch::async, [&] {
        if (force) server->Shutdown(std::chrono::system_clock::now());
        else stream->WritesDone();
    });
    Check(stopped.wait_for(2s) == std::future_status::ready && stopped.get() == "live", "missing leave");
    event({ai::AgentWorkerEvent::Kind::Stopped, {}, {}});
    shutdown.get();
    Check(!stream->Read(&reply), "unexpected second join");
    Check(stream->Finish().ok() == !force, "wrong final status");
    Check(service.WaitForIdle(Clock::now() + 2s), "session leaked");
    Check(service.BeginDrain() == 0, "repeated drain was not idle");
    if (!force) server->Shutdown();
    server->Wait();
}
}

int main()
{
    try
    {
        TestDrain(false);
        TestDrain(true);
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
