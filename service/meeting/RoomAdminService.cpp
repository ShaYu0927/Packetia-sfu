#include "RoomAdminService.h"
namespace service::meeting
{
using Json = nlohmann::json;
RoomCommandResult RoomAdminService::Execute(const std::string& room, const std::string& owner, Json command)
{
    meetings_->RequireOwner(room, owner);
    const auto route = nodes_->FindRoom(room);
    const bool list = command.value("type", "") == "participants";
    if (list && command.contains("cursor"))
    {
        auto& cursor = command.at("cursor");
        if (!cursor.is_string()) throw cluster::Failure(400, "invalid_cursor");
        const auto& value = cursor.get_ref<const std::string&>();
        if (!value.empty())
        {
            const auto separator = value.find(':');
            if (separator == std::string::npos || separator + 1 == value.size())
                throw cluster::Failure(400, "invalid_cursor");
            if (!route || value.compare(0, separator, route->assignment_id) != 0)
                throw cluster::Failure(409, "snapshot_changed");
            cursor = value.substr(separator + 1);
        }
    }
    if (!route)
    {
        if (list)
            return {200, {{"type", "participants"}, {"room_id", room}, {"participants", Json::array()},
                {"assignment_id", ""}, {"revision", 0}, {"total", 0}, {"next_cursor", ""}}};
        throw cluster::Failure(404, "room_not_running");
    }
    auto result = sender_(*route, command);
    if (list && result.status == 200 && result.body.value("type", "") == "participants")
    {
        result.body["assignment_id"] = route->assignment_id;
        auto& cursor = result.body.at("next_cursor");
        const auto next = cursor.get<std::string>();
        if (!next.empty()) cursor = route->assignment_id + ':' + next;
    }
    return result;
}
RoomCommandResult RoomAdminService::EndRoom(const std::string& room, const std::string& owner)
{
    if (meetings_->BeginEnd(room, owner)) return {200, {{"type", "room_ended"}, {"room_id", room}}};
    const auto route = nodes_->FindRoom(room, true);
    if (!route) throw cluster::Failure(503, "room_end_pending");
    auto result = sender_(*route, {{"type", "end_room"}});
    if (result.status == 200)
        nodes_->ReleaseRoom(route->node.id, route->node.instance, room, route->assignment_id);
    return result;
}
}
