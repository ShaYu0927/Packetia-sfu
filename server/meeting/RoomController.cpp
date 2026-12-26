#include "RoomController.h"
#include "ControlApiUtil.h"
#include "VoiceAgentService.h"
#include "logger.h"
namespace server::meeting
{
using namespace control_api;
void RoomController::RegisterRoutes(api::ApiRouter::Builder& builder) const
{
    const auto controller = *this;
    builder.PostJson("/api/v1/rooms", Guard([controller](const ApiRequest& request) {
        return controller.CreateRoom(request);
    }));
    builder.PostJson("/api/v1/room-members", Guard([controller](const ApiRequest& request) {
        return controller.SetMemberRole(request);
    }));
    builder.PostJson("/api/v1/room-admissions", Guard([controller](const ApiRequest& request) {
        return controller.AdmitRoom(request);
    }));
    builder.PostJson("/api/v1/rooms/recordings/start", Guard([controller](const ApiRequest& request) {
        return controller.StartRecording(request);
    }));
    const auto management = [&](const char* path, const char* type) {
        builder.PostJson(path, Guard([controller, type = std::string(type)](const ApiRequest& request) {
            return controller.ManageParticipants(request, type);
        }));
    };
    management("/api/v1/rooms/participants", "participants");
    management("/api/v1/rooms/participant", "participant");
    management("/api/v1/rooms/participants/update", "update_participant");
    management("/api/v1/rooms/participants/remove", "remove_participant");
    builder.PostJson("/api/v1/rooms/end", Guard([controller](const ApiRequest& request) {
        return controller.EndRoom(request);
    }));
}

service::account::AccountIdentity RoomController::ResolveCaller(const ApiRequest& request) const
{
    const auto identity = accounts_->ResolveSession(Bearer(request));
    if (!identity.Succeeded()) throw Failure(401, "unauthenticated");
    return *identity.value;
}

protocol::http::HttpResponse RoomController::CreateRoom(const ApiRequest& request) const
{
    const auto identity = ResolveCaller(request);
    Fields(request.json, {"auto_start_agent"});
    const auto auto_start = request.json.find("auto_start_agent");
    if (auto_start != request.json.end() && !auto_start->is_boolean()) throw Failure(400, "invalid_request");
    if (auto rejection = policy_->CheckCreateRoom(identity)) return std::move(*rejection);
    const auto room = meetings_->CreateRoom(identity.user_id);
    LOG_EVENT(BaseLogger::INFO, "room_created", "Meeting room created", {{"room_id", room}});
    Json response = {{"room_id", room}};
    if (auto_start != request.json.end() && auto_start->get<bool>())
    {
        try
        {
            if (!agents_) throw Failure(503, "agent_unavailable");
            const auto session = agents_->CreateSession(room, identity.user_id);
            response["agent_session"] = {{"session_id", session.session_id}, {"agent_id", session.agent_id}};
        }
        catch (const Failure& error)
        {
            response["agent_error"] = error.code;
        }
    }
    return JsonResponse(201, response);
}

protocol::http::HttpResponse RoomController::SetMemberRole(const ApiRequest& request) const
{
    const auto identity = ResolveCaller(request);
    Fields(request.json, {"room_id", "user_id", "role"});
    const auto role = String(request.json, "role");
    if (role != "speaker" && role != "listener") throw Failure(400, "invalid_role");
    meetings_->SetMemberRole(String(request.json, "room_id"), identity.user_id,
        String(request.json, "user_id"), role == "speaker");
    return JsonResponse(200, {{"status", "ok"}, {"effective", "next_join"}});
}

protocol::http::HttpResponse RoomController::AdmitRoom(const ApiRequest& request) const
{
    const auto identity = ResolveCaller(request);
    Fields(request.json, {"room_id"});
    const auto room = String(request.json, "room_id");

    if (auto rejection = policy_->CheckRoomAdmission(identity, room)) return std::move(*rejection);

    const auto admission = meetings_->Admit(room, identity.user_id, identity.display_name);
    const auto& route = admission.assignment;
    LOG_EVENT(BaseLogger::INFO, "room_admission_issued", "Room admission issued",
        {{"room_id", room}, {"sfu_node_id", route.node.id}, {"assignment_id", route.assignment_id}});
    return JsonResponse(200, {{"room_id", room}, {"node_id", route.node.id}, {"instance_id", route.node.instance},
        {"assignment_id", route.assignment_id}, {"signaling_url", route.node.signaling_url},
        {"token", admission.token}, {"expires_at", admission.expires_at}});
}

protocol::http::HttpResponse RoomController::ManageParticipants(const ApiRequest& request, const std::string& type) const
{
    const auto identity = ResolveCaller(request);
    if (type == "participants") Fields(request.json, {"room_id", "limit", "cursor", "revision"});
    else if (type == "participant" || type == "remove_participant") Fields(request.json, {"room_id", "participant_id"});
    else Fields(request.json, {"room_id", "participant_id", "name", "metadata", "attributes", "permissions"});
    const auto room = String(request.json, "room_id");
    auto command = request.json;
    command.erase("room_id");
    command["type"] = type;
    if (type != "participants") String(command, "participant_id");
    const auto response = meetings_->ManageRoom(room, identity.user_id, std::move(command));
    return JsonResponse(response.status, response.body);
}

protocol::http::HttpResponse RoomController::EndRoom(const ApiRequest& request) const
{
    const auto identity = ResolveCaller(request);
    Fields(request.json, {"room_id"});
    const auto room = String(request.json, "room_id");
    const auto response = meetings_->EndRoom(room, identity.user_id);
    LOG_EVENT(BaseLogger::INFO, "room_end_result", "Meeting end request completed",
        {{"room_id", room}, {"status", response.status}});
    return JsonResponse(response.status, response.body);
}


protocol::http::HttpResponse RoomController::StartRecording(const ApiRequest& request) const
{
    const auto caller = ResolveCaller(request);
    Fields(request.json, {"room_id", "publisher_id"});

    const auto room_id = String(request.json, "room_id");
    const auto publisher_id = String(request.json, "publisher_id");
    const auto result = meetings_->ManageRoom(room_id, caller.user_id, {
        {"type", "start_recording"},
        {"publisher_id", publisher_id}
    });

    return JsonResponse(result.status, result.body);
}

}
