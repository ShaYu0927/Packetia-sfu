#pragma once
#include "SignalMessages.h"
#include "ParticipantTypes.h"

namespace server::signaling
{
Json ParticipantMessage(const room::ParticipantInfo& info);
room::ParticipantPermissions ParticipantPermissions(const service::auth::RoomGrant& grant);

bool ApplyParticipantPatch(const Json& body, room::ParticipantInfo& info, Json& error);
}
