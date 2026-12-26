#include "LocalAgentWorker.h"
#include "AgentWorkerService.h"
#include "WebSocketAgentRoomClient.h"
#ifdef PACKETIA_AGENT_ASR
#include "agent/VoiceAgentSession.h"
#endif
#include "AgentRpcConfig.h"
#include "agent_worker.grpc.pb.h"
#include "ControlHttpClient.h"
#include "logger.h"
#include <grpcpp/grpcpp.h>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <optional>
#include <string_view>
#include <thread>
#include <utility>

namespace
{
namespace ai = service::ai;
namespace rpc = packetia::agent::v1;
using server::cluster::agent::WorkerService;
constexpr auto kDrainTimeout = std::chrono::seconds(3);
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
        // Keep the room client alive through RPC teardown, including startup failures.
        struct StopOnExit
        {
            ai::AgentWorker& worker;
            ~StopOnExit() { worker.Stop(); }
        } stop_on_exit{*worker};
        grpc::ServerBuilder builder;
        builder.AddChannelArgument(GRPC_ARG_ALLOW_REUSEPORT, 0);
        builder.SetMaxReceiveMessageSize(16 * 1024);
        builder.AddListeningPort(address, grpc::InsecureServerCredentials());
        builder.RegisterService(service.get());
        auto server = builder.BuildAndStart();
        if (!server) throw std::runtime_error("cannot bind Agent RPC listener");
        service->MarkReady();
        LOG_EVENT(BaseLogger::INFO, "agent_worker_ready", "Agent Worker listening",
                  {{"worker_address", address}, {"capacity", capacity},
                   {"registration_enabled", !registration.empty()}, {"asr_enabled", asr_enabled}});
        logger.Ready(__FILE__, __LINE__);
        logger.flush();
        std::optional<bool> heartbeat_ok;
        auto next_heartbeat = std::chrono::steady_clock::now();
        while (!stopping)
        {
            const auto now = std::chrono::steady_clock::now();
            if (!registration.empty() && now >= next_heartbeat)
            {
                const auto reply = server::cluster::PostControlJson(
                    registration, token, {{"address", address}, {"capacity", capacity}}, 1000);
                const bool ok = reply.status == 200;
                if (heartbeat_ok != ok)
                    LOG_EVENT(ok ? BaseLogger::INFO : BaseLogger::ERR,
                              "agent_worker_heartbeat", "Agent Worker heartbeat state changed",
                              {{"worker_address", address}, {"ok", ok}, {"http_status", reply.status}});
                heartbeat_ok = ok;
                next_heartbeat = now + ai::rpc_config::kHeartbeatInterval;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        const auto deadline = std::chrono::steady_clock::now() + kDrainTimeout;
        const auto pending = service->BeginDrain();
        LOG_EVENT(BaseLogger::INFO, "agent_worker_draining", "Agent Worker stopped accepting sessions",
                  {{"worker_address", address}, {"pending", pending}});
        if (!registration.empty())
        {
            const auto reply = server::cluster::PostControlJson(
                registration, token, {{"address", address}, {"capacity", 0}}, 1000);
            if (reply.status != 200)
                LOG_EVENT(BaseLogger::ERR, "agent_worker_withdraw_failed", "Agent Worker withdrawal failed",
                          {{"worker_address", address}, {"http_status", reply.status}});
        }
        if (!service->WaitForIdle(deadline))
            LOG_EVENT(BaseLogger::ERR, "agent_worker_drain_timeout", "Cancelling remaining Agent RPCs",
                      {{"worker_address", address}});
        server->Shutdown(std::chrono::system_clock::now());
        server->Wait();
        server.reset();
        LOG_EVENT(BaseLogger::INFO, "agent_worker_rpc_stopped", "Agent Worker RPC server stopped",
                  {{"worker_address", address}});
        return 0;
    }
    catch (const std::exception& error)
    {
        std::cerr << "Agent worker startup failed: " << error.what() << '\n';
        return 1;
    }
}
