#pragma once
#include "ApiRouter.h"
#include "AccountService.h"
#include "MeetingModule.h"
#include "BusinessAccessPolicy.h"
namespace service::ai { class VoiceAgentService; }
namespace server::meeting
{
class RoomController final
{
public:
    RoomController(std::shared_ptr<service::account::AccountService> accounts,
                   std::shared_ptr<service::meeting::MeetingModule> meetings,
                   std::shared_ptr<const api::BusinessAccessPolicy> policy = std::make_shared<api::BusinessAccessPolicy>(),
                   std::shared_ptr<service::ai::VoiceAgentService> agents = {})
        : accounts_(std::move(accounts)), meetings_(std::move(meetings)),
          policy_(policy ? std::move(policy) : std::make_shared<api::BusinessAccessPolicy>()),
          agents_(std::move(agents)) {}
    void RegisterRoutes(api::ApiRouter::Builder& builder) const;
private:
    service::account::AccountIdentity ResolveCaller(const api::ApiRequest& request) const;
    protocol::http::HttpResponse CreateRoom(const api::ApiRequest& request) const;
    protocol::http::HttpResponse SetMemberRole(const api::ApiRequest& request) const;
    protocol::http::HttpResponse AdmitRoom(const api::ApiRequest& request) const;
    protocol::http::HttpResponse ManageParticipants(const api::ApiRequest& request, const std::string& type) const;
    protocol::http::HttpResponse EndRoom(const api::ApiRequest& request) const;
    protocol::http::HttpResponse StartRecording(const api::ApiRequest& request) const;

    std::shared_ptr<service::account::AccountService> accounts_;
    std::shared_ptr<service::meeting::MeetingModule> meetings_;
    std::shared_ptr<const api::BusinessAccessPolicy> policy_;
    std::shared_ptr<service::ai::VoiceAgentService> agents_;
};
}
