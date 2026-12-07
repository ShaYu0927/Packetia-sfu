#include "ControlApp.h"
#include "NodeController.h"
#include "RoomController.h"
#include "NodeCommandClient.h"
#include "MeetingModule.h"
#include "ServiceManager.h"
#include "RuntimeConfig.h"
#include "AccountController.h"
#include "AgentController.h"
#ifdef PACKETIA_AGENT_RPC
#include "GrpcAgentWorkerClient.h"
#include "agent/AgentRpcConfig.h"
#include "ControlApiUtil.h"
#endif
#include "LocalAgentWorker.h"
#include "WebSocketAgentRoomClient.h"
#include "ApiResponse.h"
#include "ApiServer.h"
#include "HttpServer.h"
#include "SqliteAccountStore.h"
#include "ScryptPasswordHasher.h"
#include "EventLoop.h"
#include "MetricsController.h"
#include "MonitorService.h"

namespace server::cluster
{
struct ControlApp::Impl
{
    monitoring::MetricsContext metrics_context{false};
    std::shared_ptr<service::MonitorService> monitor = std::make_shared<service::MonitorService>(metrics_context.Registry());
    EventLoop loop{1};
    std::shared_ptr<service::account::AccountService> accounts;
    std::shared_ptr<const api::BusinessAccessPolicy> business_policy = std::make_shared<api::BusinessAccessPolicy>();
    std::shared_ptr<service::meeting::MeetingModule> meetings;
    std::shared_ptr<service::ai::VoiceAgentService> agents;
    service::ServiceManager services;
    std::unique_ptr<api::ApiServer> public_api, internal_api;
    explicit Impl(const std::string& path)
    {
        const auto config = ReadConfig(path, {"listen_ip", "http_port", "internal_listen_ip", "internal_http_port",
            "account_database", "cluster_database", "registration_enabled", "voice_agent_enabled",
            "voice_agent_worker_address", "voice_agent_worker_registry_enabled"});
        service::account::AccountOptions options;
        options.enabled = true;
        options.registration_enabled = config.value("registration_enabled", false);
        options.database_path = config.at("account_database").get<std::string>();
        if (!options.IsValid()) throw std::runtime_error("invalid account config");
        const auto cluster_path = config.at("cluster_database").get<std::string>();
        if (cluster_path.empty()) throw std::runtime_error("invalid cluster database");
        accounts = std::make_shared<service::account::AccountService>(options,std::make_shared<service::account::SqliteAccountStore>(), std::make_shared<service::account::ScryptPasswordHasher>());
        meetings = std::make_shared<service::meeting::MeetingModule>(service::meeting::MeetingModuleOptions{cluster_path, JwtIssuer(), JwtSecret()}, MakeNodeCommandSender(NodeSecrets()));
        service::ai::VoiceAgentService::Options agent_options;
        agent_options.enabled = config.value("voice_agent_enabled", agent_options.enabled);
#ifdef PACKETIA_AGENT_RPC
        std::shared_ptr<service::ai::AgentWorkerRegistry> agent_workers;
        std::string agent_rpc_token;
#endif
        if (agent_options.enabled)
        {
            if (config.value("voice_agent_worker_registry_enabled", false))
            {
#ifdef PACKETIA_AGENT_RPC
                if (config.contains("voice_agent_worker_address"))
                    throw std::runtime_error("Choose Agent Worker registration or a fixed Worker address");
                agent_rpc_token = service::ai::rpc_config::Token();
                agent_workers = service::ai::MakeGrpcAgentWorkerRegistry(agent_rpc_token);
                agent_options.worker = agent_workers;
                agent_options.offer_audio_token = true;
#else
                throw std::runtime_error("voice_agent_worker_registry_enabled requires PACKETIA_WITH_GRPC");
#endif
            }
            else if (config.contains("voice_agent_worker_address"))
            {
#ifdef PACKETIA_AGENT_RPC
                agent_options.worker = service::ai::MakeGrpcAgentWorkerClient(
                    config.at("voice_agent_worker_address").get<std::string>());
                agent_options.offer_audio_token = true;
#else
                throw std::runtime_error("voice_agent_worker_address requires PACKETIA_WITH_GRPC");
#endif
            }
            else agent_options.worker = service::ai::MakeLocalAgentWorker(service::ai::MakeAgentRoomClient());
        }
        agents = std::make_shared<service::ai::VoiceAgentService>(meetings, agent_options);
        if (!services.Register(monitor) || !services.Register(meetings) || !services.Register(agents))
            throw std::runtime_error("cannot register control services");
        meeting::RoomController rooms(accounts, meetings, business_policy, agents);
        NodeController nodes(meetings, NodeSecrets());
        protocol::http::HttpServerOptions http;
        http.enabled = true;
        http.listen_ip = config.at("listen_ip").get<std::string>();
        http.listen_port = Port(config, "http_port");
        http.max_body_bytes = 256 * 1024;
        api::ApiRouter::Builder routes;
        api::AccountController(accounts, business_policy).RegisterRoutes(routes);
        api::AgentController(accounts, agents).RegisterRoutes(routes);
        api::MetricsController(monitor).RegisterRoutes(routes);
        const api::ApiRouter::Handler readiness = [module = meetings](const auto&) {
            const auto health = module->Health();
            return api::JsonResponse(health.healthy ? 200 : 503,
                {{"status", health.healthy ? "ok" : "unavailable"}, {"role", "control"},
                 {"meeting_state", static_cast<uint8_t>(health.state)}, {"meeting_error", health.error_code}});
        };
        routes.Get("/healthz", readiness);
        routes.Get("/readyz", readiness);
        rooms.RegisterRoutes(routes);
        public_api = std::make_unique<api::ApiServer>(http, routes.Build(http.max_body_bytes),
            std::make_shared<protocol::http::HttpServer>(&loop));
        http.listen_ip = config.at("internal_listen_ip").get<std::string>();
        http.listen_port = Port(config, "internal_http_port");
        http.max_connections = 512;
        api::ApiRouter::Builder internal;
        nodes.RegisterRoutes(internal);
#ifdef PACKETIA_AGENT_RPC
        if (agent_workers)
        {
            internal.PostJson(service::ai::rpc_config::kRegistrationPath, control_api::Guard(
                [agent_workers, token = std::move(agent_rpc_token)](const api::ApiRequest& request) {
                    using namespace control_api;
                    if (!MatchesCredential(Bearer(request), token)) throw Failure(401, "unauthenticated_agent_worker");
                    Fields(request.json, {"address", "capacity"});
                    const auto address = String(request.json, "address");
                    try { service::ai::rpc_config::RequireLoopbackAddress(address); }
                    catch (const std::invalid_argument&) { throw Failure(400, "invalid_agent_worker_address"); }
                    agent_workers->RenewWorker(address,
                        Number(request.json, "capacity", 0, service::ai::rpc_config::kMaxWorkerSessions));
                    return JsonResponse(200, {{"lease_seconds", service::ai::rpc_config::kWorkerLease.count()}});
                }));
        }
#endif
        internal_api = std::make_unique<api::ApiServer>(http, internal.Build(http.max_body_bytes),
            std::make_shared<protocol::http::HttpServer>(&loop), 2, 512);
    }
    void Stop() noexcept
    {
        services.StopAll();
        if (public_api) public_api->Stop();
        if (internal_api) internal_api->Stop();
        if (accounts) accounts->Stop();
        loop.Stop();
        services.ShutdownAll();
        metrics_context.Deactivate();
    }
};
ControlApp::ControlApp(const std::string& path) : impl_(std::make_unique<Impl>(path)) {}
ControlApp::~ControlApp() { Stop(); }
bool ControlApp::Start()
{
    if (!impl_->metrics_context.Activate() || !impl_->services.InitAll() ||
        !impl_->accounts->Start().Succeeded() || !impl_->loop.Start() ||
        !impl_->services.StartAll() ||
        !impl_->internal_api->Start() || !impl_->public_api->Start())
    {
        Stop();
        return false;
    }
    return true;
}
void ControlApp::Stop() noexcept { impl_->Stop(); }
}
