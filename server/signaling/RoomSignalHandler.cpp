#include "RoomSignalHandler.h"
#include "../WebRtcSessionContext.h"
#include "CryptoUtil.h"
#include "Room.h"
#include "RoomRecordingManager.h"
#include "Participant.h"
#include "ParticipantMessages.h"
#include "TaskScheduler.h"
#include "EndpointBase.h"
#include "Sdp.h"
#include "SdpCodec.h"
#include "Simulcast.h"
#include "logger.h"
#include "SfuEndpoint.h"
#include "TrackPublication.h"
#include "MediaStreamRegistry.h"
#include "MediaStreamEvent.h"
#include "MediaTrackEvent.h"
#include "SdpTrackBinding.h"
#include "RtpTrackBinding.h"
#include "MediaEndpointIngress.h"
#include "WebRtcMediaTransport.h"
#include "QosTrace.h"
#include "UdpServer.h"
#include "WebRtcCodec.h"
#include "WebRtcUdpMux.h"
#include <openssl/crypto.h>
#include <algorithm>
#include <atomic>
#include <set>
#include <stdexcept>
#include <utility>
#include <ctime>

namespace server::signaling
{
namespace
{
using namespace protocol::webrtc;
namespace auth = service::auth;
constexpr uint64_t kNegotiationTimeoutMs = 30000;
constexpr std::size_t kMaxOfferRequestIdBytes = 128;
constexpr utils::ChannelLimits kDatagramQueueLimits{4 * 1024 * 1024, 4096};

config::StreamKey RecordingStreamKey(uint64_t session_id)
{
    return {"webrtc-" + std::to_string(session_id), "webrtc"};
}

const char* RecordingStatusName(service::RoomRecordingState state)
{
    using State = service::RoomRecordingState;
    switch (state)
    {
    case State::Starting: return "starting";
    case State::Recording: return "recording";
    case State::WaitingForMedia: return "waiting_for_media";
    case State::Stopping: return "stopping";
    case State::Completed: return "completed";
    case State::Empty: return "empty";
    case State::Failed: return "failed";
    }
    return "unknown";
}

Json MediaAnswer(const server::WebRtcSessionContext& session, std::string sdp)
{
    Json reply{{"type", "answer"}, {"session_id", session.id}, {"sdp", std::move(sdp)}};
    if (session.sdp_revisioned) reply["sdp_revision"] = session.sdp_revision;
    return reply;
}

int AddressFamily(const std::string& ip)
{
    in_addr v4{};
    if (inet_pton(AF_INET, ip.c_str(), &v4) == 1)
        return v4.s_addr != htonl(INADDR_ANY) && v4.s_addr != htonl(INADDR_BROADCAST) && !IN_MULTICAST(ntohl(v4.s_addr)) ? AF_INET : AF_UNSPEC;
    in6_addr v6{};
    if (inet_pton(AF_INET6, ip.c_str(), &v6) == 1)
        return !IN6_IS_ADDR_UNSPECIFIED(&v6) && !IN6_IS_ADDR_MULTICAST(&v6) ? AF_INET6 : AF_UNSPEC;
    return AF_UNSPEC;
}

std::vector<WebRtcMediaDescription> Capabilities()
{
    WebRtcMediaDescription video, audio;
    video.media = "video";
    audio.media = "audio";
    video.direction = audio.direction = MediaDirection::RecvOnly;
    video.rtcpMux = audio.rtcpMux = true;
    sdp::Sdp::SetCodecs(video, {sdp::SdpCodec::H264(96)});
    sdp::OpusCodecConfig opus;
    opus.useInbandFec = true;
    sdp::Sdp::SetCodecs(audio, {sdp::SdpCodec::Opus(111, opus)});
    video.rtcpFeedback.emplace_back(RtcpFeedbackType::TRANSPORT_CC);
    audio.rtcpFeedback = video.rtcpFeedback;
    video.headerExtensions.push_back({1, RtpHeaderExtensionUri::SDES_MID, MediaDirection::RecvOnly, {}});
    // 能力表使用占位 ID，SDP answer 沿用 offer 中协商出的扩展 ID。
    video.headerExtensions.push_back({2, RtpHeaderExtensionUri::TRANSPORT_CC, MediaDirection::RecvOnly, {}});
    audio.headerExtensions = video.headerExtensions;
    video.headerExtensions.push_back({3, RtpHeaderExtensionUri::SDES_RTP_STREAM_ID, MediaDirection::RecvOnly, {}});
    return {std::move(video), std::move(audio)};
}

void CopyPrimarySources(const WebRtcMediaDescription& remote, WebRtcMediaDescription& track)
{
    std::set<uint32_t> repair;
    for (const auto& group : remote.ssrcGroups)
        if (group.semantics == "FID" || group.semantics == "FEC" || group.semantics == "FEC-FR")
            for (size_t i = 1; i < group.ssrcs.size(); ++i) repair.insert(group.ssrcs[i]);
    for (const auto& source : remote.ssrcs)
        if (source.ssrc && !repair.count(source.ssrc)) track.ssrcs.push_back(source);
}

}
struct RoomSignalHandler::Membership
{
    /* 入房鉴权后的调用者身份与会内权限 */
    auth::AuthContext caller;
    /* 当前成员所在的房间 */
    std::shared_ptr<room::Room> room;
    /* 当前参会实例，重连时沿用 */
    std::shared_ptr<room::Participant> participant;
    /* 信令连接 ID 与绑定代次，用于识别过期连接 */
    room::SignalingBinding binding;
    /* 客户端发送 resume 时需要提供的凭据 */
    std::string resume_token;
    /* 断线后的恢复截止时间，0 表示当前未处于重连等待 */
    uint64_t reconnect_deadline_ms = 0;
    /* 该成员的轨道通知版本，用于判断是否需要推送新列表 */
    std::optional<uint64_t> notified_track_revision = 0;
    /* 该成员的成员列表通知版本，用于判断是否需要提示刷新 */
    uint64_t notified_participant_revision = 0;
    /* 是否已占用参与者名额，退房时据此释放 */
    bool capacity_reserved = false;
};

struct RoomSignalHandler::RoomObservation
{
    std::weak_ptr<room::Room> room;
    std::shared_ptr<std::atomic<uint64_t>> revision = std::make_shared<std::atomic<uint64_t>>(0);
    media::EventBus::Subscription published;
    media::EventBus::Subscription unpublished;
    media::EventBus::Subscription muted;
    std::shared_ptr<std::atomic<uint64_t>> participant_revision = std::make_shared<std::atomic<uint64_t>>(0);
    media::EventBus::Subscription participant_changed;
};

struct RoomSignalHandler::Subscription
{
    std::string track_id;
    WebRtcMediaDescription media;
    std::string rid;
};

/* 按连接和媒体方向查找会话 */
std::shared_ptr<RoomSignalHandler::Session> RoomSignalHandler::FindSession(
    const std::string& connection, bool subscriber) const
{
    const auto found = sessions_.find(connection);
    return found == sessions_.end() ? nullptr : found->second.Role(subscriber);
}

/* 从当前连接的媒体会话中匹配 session_id */
std::shared_ptr<RoomSignalHandler::Session> RoomSignalHandler::SelectSession(
    const std::string& connection, const SignalRequest& request, Json& error) const
{
    const auto reject = [&](const char* message) -> std::shared_ptr<Session> { error = Error(message); return {}; };
    const auto found = sessions_.find(connection);
    if (found == sessions_.end()) return reject("Publish or subscribe before negotiating a media session");
    const auto& media = found->second;
    const auto id = request.body.find("session_id");
    if (id == request.body.end())
    {
        if (media.publish && media.subscribe) return reject("session_id is required when both media roles are active");
        return media.publish ? media.publish : media.subscribe;
    }
    if (!id->is_number_integer() || (!id->is_number_unsigned() && id->get<int64_t>() <= 0) ||
        (id->is_number_unsigned() && id->get<uint64_t>() == 0))
        return reject("Expected a positive integer session_id from the media answer");
    for (const auto& session : {media.publish, media.subscribe})
        if (session && session->id == id->get<uint64_t>()) return session;
    return reject("Media session_id does not match the current participant");
}

/* 按消息类型分派房间信令 */
Json RoomSignalHandler::DispatchMessage(const std::string& connection, const SignalRequest& request, const ParticipantInit* init)
{
    using Type = SignalRequest::Type;
    if (request.type == Type::Unknown) return Error("Unsupported signaling message type");
    if (request.type == Type::Leave)
    {
        RemoveSession(connection);
        return Json{{"type", "closed"}};
    }
    if (request.type == Type::Join || request.type == Type::Resume)
        return init ? (init->reconnect
            ? ResumeRoom(connection, init->room_id, init->participant_id, init->resume_token, init->caller)
            : JoinRoom(connection, *init))
            : Error("Invalid admission");

    const auto rejection = AuthorizeMessage(connection, request);
    if (rejection) return *rejection;
    switch (request.type)
    {
    case Type::Tracks: return ListTracks(connection);
    case Type::Participants:
    case Type::Participant:
    case Type::UpdateParticipant:
    case Type::RemoveParticipant:
        return HandleParticipant(connection, request);
    case Type::Unpublish:
    case Type::Unsubscribe:
        return HandleMediaStop(connection, request);
    case Type::SetAudioSubscription:
    case Type::SetTrackMuted:
        return HandleAudioControl(connection, request);
    case Type::StartRecording:
    case Type::StopRecording:
    case Type::GetRecording:
        return HandleRecording(connection, request);
    case Type::Answer:
    case Type::Rollback:
    {
        Json error;
        const auto session = SelectSession(connection, request, error);
        return session ? HandleNegotiationReply(connection, *session, request) : error;
    }
    case Type::Publish:
    case Type::Subscribe:
    case Type::Offer:
    case Type::RestartIce:
        return HandleMediaOffer(connection, request);
    default: return Error("Unsupported signaling message type");
    }
}

/* 校验当前成员对请求动作的权限 */
std::optional<Json> RoomSignalHandler::AuthorizeMessage(const std::string& connection, const SignalRequest& request) const
{
    const auto member = memberships_.find(connection);
    if (member == memberships_.end()) return AuthError(auth::AuthError::Unauthenticated);
    using Type = SignalRequest::Type;
    auth::Action action;
    switch (request.type)
    {
    case Type::Tracks: action = auth::Action::ListTracks; break;
    case Type::Participants:
    case Type::Participant: action = auth::Action::ListParticipants; break;
    case Type::RemoveParticipant: action = auth::Action::ManageParticipants; break;
    case Type::StartRecording:
    case Type::StopRecording:
    case Type::GetRecording: action = auth::Action::ControlRecording; break;
    case Type::UpdateParticipant:
    {
        const auto& body = request.body;
        const bool self = !body.contains("participant_id") || body["participant_id"] == member->second->participant->Id();
        action = self && !body.contains("permissions") ? auth::Action::UpdateOwnParticipant : auth::Action::ManageParticipants;
        break;
    }
    case Type::Publish:
    case Type::SetTrackMuted:
    case Type::Unpublish: action = auth::Action::Publish; break;
    case Type::Subscribe:
    case Type::SetAudioSubscription:
    case Type::Unsubscribe: action = auth::Action::Subscribe; break;
    case Type::Offer:
    case Type::Answer:
    case Type::Rollback:
    case Type::RestartIce:
    {
        Json error;
        const auto session = SelectSession(connection, request, error);
        if (!session) return error;
        action = session->subscriber ? auth::Action::Subscribe : auth::Action::Publish;
        break;
    }
    default: return Error("Unsupported signaling message type");
    }
    const auto decision = auth_->Authorize(member->second->caller, action, RoomResource(member->second->room->Id()));
    if (decision.Allowed()) return {};
    return AuthError(decision.error);
}

packetia::logging::LogFields RoomSignalHandler::SdpLogFields(const std::string& connection,
    const char* operation, packetia::logging::LogFields fields, const Session* session) const
{
    fields.emplace_back("connection_id", connection);
    fields.emplace_back("operation", operation);
    if (const auto member = memberships_.find(connection); member != memberships_.end())
        fields.emplace_back("room_id", member->second->room->Id());
    if (session)
    {
        fields.emplace_back("session_id", session->id);
        fields.emplace_back("sdp_revision", session->sdp_revision);
        fields.emplace_back("sdp_revisioned", session->sdp_revisioned);
        fields.emplace_back("role", session->subscriber ? "subscribe" : "publish");
    }
    return fields;
}

/* 按 negotiation_id 处理 answer 或 rollback */
Json RoomSignalHandler::HandleNegotiationReply(
    const std::string& connection, Session& session, const SignalRequest& request)
{
    const auto& body = request.body;
    const bool isAnswer = request.type == SignalRequest::Type::Answer;
    const char* operation = isAnswer ? "answer" : "rollback";
    const auto reject = [&](const char* stage, const std::string& message) {
        LOG_EVENT(BaseLogger::INFO, "room_sdp_rejected", "SDP negotiation reply rejected",
            SdpLogFields(connection, operation, {{"stage", stage}}, &session));
        return Error(message);
    };
    // 用 negotiation_id 将 answer 或 rollback 对应到服务端尚未完成的 offer。
    if (session.pending_offer_id.empty() || !body.contains("negotiation_id") ||
        !body["negotiation_id"].is_string() || body["negotiation_id"] != session.pending_offer_id)
        return reject("negotiation_id", "Answer or rollback does not match the pending offer");
    if (isAnswer)
    {
        if (!body.contains("sdp") || !body["sdp"].is_string())
        {
            return reject("answer_input", "Expected an SDP answer");
        }
        const auto& answer = body["sdp"].get_ref<const std::string&>();
        if (answer.empty() || answer.size() > kMaxSdpBytes)
        {
            return reject("answer_input", "Invalid SDP answer size");
        }
        if (!session.rtc->ApplyRemoteAnswer(answer))
        {
            const auto error = session.rtc->LastError();
            if (session.rtc->SignalingState() == sdp::SdpNegotiationState::Stable)
            {
                session.pending_offer_id.clear();
                session.negotiation_deadline_ms = 0;
            }
            return reject("apply_answer", error);
        }
    }
    else
    {
        session.rtc->RollbackNegotiation();
    }
    const auto id = std::move(session.pending_offer_id);
    session.pending_offer_id.clear();
    session.negotiation_deadline_ms = 0;
    if (isAnswer && session.room_managed)
    {
        if (const auto failure = SyncRenegotiatedPublication(connection, session))
            return reject("track_sync", *failure);
    }
    if (isAnswer)
    {
        ++session.sdp_revision;
        session.completed_offer.reset();
    }
    LOG_EVENT(BaseLogger::INFO, isAnswer ? "room_sdp_committed" : "room_sdp_rolled_back",
        isAnswer ? "SDP negotiation committed" : "SDP negotiation rolled back",
        SdpLogFields(connection, operation, {{"negotiation_id", id}}, &session));
    Json reply{{"type", isAnswer ? "negotiated" : "rolled_back"},
        {"session_id", session.id}, {"negotiation_id", id}};
    if (session.sdp_revisioned) reply["sdp_revision"] = session.sdp_revision;
    return reply;
}

/* 处理发布、订阅、重协商和 ICE 重启的 offer */
Json RoomSignalHandler::HandleMediaOffer(const std::string& connection, const SignalRequest& request)
{
    const auto& body = request.body;
    using Type = SignalRequest::Type;
    const char* operation = request.type == Type::Offer ? "offer" :
        request.type == Type::RestartIce ? "restart_ice" : request.type == Type::Publish ? "publish" : "subscribe";
    const auto reject = [&](const char* stage, const char* message) {
        LOG_EVENT(BaseLogger::INFO, "room_sdp_rejected", "SDP offer rejected",
            SdpLogFields(connection, operation, {{"stage", stage}}));
        return Error(message);
    };
    if (!body.contains("sdp") || !body["sdp"].is_string()) return reject("offer_input", "Expected an SDP offer");
    const auto& offer = body["sdp"].get_ref<const std::string&>();
    if (offer.empty() || offer.size() > kMaxSdpBytes) return reject("offer_size", "SDP must be between 1 and 65536 bytes");
    const bool reoffer = request.type == SignalRequest::Type::Offer;
    if (reoffer || request.type == SignalRequest::Type::RestartIce)
    {
        if (reoffer && !body.contains("session_id"))
            return reject("session_id", "Expected the publication session_id for renegotiation");
        Json error;
        const auto session = SelectSession(connection, request, error);
        if (!session) return error;
        if (reoffer && session->subscriber) return Error("Track renegotiation requires a publication session");
        return ApplyMediaOffer(connection, *session, request, offer);
    }
    if (FindSession(connection, request.type == SignalRequest::Type::Subscribe))
        return Error("Stop the current session of this role before starting another");
    if (request.type == SignalRequest::Type::Publish)
    {
        const auto revisioned = body.find("sdp_revisioned");
        if (revisioned != body.end() && !revisioned->is_boolean())
            return reject("revision_mode", "Expected boolean sdp_revisioned");
        return CreateSession(connection, offer, {}, revisioned != body.end() && revisioned->get<bool>());
    }
    return HandleSubscribe(connection, request, offer);
}

Json RoomSignalHandler::ApplyMediaOffer(const std::string& connection, Session& session,
    const SignalRequest& request, const std::string& offer)
{
    const bool iceRestart = request.type == SignalRequest::Type::RestartIce;
    const char* operation = iceRestart ? "restart_ice" : "offer";
    const auto reject = [&](const char* stage, const std::string& message) {
        LOG_EVENT(BaseLogger::INFO, "room_sdp_rejected", "SDP offer rejected",
            SdpLogFields(connection, operation, {{"stage", stage}, {"offer_bytes", offer.size()}}, &session));
        return Error(message);
    };
    std::optional<Session::CompletedOffer> completed;
    if (session.sdp_revisioned)
    {
        const auto& body = request.body;
        if (!body.contains("session_id")) return reject("session_id", "Expected session_id for versioned SDP negotiation");
        const auto base = body.find("base_revision");
        if (base == body.end() || !base->is_number_integer() ||
            (base->is_number_unsigned() ? base->get<uint64_t>() == 0 : base->get<int64_t>() <= 0))
            return reject("base_revision", "Expected a positive integer base_revision");
        const auto requestId = body.find("request_id");
        if (requestId == body.end() || !requestId->is_string()) return reject("request_id", "Expected request_id");
        const auto& id = requestId->get_ref<const std::string&>();
        if (id.empty() || id.size() > kMaxOfferRequestIdBytes) return reject("request_id", "Invalid request_id size");

        const auto baseRevision = base->get<uint64_t>();
        const auto& previous = session.completed_offer;
        if (previous && previous->request_id == id)
        {
            if (previous->base_revision == baseRevision && previous->ice_restart == iceRestart && previous->offer == offer)
            {
                LOG_EVENT(BaseLogger::INFO, "room_sdp_answer_replayed", "Replayed committed SDP answer",
                    SdpLogFields(connection, operation, {{"base_revision", baseRevision}}, &session));
                return MediaAnswer(session, previous->answer);
            }
            LOG_EVENT(BaseLogger::INFO, "room_sdp_rejected", "SDP request ID conflict",
                SdpLogFields(connection, operation, {{"stage", "request_id"}, {"base_revision", baseRevision},
                    {"code", "sdp_request_id_conflict"}}, &session));
            return Json{{"type", "error"}, {"code", "sdp_request_id_conflict"}, {"session_id", session.id},
                {"sdp_revision", session.sdp_revision}, {"error", "request_id is already bound to a different offer"}};
        }
        if (baseRevision != session.sdp_revision)
        {
            LOG_EVENT(BaseLogger::INFO, "room_sdp_rejected", "SDP version conflict",
                SdpLogFields(connection, operation, {{"stage", "base_revision"}, {"base_revision", baseRevision},
                    {"code", "sdp_revision_conflict"}}, &session));
            return Json{{"type", "error"}, {"code", "sdp_revision_conflict"}, {"session_id", session.id},
                {"sdp_revision", session.sdp_revision}, {"error", "Offer is based on a different SDP revision"}};
        }
        completed.emplace(Session::CompletedOffer{id, baseRevision, iceRestart, offer, {}});
    }

    WebRtcSessionDescription answer;
    if (iceRestart)
    {
        if (!session.rtc->RestartIce(offer, answer)) return reject("restart_ice", session.rtc->LastError());
    }
    else
    {
        // 先提交 SDP，再同步房间轨道。两步都完成后才推进信令版本。
        if (!session.rtc->ApplyRemoteOffer(offer)) return reject("apply_offer", session.rtc->LastError());
        if (!session.rtc->CreateLocalAnswer(answer))
        {
            const auto detail = session.rtc->LastError();
            session.rtc->RollbackNegotiation();
            return reject("create_answer", detail);
        }
        if (const auto failure = SyncRenegotiatedPublication(connection, session)) return reject("track_sync", *failure);
    }
    ++session.sdp_revision;
    session.completed_offer.reset();
    auto sdp = sdp::Sdp::Serialize(answer);
    LOG_EVENT(BaseLogger::INFO, "room_sdp_committed", "SDP negotiation committed",
        SdpLogFields(connection, operation, {{"previous_sdp_revision", session.sdp_revision - 1},
            {"offer_bytes", offer.size()}, {"answer_bytes", sdp.size()}, {"media_sections", answer.medias.size()}}, &session));
    if (completed)
    {
        completed->answer = std::move(sdp);
        session.completed_offer = std::move(completed);
        return MediaAnswer(session, session.completed_offer->answer);
    }
    return MediaAnswer(session, std::move(sdp));
}

/* 按会话方向停止发布或订阅 */
Json RoomSignalHandler::HandleMediaStop(const std::string& connection, const SignalRequest& request)
{
    const auto id = request.body.find("session_id");
    if (id == request.body.end() || !id->is_number_integer() ||
        (!id->is_number_unsigned() && id->get<int64_t>() <= 0) ||
        (id->is_number_unsigned() && id->get<uint64_t>() == 0))
        return Error("Expected a positive integer session_id from the media answer");

    const auto sessionId = id->get<uint64_t>();
    const bool subscriber = request.type == SignalRequest::Type::Unsubscribe;
    const auto session = FindSession(connection, subscriber);
    const auto other = FindSession(connection, !subscriber);
    if (other && other->id == sessionId) return Error("Media stop action does not match the current session role");
    const bool changed = bool(session);
    if (session)
    {
        if (session->id != sessionId) return Error("Media session_id does not match the current session");
        RemoveMediaSession(connection, subscriber);
    }
    return Json{{"type", subscriber ? "unsubscribed" : "unpublished"},
        {"session_id", sessionId}, {"changed", changed}};
}

/* 更新发布轨道或下行音频的静音状态 */
Json RoomSignalHandler::HandleAudioControl(const std::string& connection, const SignalRequest& request)
{
    const auto& body = request.body;
    const auto id = body.find("session_id");
    if (id == body.end() || !id->is_number_integer() ||
        (!id->is_number_unsigned() && id->get<int64_t>() <= 0) ||
        (id->is_number_unsigned() && id->get<uint64_t>() == 0))
        return Error("Expected a positive integer session_id from the media answer");
    if (!body.contains("track_id") || !body["track_id"].is_string() ||
        body["track_id"].get_ref<const std::string&>().empty() ||
        !body.contains("muted") || !body["muted"].is_boolean())
        return Error("Expected track_id and boolean muted");
    const bool subscriber = request.type == SignalRequest::Type::SetAudioSubscription;
    const auto found = FindSession(connection, subscriber);
    if (!found || found->id != id->get<uint64_t>())
        return Error("Media session_id does not match the current session role");
    auto& session = *found;
    const auto& trackId = body["track_id"].get_ref<const std::string&>();
    const auto& bindings = subscriber ? session.room_subscriptions : session.room_tracks;
    if (std::find(bindings.begin(), bindings.end(), trackId) == bindings.end())
        return Error("Track is not bound to the current media session");
    const bool muted = body["muted"].get<bool>();
    bool changed = false;
    if (subscriber)
    {
        if (!session.endpoint->SetAudioSubscriptionMuted(trackId, muted, changed))
            return Error("Audio subscription is unavailable");
    }
    else
    {
        const auto& member = *memberships_.at(connection);
        const auto track = member.participant->GetPublishedTrack(trackId);
        if (!track || track->type() != media::MediaType::Audio)
            return Error("Published audio track is unavailable");
        auto& registry = media::MediaStreamRegistry::Instance();
        const auto ref = track->info().media_track;
        const auto current = registry.FindTrack(ref);
        if (!current || !registry.SetTrackPaused(ref, muted)) return Error("Published audio track is unavailable");
        changed = (current->state == media::MediaTrackState::Paused) != muted;
        member.room->UpdateTrackMuted(trackId, muted);
    }
    return Json{{"type", subscriber ? "audio_subscription_updated" : "track_mute_updated"},
        {"session_id", session.id}, {"track_id", trackId}, {"muted", muted}, {"changed", changed}};
}

/* 校验订阅轨道与 MID，并准备下行媒体参数 */
Json RoomSignalHandler::HandleSubscribe(const std::string& connection, const SignalRequest& request, const std::string& offer)
{
    const auto& body = request.body;
    if (!body.contains("tracks") || !body["tracks"].is_array() || body["tracks"].empty() || body["tracks"].size() > 8)
        return Error("Expected 1-8 track/MID bindings");
    std::vector<Subscription> subscriptions;
    std::set<std::string> trackIds, mids;
    for (const auto& binding : body["tracks"])
    {
        const auto trackId = binding.at("track_id").get<std::string>();
        const auto mid = binding.at("mid").get<std::string>();
        if (mid.empty() || mid.size() > 16 || !trackIds.insert(trackId).second || !mids.insert(mid).second)
            return Error("Duplicate or invalid track/MID binding");
        auto media = FindPublishedMedia(connection, trackId);
        if (!media) return Error("Track is unavailable in this room");
        Subscription subscription{trackId, std::move(*media)};
        const auto rids = sdp::SimulcastRids(subscription.media, "recv");
        if (binding.contains("rid"))
        {
            if (!binding["rid"].is_string()) return Error("Invalid subscription RID");
            subscription.rid = binding["rid"].get<std::string>();
            if (std::find(rids.begin(), rids.end(), subscription.rid) == rids.end())
                return Error("Requested RID is unavailable");
        }
        subscription.media.attributes.erase(std::remove_if(subscription.media.attributes.begin(),
            subscription.media.attributes.end(), [](const auto& attr) {
                return attr.key == "rid" || attr.key == "simulcast";
            }), subscription.media.attributes.end());
        subscription.media.mid = mid;
        subscription.media.direction = MediaDirection::SendOnly;
        // Opus 内置 FEC 是接收端偏好，发布侧的声明只适用于上行。
        for (auto& codec : subscription.media.codecs)
            if (!sdp::SdpCodec::ClearOpusInbandFec(codec)) return Error("Invalid published Opus parameters");
        subscription.media.ssrcs.clear();
        subscription.media.ssrcGroups.clear();
        subscription.media.msids = {"packetia " + trackId};
        // 下行反馈单独协商，扩展 ID 以订阅端 offer 为准。
        subscription.media.headerExtensions = {
            {1, RtpHeaderExtensionUri::SDES_MID, MediaDirection::SendOnly, {}},
            {2, RtpHeaderExtensionUri::TRANSPORT_CC, MediaDirection::SendOnly, {}}};
        subscription.media.rtcpFeedback.emplace_back(RtcpFeedbackType::TRANSPORT_CC);
        uint32_t ssrc = 0;
        do
        {
            if (!utils::SecureRandomBytes(reinterpret_cast<uint8_t*>(&ssrc), sizeof(ssrc)))
                return Error("Could not generate sender SSRC");
        } while (!ssrc || std::any_of(subscriptions.begin(), subscriptions.end(),
            [&](const auto& previous) { return previous.media.ssrcs.front().ssrc == ssrc; }));
        subscription.media.ssrcs.push_back({ssrc, {{"cname", "packetia"}}});
        subscriptions.push_back(std::move(subscription));
    }
    return CreateSession(connection, offer, subscriptions);
}

/* 查找同房间源轨道的协商参数 */
std::optional<sdp::SdpMedia> RoomSignalHandler::FindPublishedMedia(const std::string& connection, const std::string& trackId) const
{
    const auto& member = *memberships_.at(connection);
    for (const auto& item : memberships_)
    {
        if (item.first == connection || item.second->room != member.room) continue;
        const auto track = item.second->participant->GetPublishedTrack(trackId);
        const auto source = FindSession(item.first, false);
        if (!track || !source) continue;
        for (const auto& media : source->rtc->LocalDescription().medias)
            if (media.mid == track->info().mid && media.port && media.direction == MediaDirection::RecvOnly)
                return media;
    }
    return std::nullopt;
}

/* 创建发布或订阅会话并生成 SDP answer */
Json RoomSignalHandler::CreateSession(
    const std::string& connection, const std::string& offerSdp,
    const std::vector<Subscription>& subscriptions, bool sdpRevisioned)
{
    WebRtcSessionDescription offer;
    WebRtcSessionOptions options;
    std::string error;
    const char* operation = subscriptions.empty() ? "publish" : "subscribe";
    options.ice.candidates = {"1 1 UDP 2130706431 " + config_.webrtc.public_ip + " " + std::to_string(udp_port_) + " typ host"};
    options.ice.endOfCandidates = true;
    options.singleCodecPerMedia = true;
    options.iceTimeoutMs = std::max<uint64_t>(30000, config_.webrtc.reconnect_timeout_ms + uint64_t{10000});

    if (!sdp::Sdp::Parse(offerSdp, sdp::SdpProfile::WebRtc, SdpType::Offer, offer, error))
    {
        LOG_EVENT(BaseLogger::INFO, "room_media_session_failed", "Room media offer could not be parsed",
            SdpLogFields(connection, operation, {{"role", operation}, {"stage", "sdp_parse"},
                {"offer_bytes", offerSdp.size()}}));
        return Error("Invalid SDP offer");
    }

    if (!utils::SecureRandomHex(8, options.ice.ufrag) || !utils::SecureRandomHex(24, options.ice.pwd))
        return Error("Could not generate ICE credentials");

    options.medias = Capabilities();
    if (!subscriptions.empty())
    {
        options.medias.clear();
        for (const auto& subscription : subscriptions) options.medias.push_back(subscription.media);
    }

    auto dtls = CreateDtlsTransport();
    auto srtp = CreateSrtpTransport();
    if (!dtls || !srtp) return Error("Encryption backend is unavailable");

    auto entry = std::make_shared<Session>();

    entry->id = utils::EndpointBase::NextEndpointId();
    entry->ufrag = options.ice.ufrag;
    entry->room_managed = memberships_.count(connection) != 0;
    entry->subscriber = !subscriptions.empty();
    entry->sdp_revisioned = sdpRevisioned;

    // 先登记发布或订阅归属，后续失败时按当前方向回收会话资源。
    const bool subscriber = entry->subscriber;
    auto& slot = sessions_[connection].Role(subscriber);
    if (slot) return Error("Media role is already bound");
    slot = entry;
    auto& session = *entry;
    const auto fail = [&](const char* stage, std::string detail)
    {
        LOG_EVENT(BaseLogger::ERR, "room_media_session_failed", "Room media session could not be created",
            SdpLogFields(connection, operation, {{"stage", stage}, {"offer_bytes", offerSdp.size()}}, &session));
        RemoveMediaSession(connection, subscriber);
        return Error(detail);
    };
    if (!capacity_->AcquireMedia()) return fail("capacity", "WebRTC session limit reached");
    session.capacity_reserved = true;
    const auto datagram = RegisterIceTransport(entry, options);
    if (!datagram) return fail("ice_registration", "Could not register ICE session");

    const auto member = memberships_.find(connection);
    PrepareMediaEndpoint(session, member == memberships_.end() ? nullptr : member->second.get(), subscriptions, options);
    session.rtc = std::make_shared<WebRtcSession>(
        std::make_shared<WebRtcTransport>(session.id, datagram),
        std::move(dtls), std::move(srtp), session.transport, std::move(options));
    // 完成 Offer/Answer 协商，再接通媒体入口和 RTCP 回传。
    WebRtcSessionDescription answer;
    if (!session.rtc->ApplyRemoteOffer(offer) || !session.rtc->CreateLocalAnswer(answer))
        return fail("sdp_negotiation", session.rtc->LastError());
    if (session.media_stream)
    {
        if (const auto failure = BindPublishedStream(session, answer)) return fail("published_stream", *failure);
    }
    if (const auto failure = StartMediaSession(session)) return fail("media_start", *failure);

    if (member != memberships_.end())
    {
        if (const auto failure = BindRoomMedia(session, *member->second, answer, subscriptions))
            return fail("room_binding", *failure);
        LOG_EVENT(BaseLogger::INFO, "room_media_session_created", "Room media session created",
            {{"room_id", member->second->room->Id()}, {"participant_id", member->second->participant->Id()},
             {"connection_id", connection}, {"session_id", session.id},
             {"role", subscriber ? "subscribe" : "publish"},
             {"track_count", subscriber ? session.room_subscriptions.size() : session.room_tracks.size()}});
    }
    if (media::QosTraceEnabled())
    {
        const auto owner = memberships_.find(connection);
        media::WriteQosEvent("qos_session", {{"transport_id", session.id},
            {"role", session.subscriber ? "subscribe" : "publish"},
            {"room_id", owner != memberships_.end() ? owner->second->room->Id() : std::string{}},
            {"participant_id", owner != memberships_.end() ? owner->second->participant->Id() : std::string{}}});
    }
    session.sdp_revision = 1;
    auto answerSdp = sdp::Sdp::Serialize(answer);
    LOG_EVENT(BaseLogger::INFO, "room_sdp_committed", "Initial SDP negotiation committed",
        SdpLogFields(connection, operation, {{"offer_bytes", offerSdp.size()}, {"answer_bytes", answerSdp.size()},
            {"media_sections", answer.medias.size()}}, &session));
    return MediaAnswer(session, std::move(answerSdp));
}

/* 注册 ICE 分流并绑定选路和重启回调 */
std::shared_ptr<network::transport::UdpDatagramTransport> RoomSignalHandler::RegisterIceTransport(
    const std::shared_ptr<Session>& session, WebRtcSessionOptions& options)
{
    // 用 ICE ufrag 分流 UDP，选路和 ICE 重启时更新对应映射。
    WebRtcUdpMux::Dispatch dispatch;
    if (datagrams_)
    {
        const std::weak_ptr<DatagramTasks> inbox = datagrams_;
        dispatch = [inbox](std::function<void()> task, size_t bytes) {
            const auto channel = inbox.lock();
            return channel && channel->Send(std::move(task), bytes) == utils::ChannelResult::Accepted;
        };
    }
    const auto datagram = mux_->Register(session->id, session->ufrag, std::move(dispatch));
    if (!datagram) return {};
    const auto weakMux = std::weak_ptr<WebRtcUdpMux>(mux_);
    const auto weakSession = std::weak_ptr<Session>(session);
    options.onSelectedPeer = [weakMux, weakSession](const network::SocketAddr& peer)
    {
        const auto mux = weakMux.lock();
        const auto session = weakSession.lock();
        return mux && session && mux->BindPeer(session->ufrag, peer);
    };
    options.onIceRestart = [weakMux, weakSession](const std::string& previous, const std::string& next)
    {
        const auto mux = weakMux.lock();
        const auto session = weakSession.lock();
        std::string replacement = next;
        if (!mux || !session || !mux->Restart(previous, next)) return false;
        session->ufrag.swap(replacement);
        return true;
    };
    return datagram;
}

/* 创建媒体端点并设置 SDP 提交回调 */
void RoomSignalHandler::PrepareMediaEndpoint(Session& session, const Membership* member,const std::vector<Subscription>& subscriptions, WebRtcSessionOptions& options)
{
    const auto weakScheduler = std::weak_ptr<TaskScheduler>(scheduler_);
    session.transport = std::make_shared<media::transport::WebRtcMediaTransport>(session.id,
        [weakScheduler](std::function<void()> task)
        {
            const auto scheduler = weakScheduler.lock();
            return scheduler && scheduler->Post(std::move(task));
        }, [weakScheduler](uint32_t delay_ms, std::function<void()> task)
        {
            const auto scheduler = weakScheduler.lock();
            if (!scheduler || scheduler->IsStopped()) return false;
            if (!delay_ms) return scheduler->Post(std::move(task));
            return scheduler->AddTimer([task = std::move(task)] { task(); return false; }, delay_ms) != 0;
        });
    if (!session.subscriber)
    {
        media::MediaStream::Source source{"webrtc", {}, {}};
        auto name = "webrtc-" + std::to_string(session.id);
        if (member)
        {
            source.scope = member->room->Id();
            source.publisher_id = member->participant->Id();
            name = source.publisher_id;
        }
        session.media_stream = std::make_shared<media::MediaStream>(std::move(name), std::move(source));
    }
    media::EncodedFrameSource frame_source;
    const auto stream_key = RecordingStreamKey(session.id);
    frame_source.session_id = stream_key.session_id;
    frame_source.stream_id = stream_key.stream_id;
    frame_source.media_stream_id = session.media_stream ? session.media_stream->GetId() : 0;
    session.endpoint = std::make_shared<media::SfuEndpoint>(session.id, nullptr, frame_source, publisher_);
    const auto weakEndpoint = std::weak_ptr<media::SfuEndpoint>(session.endpoint);
    options.onNegotiated = [weakEndpoint, subscriptions](const auto& local, const auto& remote)
    {
        const auto endpoint = weakEndpoint.lock();
        if (!endpoint) return false;
        if (!subscriptions.empty())
        {
            // 订阅只转发，协商结果必须兼容源编码。
            for (const auto& subscription : subscriptions)
            {
                const auto media = std::find_if(local.medias.begin(), local.medias.end(),
                    [&](const auto& item) { return item.mid == subscription.media.mid; });
                if (media == local.medias.end() || !media->port || media->direction != MediaDirection::SendOnly || media->codecs.size() != 1) return false;
                RtpCodecParameters source, downstream;
                const auto& codec = subscription.media.codecs.front();
                if (!NegotiateRtpCodec(codec, codec, source) ||
                    !NegotiateRtpCodec(media->codecs.front(), media->codecs.front(), downstream) ||
                    source.encodingName != downstream.encodingName || source.clockRate != downstream.clockRate ||
                    source.channels != downstream.channels || source.fmtp != downstream.fmtp) return false;
            }
            return true;
        }
        // 发布按 MID 匹配远端主 SSRC，更新端点轨道。
        std::vector<sdp::SdpMedia> tracks;
        for (const auto& negotiated : local.medias)
        {
            if (!negotiated.port || negotiated.direction == MediaDirection::Inactive) continue;
            if (negotiated.direction != MediaDirection::RecvOnly || negotiated.codecs.size() != 1) return false;
            auto track = negotiated;
            track.ssrcs.clear();
            track.ssrcGroups.clear();
            const auto source = std::find_if(remote.medias.begin(), remote.medias.end(),
                [&](const auto& media) { return media.mid == track.mid; });
            if (source == remote.medias.end()) return false;
            CopyPrimarySources(*source, track);
            tracks.push_back(std::move(track));
        }
        if (endpoint->GetState() == utils::EndpointBase::State::kInit && tracks.empty()) return false;
        return endpoint->ReplacePublishedTracks(tracks);
    };
    options.onNetworkPathChanged = [weak = std::weak_ptr<media::transport::WebRtcMediaTransport>(session.transport)]
        (const WebRtcNetworkPath& path)
    {
        if (const auto transport = weak.lock()) transport->OnNetworkPathChanged(path);
    };
}

/* 将协商出的发布轨道绑定到媒体流 */
std::optional<std::string> RoomSignalHandler::BindPublishedStream(Session& session, const sdp::SdpSession& answer)
{
    std::string error;
    std::vector<media::MediaTrackDescription> tracks;
    for (const auto& media : answer.medias)
    {
        if (!media.port || media.direction != MediaDirection::RecvOnly) continue;
        ::TrackInfo binding;
        media::MediaTrackDescription track;
        if (!session.endpoint->GetPublishedTrack(media.mid, binding))
            return "Could not find published endpoint track";
        // 沿用 Endpoint 分配的稳定索引，重协商后仍用它定位同一条轨道。
        const auto context = media::RtpStreamContextBuilder::BuildTrackFromSdp(media, binding.track_index);
        std::size_t selected = 0;
        if (!media::SelectRtpPayload(context, selected, &error) ||
            !media::DescribeMediaTrack(context, selected, track, &error)) return error;
        tracks.push_back(std::move(track));
    }
    if (session.room_binding)
    {
        if (!media::MediaStreamRegistry::Instance().UpdatePublishedTracks(session.media_stream, session.id, std::move(tracks)))
            return "Could not update the registered WebRTC publication";
        return std::nullopt;
    }
    if (!session.media_stream->ReplaceTracks(std::move(tracks), &error)) return error;
    for (const auto& track : session.media_stream->GetTracks())
        if (!session.media_stream->BindTrackEndpoint(track.id, session.id))
            return "Could not bind core media track";
    return std::nullopt;
}

/* 重协商提交后同步媒体注册表和房间轨道 */
std::optional<std::string> RoomSignalHandler::SyncRenegotiatedPublication(const std::string& connection, Session& session)
{
    const auto fail = [&](std::string detail) {
        LOG_EVENT(BaseLogger::ERR, "room_publication_sync_failed", "Room tracks could not be synchronized",
            {{"connection_id", connection}, {"session_id", session.id}});
        RemoveMediaSession(connection, false);
        return std::optional<std::string>{std::move(detail)};
    };
    try
    {
        const auto member = memberships_.find(connection);
        if (member == memberships_.end())
        {
            return fail("Publication no longer belongs to the room");
        }

        const auto& membership = *member->second;
        const auto& local = session.rtc->LocalDescription();
        if (const auto error = BindPublishedStream(session, local))
        {
            return fail(*error);
        }

        std::set<std::string> active;
        for (const auto& media : local.medias)
            if (media.port && media.direction == MediaDirection::RecvOnly)
                active.insert(membership.participant->Id() + ":" + media.mid);
        for (auto track = session.room_tracks.begin(); track != session.room_tracks.end();)
        {
            if (active.count(*track))
            {
                ++track;
                continue;
            }
            membership.room->UnpublishTrack(*track);
            track = session.room_tracks.erase(track);
        }
        if (const auto error = PublishRoomTracks(session, membership, local))
        {
            return fail(*error);
        }
        LOG_EVENT(BaseLogger::INFO, "room_publication_synced", "Renegotiated room tracks synchronized",
            {{"room_id", membership.room->Id()}, {"participant_id", membership.participant->Id()},
             {"connection_id", connection}, {"session_id", session.id}, {"track_count", session.room_tracks.size()}});
        return std::nullopt;
    }
    catch (const std::exception&)
    {
        return fail("Could not synchronize renegotiated room tracks");
    }
}

/* 接通 RTP 和 RTCP，启动并注册媒体资源 */
std::optional<std::string> RoomSignalHandler::StartMediaSession(Session& session)
{
    session.ingress = std::make_shared<media::transport::MediaEndpointIngress>(session.id);
    session.transport->SetPacketSink(session.ingress);
    if (!session.transport->BindSession(session.rtc)) return "Could not bind media transport";
    const auto weakTransport = std::weak_ptr<media::transport::WebRtcMediaTransport>(session.transport);
    session.endpoint->SetRtcpSendCallback([weakTransport](const uint8_t* data, size_t size)
    {
        const auto transport = weakTransport.lock();
        return transport && transport->Send(MediaPacketType::Rtcp, data, size) == SendResult::Ok;
    });
    if (!session.endpoint->Start()) return "Could not start WebRTC media endpoint";
    session.endpoint_registered = utils::EndpointManager::Instance().Add(session.endpoint);
    if (!session.endpoint_registered || !session.rtc->start())
        return "Could not start WebRTC media session";
    if (session.media_stream && (!session.media_stream->StartPublishing() ||
        !media::MediaStreamRegistry::Instance().Register(session.media_stream)))
        return "Could not register WebRTC publication";
    return std::nullopt;
}

/* 将发布或订阅会话绑定到房间成员 */
std::optional<std::string> RoomSignalHandler::BindRoomMedia(Session& session, const Membership& member,
    const sdp::SdpSession& answer, const std::vector<Subscription>& subscriptions)
{
    session.room_binding = std::make_shared<room::ParticipantSession>(session.id,
        session.subscriber ? room::ParticipantSessionRole::Subscribe : room::ParticipantSessionRole::Publish,
        session.endpoint);
    if (!member.participant->BindMediaSession(session.room_binding))
        return "Could not bind participant media session";
    if (subscriptions.empty()) return PublishRoomTracks(session, member, answer);
    return SubscribeRoomTracks(session, member, answer, subscriptions);
}

/* 将新发布的轨道登记到房间 */
std::optional<std::string> RoomSignalHandler::PublishRoomTracks(
    Session& session, const Membership& member, const sdp::SdpSession& answer)
{
    // 发布轨道登记到房间，供列表查询与订阅。
    session.room_tracks.reserve(answer.medias.size());
    for (const auto& media : answer.medias)
    {
        if (!media.port || media.direction != MediaDirection::RecvOnly) continue;
        media::TrackPublicationInfo info;
        auto track_id = member.participant->Id() + ":" + media.mid;
        if (std::find(session.room_tracks.begin(), session.room_tracks.end(), track_id) != session.room_tracks.end()) continue;
        info.sid = track_id;
        info.mid = media.mid;
        info.type = media.media == "video" ? media::MediaType::Video : media::MediaType::Audio;
        info.mimeType = media.media + "/" + media.codecs.front().encodingName;
        ::TrackInfo binding;
        if (!session.endpoint->GetPublishedTrack(media.mid, binding))
            return "Could not resolve core room track";
        media::MediaTrackDescription coreTrack;
        if (!session.media_stream->GetTrack(static_cast<media::TrackId>(binding.track_index), &coreTrack))
            return "Could not resolve core track reference";
        info.media_track = coreTrack.ref;
        if (!member.room->PublishTrack(member.participant->Id(), std::make_shared<media::TrackPublication>(info),
            0, static_cast<uint8_t>(media.codecs.front().payloadType), media.mid)) return "Could not publish room track";
        session.room_tracks.push_back(std::move(track_id));
    }
    return std::nullopt;
}

/* 按协商参数配置下行发送器并建立订阅 */
std::optional<std::string> RoomSignalHandler::SubscribeRoomTracks(Session& session, const Membership& member,
    const sdp::SdpSession& answer, const std::vector<Subscription>& subscriptions)
{
    // 使用订阅端协商的 SSRC、PT 和 MID 建立下行路由。
    for (const auto& subscription : subscriptions)
    {
        const auto media = std::find_if(answer.medias.begin(), answer.medias.end(),
            [&](const auto& item) { return item.mid == subscription.media.mid; });
        rtsp::RtpSenderTrackConfig sender;
        sender.local_ssrc = media->ssrcs.front().ssrc;
        sender.payload_type = static_cast<uint8_t>(media->codecs.front().payloadType);
        sender.sample_rate = media->codecs.front().clockRate;
        const bool transport_cc = std::any_of(media->codecs.front().rtcpFeedback.begin(),
            media->codecs.front().rtcpFeedback.end(), [](const auto& feedback) {
                return feedback.type == RtcpFeedbackType::TRANSPORT_CC && feedback.parameter.empty();
            });
        for (const auto& extension : media->headerExtensions)
        {
            if (extension.uri == RtpHeaderExtensionUri::SDES_MID)
            { sender.mid_extension_id = static_cast<uint8_t>(extension.id); sender.mid = media->mid; }
            // 同时协商出 TWCC 扩展和反馈时，才为下行包写入传输序号。
            if (transport_cc && extension.uri == RtpHeaderExtensionUri::TRANSPORT_CC)
                sender.transport_cc_extension_id = static_cast<uint8_t>(extension.id);
        }
        const auto codec = media->media == "video" ? CodecId::H264 : CodecId::OPUS;
        session.room_subscriptions.push_back(subscription.track_id);
        if (!session.endpoint->ConfigureSubscription(subscription.track_id, sender, session.transport, codec, subscription.rid) ||
            !member.room->SubscribeTrack(member.participant->Id(), subscription.track_id))
            return "Could not connect room subscription";
    }
    return std::nullopt;
}

/* 挂起断线成员，保留可恢复的媒体会话 */
void RoomSignalHandler::OnSignalingClosed(const std::string& connection)
{
    const auto found = memberships_.find(connection);
    if (!started_ || found == memberships_.end())
    {
        RemoveSession(connection);
        return;
    }
    auto& member = *found->second;
    if (!member.participant->UnbindSignaling(member.binding)) return;
    member.reconnect_deadline_ms = Timestamp::NowMs() + config_.webrtc.reconnect_timeout_ms;
    member.participant->SetState(room::ParticipantState::Reconnecting);
    member.room->NotifyParticipantChanged(member.participant->Id());
    LOG_EVENT(BaseLogger::INFO, "room_participant_reconnecting", "Room participant is waiting to reconnect",
        {{"room_id", member.room->Id()}, {"participant_id", member.participant->Id()}, {"connection_id", connection},
         {"reconnect_timeout_ms", config_.webrtc.reconnect_timeout_ms}});
    const auto session = sessions_.find(connection);
    if (session != sessions_.end())
    {

        for (const auto& media : {session->second.publish, session->second.subscribe})
        {
            if (!media) continue;
            if (!media->pending_offer_id.empty())
                LOG_EVENT(BaseLogger::INFO, "room_sdp_rolled_back", "Pending SDP offer rolled back on signaling disconnect",
                    SdpLogFields(connection, "rollback", {{"stage", "signaling_disconnect"},
                        {"negotiation_id", media->pending_offer_id}}, media.get()));
            media->rtc->RollbackNegotiation();
            media->pending_offer_id.clear();
            media->negotiation_deadline_ms = 0;
        }
    }
}

/* 校验恢复凭据并关联原有成员和会话 */
Json RoomSignalHandler::ResumeRoom(const std::string& connection, const std::string& roomId,
    const std::string& participantId, const std::string& resumeToken, const auth::AuthContext& caller)
{
    if (memberships_.count(connection) || sessions_.count(connection)) return Error("Connection is already bound");
    const auto index = participant_connections_.find(participantId);
    if (index == participant_connections_.end()) return Error("Participant recovery expired");
    const auto found = memberships_.find(index->second);
    if (found == memberships_.end()) return Error("Participant recovery expired");
    auto& member = *found->second;
    // 恢复只证明相同身份、房间和路由；服务端的会内有效权限不会被新 JWT 覆盖。
    if (caller.issuer != member.caller.issuer || caller.subject_id != member.caller.subject_id ||
        caller.video.room != member.caller.video.room || !caller.video.room_join ||
        caller.assignment_id != member.caller.assignment_id)
        return AuthError(auth::AuthError::Forbidden);
    if (member.room->Id() != roomId || resumeToken.size() != member.resume_token.size() ||
        CRYPTO_memcmp(resumeToken.data(), member.resume_token.data(), resumeToken.size()) != 0)
        return Error("Invalid participant recovery credentials");
    if (!member.reconnect_deadline_ms) return Error("Participant is already connected");
    const auto previous = index->second;
    if (Timestamp::NowMs() >= member.reconnect_deadline_ms)
    {
        ++stats_.recovery_expired;
        RemoveSession(previous);
        return Error("Participant recovery expired");
    }
    // 失效方向单独回收，仍可恢复另一条媒体会话及原参会身份。
    const bool hadMedia = sessions_.count(previous) != 0;
    for (const bool subscriber : {false, true})
        if (const auto media = FindSession(previous, subscriber); media &&
            (media->rtc->State() == WebRtcSessionState::Failed || media->rtc->State() == WebRtcSessionState::Closed))
        {
            ++stats_.media_closed;
            RemoveMediaSession(previous, subscriber);
        }
    const auto media = sessions_.find(previous);
    if (hadMedia && media == sessions_.end())
    {
        RemoveSession(previous);
        return Error("Media session expired; join again");
    }
    room::SignalingBinding nextBinding{connection, member.binding.generation + 1};
    auto bindingConnection = connection;
    auto indexedConnection = connection;
    auto response = Json{{"type", "resumed"}, {"room_id", roomId}, {"participant_id", participantId},
        {"subject_id", member.caller.subject_id},
        {"resume_token", member.resume_token}, {"signaling_generation", nextBinding.generation},
        {"ice_restart", media != sessions_.end()}, {"media_sessions", Json::array()}};
    if (media != sessions_.end())
        for (const auto& session : {media->second.publish, media->second.subscribe})
            if (session)
            {
                Json mediaSession{{"session_id", session->id},
                    {"role", session->subscriber ? "subscribe" : "publish"}, {"ice_restart", true}};
                if (session->sdp_revisioned) mediaSession["sdp_revision"] = session->sdp_revision;
                response["media_sessions"].push_back(std::move(mediaSession));
            }
    // 先预留两个映射项再迁移归属，分配失败后原参与者仍可重试恢复。
    memberships_.reserve(memberships_.size() + 1);
    if (media != sessions_.end()) sessions_.emplace(connection, media->second);
    try { memberships_.emplace(connection, nullptr); }
    catch (...) { sessions_.erase(connection); throw; }
    if (!member.participant->BindSignaling(std::move(bindingConnection)))
    {
        memberships_.erase(connection);
        sessions_.erase(connection);
        return Error("Could not bind recovered participant");
    }
    member.binding = std::move(nextBinding);
    member.reconnect_deadline_ms = 0;
    // 旧连接已经入队的通知未必送达；新连接在 resumed 响应后重新获得当前快照。
    member.notified_track_revision.reset();
    member.participant->SetState(room::ParticipantState::Joined);
    member.room->NotifyParticipantChanged(member.participant->Id());
    member.notified_participant_revision = member.room->ParticipantRevision();
    response["participant"] = ParticipantMessage(member.participant->GetInfo());
    response["revision"] = member.notified_participant_revision;
    memberships_.at(connection) = std::move(memberships_.at(previous));
    memberships_.erase(previous);
    sessions_.erase(previous);
    index->second.swap(indexedConnection);
    LOG_EVENT(BaseLogger::INFO, "room_participant_resumed", "Room participant reconnected",
        {{"room_id", roomId}, {"participant_id", participantId}, {"connection_id", connection},
         {"previous_connection_id", previous}, {"binding_generation", member.binding.generation}});
    return response;
}

/* 生成房间的已发布轨道快照 */
Json RoomSignalHandler::ListTracks(const std::string& connection) const
{
    const auto member = memberships_.find(connection);
    if (member == memberships_.end()) return Error("Join a room first");
    auto tracks = Json::array();
    for (const auto& participant : member->second->room->GetParticipants())
        for (const auto& track : participant->GetPublishedTracks())
        {
            const auto info = track->info();
            tracks.push_back({{"track_id", info.sid}, {"publisher_id", participant->Id()},
                {"kind", info.type == media::MediaType::Video ? "video" : "audio"}, {"mime_type", info.mimeType},
                {"muted", info.muted}});
        }
    std::sort(tracks.begin(), tracks.end(), [](const auto& a, const auto& b) { return a.at("track_id") < b.at("track_id"); });
    const auto& room = member->second->room;
    const auto revision = room_observations_.at(room->Id())->revision->load();
    return Json{{"type", "tracks"}, {"room_id", room->Id()}, {"revision", revision}, {"tracks", std::move(tracks)}};
}

/* 订阅房间轨道和成员版本变更 */
void RoomSignalHandler::ObserveRoom(const std::shared_ptr<room::Room>& target)
{
    const auto found = room_observations_.find(target->Id());
    if (found != room_observations_.end() && found->second->room.lock() == target) return;
    auto observation = std::make_unique<RoomObservation>();
    observation->room = target;
    const std::weak_ptr<std::atomic<uint64_t>> weak = observation->revision;
    // Bus 回调只更新一个有界的版本槽，不触碰房间、连接或 handler 生命周期。
    const auto changed = [weak](const auto& event) {
        if (const auto revision = weak.lock())
        {
            auto previous = revision->load();
            while (previous < event.snapshot.revision &&
                   !revision->compare_exchange_weak(previous, event.snapshot.revision)) {}
        }
    };
    observation->published = target->Events().Subscribe<room::TrackPublishedEvent>(changed);
    observation->unpublished = target->Events().Subscribe<room::TrackUnpublishedEvent>(changed);
    observation->muted = target->Events().Subscribe<room::TrackMutedEvent>(changed);
    observation->participant_revision->store(target->ParticipantRevision());
    const std::weak_ptr<std::atomic<uint64_t>> members = observation->participant_revision;
    observation->participant_changed = target->Events().Subscribe<room::ParticipantChangedEvent>([members](const auto& event) {
        if (const auto revision = members.lock())
        {
            auto previous = revision->load();
            while (previous < event.revision && !revision->compare_exchange_weak(previous, event.revision)) {}
        }
    });
    room_observations_[target->Id()] = std::move(observation);
}

/* 向有权限的成员推送最新轨道快照 */
void RoomSignalHandler::NotifyTrackChanges()
{
    // 仅在 owner 的 Tick 中读业务状态；初始响应和请求响应已先进入响应通道。
    for (auto it = room_observations_.begin(); it != room_observations_.end();)
    {
        const auto room = rooms_.find(it->first);
        if (room == rooms_.end() || it->second->room.lock() != room->second)
            it = room_observations_.erase(it);
        else ++it;
    }
    std::unordered_map<std::string, Json> snapshots;
    for (auto& item : memberships_)
    {
        auto& member = *item.second;
        if (member.reconnect_deadline_ms || !emit_) continue;
        const auto observed = room_observations_.find(member.room->Id());
        if (observed == room_observations_.end()) continue;
        const auto revision = observed->second->revision->load();
        if (member.notified_track_revision == revision) continue;
        if (!auth_->Authorize(member.caller, auth::Action::ListTracks, RoomResource(member.room->Id())).Allowed())
            continue;
        auto snapshot = snapshots.find(member.room->Id());
        if (snapshot == snapshots.end())
        {
            auto message = ListTracks(item.first);
            message["type"] = "tracks_changed";
            snapshot = snapshots.emplace(member.room->Id(), std::move(message)).first;
        }
        if (emit_(item.first, snapshot->second, false))
        {
            member.notified_track_revision = snapshot->second.at("revision").get<uint64_t>();
            LOG_EVENT(BaseLogger::DEBUG, "room_tracks_notification_queued", "Room track notification queued",
                {{"room_id", member.room->Id()}, {"participant_id", member.participant->Id()},
                 {"connection_id", item.first}, {"revision", *member.notified_track_revision}});
        }
        // 队列拒绝时不推进版本；关闭由现有通道负责，仍可写的连接会在后续 Tick 重试最新快照。
    }
}

/* 生成带版本和游标的房间成员列表 */
Json RoomSignalHandler::ListParticipants(const std::shared_ptr<room::Room>& targetRoom, const SignalRequest& request) const
{
    const auto& body = request.body;
    const auto revision = targetRoom->ParticipantRevision();
    const auto mismatch = [&] {
        auto error = Error("Participant snapshot changed; restart pagination");
        error["code"] = "snapshot_changed";
        error["revision"] = revision;
        return error;
    };
    if (body.contains("revision"))
    {
        if (!body["revision"].is_number_integer() ||
            (body["revision"].is_number_integer() && !body["revision"].is_number_unsigned() && body["revision"].get<int64_t>() < 0))
            return Error("Invalid participant revision");
        if (body["revision"].get<uint64_t>() != revision) return mismatch();
    }
    if (request.type == SignalRequest::Type::Participant)
    {
        if (!body.contains("participant_id") || !body["participant_id"].is_string()) return Error("Expected participant_id");
        const auto participant = targetRoom->GetParticipant(body["participant_id"].get<std::string>());
        if (!participant) return {{"type", "error"}, {"code", "participant_not_found"}, {"error", "Participant not found in this room"}};
        return {{"type", "participant"}, {"room_id", targetRoom->Id()}, {"revision", revision},
            {"participant", ParticipantMessage(participant->GetInfo())}};
    }
    std::size_t limit = 20;
    if (body.contains("limit"))
    {
        if (!body["limit"].is_number_integer() || body["limit"] < 1 || body["limit"] > 100)
            return Error("limit must be an integer from 1 to 100");
        limit = body["limit"].get<std::size_t>();
    }
    std::string cursor;
    if (body.contains("cursor"))
    {
        if (!body["cursor"].is_string() || body["cursor"].get_ref<const std::string&>().size() > 64)
            return Error("Invalid participant cursor");
        cursor = body["cursor"].get<std::string>();
        if (!cursor.empty() && !body.contains("revision")) return Error("A continuation cursor requires revision");
    }
    auto participants = targetRoom->GetParticipants();
    std::sort(participants.begin(), participants.end(), [](const auto& a, const auto& b) { return a->Id() < b->Id(); });
    auto page = Json::array();
    std::size_t bytes = 0;
    std::string next;
    for (const auto& participant : participants)
    {
        if (participant->Id() <= cursor) continue;
        auto value = ParticipantMessage(participant->GetInfo());
        const auto size = value.dump().size();
        // 同时限制人数和编码后的字节数，包含 JSON 转义的实际开销。
        if (page.size() == limit || (!page.empty() && bytes + size > kMaxMessageBytes / 2))
        { next = page.back().at("participant_id").get<std::string>(); break; }
        bytes += size;
        page.push_back(std::move(value));
    }
    return {{"type", "participants"}, {"room_id", targetRoom->Id()}, {"revision", revision},
        {"participants", std::move(page)}, {"total", participants.size()}, {"next_cursor", next}};
}

/* 处理当前连接发起的成员管理请求 */
Json RoomSignalHandler::HandleParticipant(const std::string& connection, const SignalRequest& request)
{
    return ApplyParticipantCommand(memberships_.at(connection)->room, connection, request);
}

Json RoomSignalHandler::HandleRecording(const std::string& connection, const SignalRequest& request)
{
    if (!room_recording_) return Error("Room recording is unavailable on this server");
    const auto& member = *memberships_.at(connection);
    const auto& room = member.room;
    const auto& body = request.body;
    if (request.type == SignalRequest::Type::StartRecording)
    {
        if (!member.caller.assignment_id.empty())
            return Error("Start cluster room recordings through the Control HTTP API");
        return StartRoomRecording(*room, body);
    }

    const auto id = body.find("recording_id");
    if (id == body.end() || !id->is_number_unsigned() || !id->get<uint64_t>())
        return Error("Expected a positive recording_id");

    const auto recording_id = id->get<uint64_t>();
    if (request.type == SignalRequest::Type::GetRecording)
    {
        const auto status = room_recording_->GetRoomRecording(room->Id(), recording_id);
        if (!status) return Error("Recording not found in this room");
        return {{"type", "recording_status"}, {"recording_id", recording_id},
                {"status", RecordingStatusName(status->state)}, {"files", status->files}};
    }

    const auto result = room_recording_->StopRoomRecording(room->Id(), recording_id);
    if (!result) return Error("Recording not found in this room");
    const char* status = !result->finalized ? "failed" : result->files.empty() ? "empty" : "completed";
    return {{"type", "recording_stopped"}, {"recording_id", recording_id},
            {"status", status}, {"files", result->files}};
}

Json RoomSignalHandler::StartRoomRecording(const room::Room& room, const Json& body)
{
    if (!room_recording_)
        return {{"type", "error"}, {"code", "unavailable"}, {"error", "Room recording is unavailable on this server"}};

    const auto publisher = body.find("publisher_id");
    if (publisher == body.end() || !publisher->is_string() || publisher->get_ref<const std::string&>().empty())
        return Error("Expected publisher_id");
    const auto& id = publisher->get_ref<const std::string&>();
    const auto participant = room.GetParticipant(id);
    if (!participant)
        return {{"type", "error"}, {"code", "participant_not_found"}, {"error", "Publisher not found in this room"}};
    const auto binding = participant_connections_.find(id);
    const auto session = binding == participant_connections_.end() ? nullptr : FindSession(binding->second, false);
    if (!session || !session->media_stream || session->room_tracks.empty())
        return {{"type", "error"}, {"code", "publication_not_active"}, {"error", "Participant has no active publication"}};

    const auto recording_id = room_recording_->StartRoomRecording(room.Id(), RecordingStreamKey(session->id));
    if (!recording_id)
        return {{"type", "error"}, {"code", "recording_start_rejected"},
                {"error", "Could not start recording. Check the recording service and stream defaults"}};
    if (session->endpoint)
        for (const auto& track : participant->GetPublishedTracks())
        {
            const auto info = track->info();
            if (info.type == media::MediaType::Video) session->endpoint->RequestKeyFrame(info.mid);
        }
    return {{"type", "recording_started"}, {"recording_id", *recording_id}, {"publisher_id", id}};
}

/* 执行成员查询、属性更新和移除命令 */
Json RoomSignalHandler::ApplyParticipantCommand(std::shared_ptr<room::Room> targetRoom,
    const std::string& connection, const SignalRequest& request)
{
    const auto& body = request.body;
    using Type = SignalRequest::Type;
    const bool list = request.type == Type::Participants;
    const bool query = request.type == Type::Participant;
    const bool update = request.type == Type::UpdateParticipant;
    for (auto it = body.begin(); it != body.end(); ++it)
    {
        const auto& key = it.key();
        if (key == "type" || (key == "participant_id" && !list) ||
            (key == "revision" && (list || query)) || (list && (key == "limit" || key == "cursor")) ||
            (update && (key == "name" || key == "metadata" || key == "attributes" || key == "permissions"))) continue;
        return Error("Unknown participant request field: " + key);
    }
    if (list || query) return ListParticipants(targetRoom, request);
    std::string id = connection.empty() ? std::string{} : memberships_.at(connection)->participant->Id();
    if (body.contains("participant_id"))
    {
        if (!body["participant_id"].is_string()) return Error("Expected participant_id");
        id = body["participant_id"].get<std::string>();
    }
    else if (!update) return Error("Expected participant_id");
    const auto target = targetRoom->GetParticipant(id);
    if (!target) return {{"type", "error"}, {"code", "participant_not_found"}, {"error", "Participant not found in this room"}};
    const auto index = participant_connections_.find(id);
    if (index == participant_connections_.end()) return Error("Participant binding not found");
    const auto targetConnection = index->second;
    auto& member = *memberships_.at(targetConnection);
    if (!update)
    {
        if (targetConnection == connection) return Error("Use leave to remove yourself");
        const bool connected = member.reconnect_deadline_ms == 0;
        const auto roomId = targetRoom->Id();
        RemoveSession(targetConnection);
        // 删除成员和恢复凭据之后才结束连接，迟到的关闭回调不会重新创建成员。
        if (connected && emit_) emit_(targetConnection, Json{{"type", "removed"}, {"reason", "kicked"},
            {"room_id", roomId}, {"participant_id", id}}, true);
        return {{"type", "participant_removed"}, {"room_id", roomId}, {"participant_id", id},
            {"revision", targetRoom->ParticipantRevision()}};
    }
    if (!body.contains("name") && !body.contains("metadata") && !body.contains("attributes") && !body.contains("permissions"))
        return Error("Expected a participant update");
    auto info = target->GetInfo();
    Json error;
    if (!ApplyParticipantPatch(body, info, error)) return error;
    const bool stopPublish = FindSession(targetConnection, false) && !info.permissions.can_publish;
    const bool stopSubscribe = FindSession(targetConnection, true) && !info.permissions.can_subscribe;
    const bool stopMedia = stopPublish || stopSubscribe;
    auto stoppedSessions = Json::array();
    for (const bool subscriber : {false, true})
        if (subscriber ? stopSubscribe : stopPublish)
            stoppedSessions.push_back({{"session_id", FindSession(targetConnection, subscriber)->id},
                {"role", subscriber ? "subscribe" : "publish"}});
    if (!targetRoom->UpdateParticipant(id, std::move(info.identity.name), std::move(info.properties), info.permissions))
        return Error("Participant left during update");
    auto& grant = member.caller.video;
    grant.can_publish = info.permissions.can_publish;
    grant.can_subscribe = info.permissions.can_subscribe;
    grant.room_admin = info.permissions.room_admin;
    grant.can_update_own_metadata = info.permissions.can_update_own_metadata;
    if (stopPublish) RemoveMediaSession(targetConnection, false);
    if (stopSubscribe) RemoveMediaSession(targetConnection, true);
    const auto snapshot = ParticipantMessage(target->GetInfo());
    const auto revision = targetRoom->ParticipantRevision();
    if (body.contains("permissions") && targetConnection != connection && !member.reconnect_deadline_ms && emit_)
        emit_(targetConnection, Json{{"type", "permissions_changed"}, {"room_id", targetRoom->Id()},
            {"revision", revision}, {"participant", snapshot}, {"media_stopped", stopMedia},
            {"stopped_sessions", stoppedSessions}}, false);
    return {{"type", "participant_updated"}, {"room_id", targetRoom->Id()}, {"revision", revision},
        {"participant", snapshot}, {"media_stopped", stopMedia}, {"stopped_sessions", stoppedSessions}};
}

/* 退役房间分配并保留待上报记录 */
void RoomSignalHandler::RetireAssignment(const std::string& roomId, const std::string& id)
{
    const auto key = id; // 调用者可能引用即将删除的 active 项。
    const auto active = assignments_.find(roomId);
    // 还要覆盖控制面最近签发、尚未用于 join 的 60 秒凭证。
    const auto expiry = std::max(static_cast<int64_t>(std::time(nullptr)) + 120,
        active == assignments_.end() ? int64_t{0} : active->second.expires);
    retired_assignments_.try_emplace(key, RetiredAssignment{roomId, expiry, false});
    if (active != assignments_.end() && active->second.id == key) assignments_.erase(active);
}

/* 列出待上报的房间分配回收记录 */
std::vector<RoomRelease> RoomSignalHandler::ReleasedRooms() const
{
    std::vector<RoomRelease> result;
    for (const auto& item : retired_assignments_)
        if (!item.second.reported)
        {
            result.push_back({item.second.room, item.first});
            if (result.size() == 16) break;
        }
    return result;
}

/* 执行控制面下发的房间命令 */
Json RoomSignalHandler::ControlRoom(const std::string& roomId, const std::string& assignment, const Json& command)
{
    const auto reject = [](const char* code, const char* reason) {
        return Json{{"type", "error"}, {"code", code}, {"error", reason}};
    };
    if (!started_) return reject("unavailable", "SFU is stopped");
    if (assignment.empty()) return reject("stale_assignment", "Missing room assignment");
    const auto type = command.value("type", "");
    const auto active = assignments_.find(roomId);
    const auto retired = retired_assignments_.find(assignment);
    if (type == "release_ack")
    {
        if (retired != retired_assignments_.end() && retired->second.room == roomId) retired->second.reported = true;
        return {{"type", "release_acknowledged"}};
    }
    if (active != assignments_.end() && active->second.id != assignment)
        return reject("stale_assignment", "Room belongs to another assignment");
    const auto room = rooms_.find(roomId);
    if (room != rooms_.end() && active == assignments_.end())
        return reject("stale_assignment", "Room has no matching assignment");
    if (type == "reclaim_room" || type == "end_room")
    {
        if (type == "reclaim_room" && room != rooms_.end() && room->second->ParticipantCount())
            return {{"type", "room_busy"}, {"released", false}};
        if (retired_assignments_.size() >= 65536 && retired == retired_assignments_.end())
            return reject("unavailable", "Retired assignment capacity reached");
        // owner 上先封住旧代次，再清理成员；随后抵达的旧 JWT 也不能重新创建房间。
        RetireAssignment(roomId, assignment);
        std::vector<std::string> connections;
        for (const auto& item : memberships_) if (item.second->room->Id() == roomId) connections.push_back(item.first);
        for (const auto& connection : connections)
        {
            const bool connected = !memberships_.at(connection)->reconnect_deadline_ms;
            RemoveSession(connection);
            if (connected && emit_) emit_(connection, {{"type", "removed"}, {"reason", "room_closed"}, {"room_id", roomId}}, true);
        }
        return {{"type", type == "end_room" ? "room_ended" : "room_reclaimed"}, {"room_id", roomId}, {"released", true}};
    }
    if (retired != retired_assignments_.end()) return reject("stale_assignment", "Room assignment was retired");
    if (type == "start_recording")
    {
        if (room == rooms_.end()) return reject("room_not_running", "Room has no active participants");
        return StartRoomRecording(*room->second, command);
    }
    SignalRequest request; request.type = SignalRequest::ParseType(type); request.body = command;
    if (request.type != SignalRequest::Type::Participants && request.type != SignalRequest::Type::Participant &&
        request.type != SignalRequest::Type::UpdateParticipant && request.type != SignalRequest::Type::RemoveParticipant)
        return reject("invalid_request", "Unsupported room management command");
    if (room == rooms_.end())
    {
        if (request.type == SignalRequest::Type::Participants)
            return {{"type", "participants"}, {"room_id", roomId}, {"revision", 0}, {"total", 0},
                {"participants", Json::array()}, {"next_cursor", ""}};
        return reject("participant_not_found", "Participant not found in this room");
    }
    return ApplyParticipantCommand(room->second, {}, request);
}

/* 通知成员刷新已经过期的成员列表 */
void RoomSignalHandler::NotifyParticipantChanges()
{
    for (auto& item : memberships_)
    {
        auto& member = *item.second;
        if (member.reconnect_deadline_ms || !emit_) continue;
        const auto observed = room_observations_.find(member.room->Id());
        if (observed == room_observations_.end()) continue;
        const auto revision = observed->second->participant_revision->load();
        if (revision == member.notified_participant_revision) continue;
        // 通知只使客户端快照失效；不缓存无界事件队列，也不广播全部成员资料。
        if (emit_(item.first, Json{{"type", "participants_changed"}, {"room_id", member.room->Id()},
            {"revision", revision}}, false))
        {
            member.notified_participant_revision = revision;
            LOG_EVENT(BaseLogger::DEBUG, "room_participants_notification_queued", "Room participant notification queued",
                {{"room_id", member.room->Id()}, {"participant_id", member.participant->Id()},
                 {"connection_id", item.first}, {"revision", revision}});
        }
    }
}

/* 移除成员并回收空房间的分配 */
void RoomSignalHandler::LeaveRoom(const std::string& connection)
{
    const auto found = memberships_.find(connection);
    if (found == memberships_.end()) return;
    auto membership = std::move(found->second);
    memberships_.erase(found);
    if (membership->capacity_reserved) capacity_->ReleaseParticipant();
    participant_connections_.erase(membership->participant->Id());
    membership->room->Leave(membership->participant->Id());
    LOG_EVENT(BaseLogger::INFO, "room_participant_left", "Room participant left",
        {{"room_id", membership->room->Id()}, {"participant_id", membership->participant->Id()},
         {"connection_id", connection}});
    if (membership->room->ParticipantCount() == 0)
    {
        if (room_recording_) room_recording_->StopRoom(membership->room->Id());
        const auto active = assignments_.find(membership->room->Id());
        if (active != assignments_.end())
        {
            RetireAssignment(membership->room->Id(), active->second.id);
        }
        room_observations_.erase(membership->room->Id());
        rooms_.erase(membership->room->Id());
    }
}

/* 回收连接下的媒体会话和成员身份 */
void RoomSignalHandler::RemoveSession(const std::string& connection)
{
    const auto key = connection;
    // 先关闭媒体并解除发布、订阅绑定，再移除房间成员。
    RemoveMediaSession(key);
    LeaveRoom(key);
}

/* 按媒体方向关闭传输并解除轨道绑定 */
void RoomSignalHandler::RemoveMediaSession(const std::string& connection, std::optional<bool> subscriber)
{
    if (!subscriber.has_value())
    {
        // 参数可能借用 sessions_ 中的 key，删除最后一个方向前先复制。
        const auto key = connection;
        RemoveMediaSession(key, false);
        RemoveMediaSession(key, true);
        return;
    }
    const auto found = sessions_.find(connection);
    if (found == sessions_.end()) return;
    auto session = std::move(found->second.Role(*subscriber));
    if (found->second.Empty()) sessions_.erase(found);
    if (!session) return;
    if (session->capacity_reserved) capacity_->ReleaseMedia();
    // 先关发送闸门和 Pacer，再同步停止 ICE、DTLS 和 SRTP，然后拆除房间轨道。
    if (session->transport) session->transport->Close();
    if (session->rtc) session->rtc->stop();
    const auto member = memberships_.find(connection);
    if (member != memberships_.end() && session->room_binding)
    {
        for (const auto& track : session->room_tracks) member->second->room->UnpublishTrack(track);
        for (const auto& track : session->room_subscriptions)
            member->second->room->UnsubscribeTrack(member->second->participant->Id(), track);
        member->second->participant->UnbindMediaSession(session->room_binding);
        LOG_EVENT(BaseLogger::INFO, "room_media_session_closed", "Room media session closed",
            {{"room_id", member->second->room->Id()}, {"participant_id", member->second->participant->Id()},
             {"connection_id", connection}, {"session_id", session->id},
             {"role", *subscriber ? "subscribe" : "publish"}});
    }
    if (mux_) mux_->Unregister(session->ufrag);
    if (session->endpoint_registered) utils::EndpointManager::Instance().Remove(session->id);
    if (session->endpoint) session->endpoint->Stop();
    // 停止传输和 Endpoint 后再注销，旧发布实例的回调不会移除同名新流。
    if (session->media_stream) media::MediaStreamRegistry::Instance().Remove(session->media_stream);
}

/* 为已有发布会话发起服务端 SDP offer */
bool RoomSignalHandler::Renegotiate(
    uint64_t sessionId, const std::vector<sdp::SdpMedia>& medias, std::string& error)
{
    bool accepted = false;
    const auto perform = [&]
    {
        if (!started_)
        {
            error = "WebRTC service is stopped";
            return;
        }
        std::shared_ptr<Session> selected;
        std::string connection;
        for (const auto& item : sessions_)
            for (const auto& media : {item.second.publish, item.second.subscribe})
                if (media && media->id == sessionId)
                {
                    selected = media;
                    connection = item.first;
                }
        if (!selected)
        {
            error = "Unknown WebRTC session";
            return;
        }

        auto& session = *selected;
        if (session.subscriber)
        {
            error = "Track renegotiation requires a publication session";
            return;
        }

        const auto supported = Capabilities();
        for (const auto& media : medias)
        {
            if (!media.port) continue;
            if ((media.direction != MediaDirection::RecvOnly && media.direction != MediaDirection::Inactive) ||
                media.codecs.size() != 1 || !media.rtcpFeedback.empty() || !media.codecs.front().rtcpFeedback.empty())
            {
                error = "WebRTC publication requires one receive codec per track and no transport feedback";
                return;
            }
            const auto kind = std::find_if(supported.begin(), supported.end(),
                [&](const auto& item) { return item.media == media.media; });
            if (kind == supported.end())
            {
                error = "Unsupported published media kind";
                return;
            }

            auto codec = media.codecs.front();
            std::transform(codec.encodingName.begin(), codec.encodingName.end(), codec.encodingName.begin(),
                [](unsigned char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 'a' - 'A') : static_cast<char>(c); });
            RtpCodecParameters checked;
            if ((media.media == "video" ? codec.encodingName != "h264" : codec.encodingName != "opus") ||
                !NegotiateRtpCodec(codec, codec, checked))
            {
                error = "Unsupported published RTP codec parameters";
                return;
            }
            for (const auto& extension : media.headerExtensions)
                if (extension.uri != RtpHeaderExtensionUri::SDES_MID || extension.id < 1 || extension.id > 14 ||
                    (extension.direction != MediaDirection::RecvOnly && extension.direction != MediaDirection::Inactive))
                {
                    error = "Publication supports only the receive MID extension";
                    return;
                }
        }
        // 等匹配的 answer 成功应用后，由 HandleNegotiationReply 同步房间轨道。
        WebRtcSessionDescription offer;
        if (!session.rtc->CreateLocalOffer(medias, offer))
        {
            LOG_EVENT(BaseLogger::INFO, "room_sdp_rejected", "Could not create local SDP offer",
                SdpLogFields(connection, "server_offer", {{"stage", "create_offer"}}, &session));
            error = session.rtc->LastError();
            return;
        }

        try
        {
            const auto sdp = sdp::Sdp::Serialize(offer);
            if (sdp.size() > kMaxSdpBytes) throw std::length_error("SDP offer too large");
            Json message{{"type", "offer"}, {"session_id", session.id},
                {"negotiation_id", offer.origin.sess_version}, {"sdp", sdp}};
            if (session.sdp_revisioned) message["base_revision"] = session.sdp_revision;
            session.pending_offer_id = offer.origin.sess_version;
            if (!emit_ || !emit_(connection, message, false)) throw std::runtime_error("Could not queue SDP offer");
            LOG_EVENT(BaseLogger::INFO, "room_sdp_offer_queued", "Server SDP offer queued",
                SdpLogFields(connection, "server_offer", {{"negotiation_id", session.pending_offer_id},
                    {"offer_bytes", sdp.size()}, {"media_sections", offer.medias.size()}}, &session));
        }
        catch (const std::exception&)
        {
            LOG_EVENT(BaseLogger::INFO, "room_sdp_rejected", "Could not queue local SDP offer",
                SdpLogFields(connection, "server_offer", {{"stage", "queue_offer"}}, &session));
            session.rtc->RollbackNegotiation();
            session.pending_offer_id.clear();
            session.negotiation_deadline_ms = 0;
            error = "Could not queue the SDP offer";
            return;
        }
        session.negotiation_deadline_ms = Timestamp::NowMs() + kNegotiationTimeoutMs;
        error.clear();
        accepted = true;
    };
    perform();
    return accepted;
}

/* 初始化房间信令处理器 */
RoomSignalHandler::RoomSignalHandler(std::shared_ptr<TaskScheduler> owner, config::AppConfig config,
    std::shared_ptr<media::IEncodedFramePublisher> publisher,
    std::shared_ptr<const service::auth::AuthService> auth, WebRtcServiceStats& stats,
    std::shared_ptr<RoomCapacity> capacity, std::shared_ptr<service::RoomRecordingManager> room_recording)
    : scheduler_(std::move(owner)), config_(std::move(config)), publisher_(std::move(publisher)),
      auth_(std::move(auth)), stats_(stats),
      capacity_(capacity ? std::move(capacity) : std::make_shared<RoomCapacity>(config_.webrtc.max_sessions)),
      room_recording_(std::move(room_recording)) {}

/* 停止服务并释放信令资源 */
RoomSignalHandler::~RoomSignalHandler() { Stop(); }

/* 绑定共享 UDP 入口和 WebRTC 分流器 */
void RoomSignalHandler::AttachNetwork(std::shared_ptr<network::UdpServer> udp,
    std::shared_ptr<WebRtcUdpMux> mux, uint16_t port, int address_family, std::shared_ptr<utils::ChannelBudget> budget)
{
    udp_ = std::move(udp); mux_ = std::move(mux); udp_port_ = port;
    network_family_ = address_family;
    owns_network_ = false;
    const std::weak_ptr<TaskScheduler> owner = scheduler_;
    auto postToOwner = [owner](std::function<void()> task) {
        const auto executor = owner.lock();
        if (!executor) return false;
        return executor->Post(std::move(task));
    };
    auto deliverDatagram = [](std::function<void()> task) { task(); };
    datagrams_ = std::make_shared<DatagramTasks>(
        std::move(postToOwner), std::move(deliverDatagram), std::move(budget), kDatagramQueueLimits);
}

/* 启动信令处理和媒体传输 */
bool RoomSignalHandler::Start()
{
    if (started_) return true;
    if (AddressFamily(config_.webrtc.public_ip) == AF_UNSPEC || !CreateDtlsTransport() || !CreateSrtpTransport()) return false;
    if (!owns_network_)
    {
        if (!udp_ || !mux_ || !udp_port_ || !udp_->IsWritable()) return false;
        if (network_family_ != AddressFamily(config_.webrtc.public_ip)) return false;
        ObserveMediaRegistry();
        return started_ = true;
    }
    udp_ = std::make_shared<network::UdpServer>(scheduler_);
    if (!udp_->Start(config_.listen_ip, config_.udp_port, false)) return false;
    const auto local = udp_->LocalAddress();
    udp_port_ = local.Port();
    if (!udp_->IsWritable() || !local.Port() || local.ss.ss_family != AddressFamily(config_.webrtc.public_ip))
    { Stop(); return false; }
    mux_ = std::make_shared<WebRtcUdpMux>(udp_);
    udp_->SetHandler(mux_);
    ObserveMediaRegistry();
    started_ = true;
    return true;
}

/* 停止处理并回收房间和媒体会话 */
void RoomSignalHandler::Stop()
{
    started_ = false;
    core_track_changed_.Reset();
    core_stream_removed_.Reset();
    if (datagrams_) datagrams_->Cancel();
    room_observations_.clear();
    while (!sessions_.empty()) RemoveSession(sessions_.begin()->first);
    while (!memberships_.empty()) LeaveRoom(memberships_.begin()->first);
    participant_connections_.clear(); rooms_.clear(); assignments_.clear(); retired_assignments_.clear();
    if (owns_network_)
    {
        if (mux_) mux_->Close();
        if (udp_) { udp_->SetHandler({}); udp_->Stop(); }
    }
    mux_.reset(); udp_.reset(); datagrams_.reset(); emit_ = {};
}

/* 处理信令请求并清理失败请求创建的资源 */
Json RoomSignalHandler::Handle(const std::string& connection, const SignalRequest& request, const ParticipantInit* init)
{
    if (!started_) return Error("WebRTC service is stopped");
    const auto before = sessions_.find(connection);
    const auto previous = before == sessions_.end() ? MediaSessions{} : before->second;
    const bool had_member = HasMember(connection);
    try { return DispatchMessage(connection, request, init); }
    catch (...)
    {
        // 解析或分配失败只回收本次新建资源；不得误删原参与者及既有媒体。
        if (!previous.publish) RemoveMediaSession(connection, false);
        if (!previous.subscribe) RemoveMediaSession(connection, true);
        if (!had_member) LeaveRoom(connection);
        for (auto it = rooms_.begin(); it != rooms_.end();)
            if (!it->second || !it->second->ParticipantCount())
            { room_observations_.erase(it->first); it = rooms_.erase(it); }
            else ++it;
        return Error("Invalid signaling request");
    }
}

/* 建立房间成员身份和信令绑定 */
Json RoomSignalHandler::JoinRoom(const std::string& connection, const ParticipantInit& init)
{
    const auto& roomId = init.room_id;
    const auto& caller = init.caller;
    if (!caller.assignment_id.empty())
    {
        const auto active = assignments_.find(roomId);
        if (retired_assignments_.count(caller.assignment_id) ||
            (active != assignments_.end() && active->second.id != caller.assignment_id))
            return Json{{"type", "error"}, {"code", "stale_assignment"}, {"error", "Room assignment expired; obtain a new admission"}};
        if (retired_assignments_.size() >= 65536) return Error("Room recovery capacity reached");
    }
    if (sessions_.count(connection) || HasMember(connection)) return Error("Connection has already joined or negotiated");
    for (const auto& entry : memberships_)
        if (entry.second->room->Id() == roomId && entry.second->caller.subject_id == caller.subject_id)
            return Error("Identity is already in this room; resume the existing participant");
    std::string id, token;
    if (!utils::SecureRandomHex(8, id)) return Error("Could not generate participant ID");
    if (!utils::SecureRandomHex(32, token)) return Error("Could not generate resume token");
    id = "p-" + id;
    auto response = Json{{"type", "joined"}, {"room_id", roomId}, {"participant_id", id},
        {"subject_id", caller.subject_id}, {"resume_token", token},
        {"reconnect_timeout_ms", config_.webrtc.reconnect_timeout_ms}};
    const auto existing = rooms_.find(roomId);
    std::shared_ptr<room::Room> target;
    if (existing != rooms_.end()) target = existing->second;
    else
    {
        room::RoomOptions options;
        options.auto_subscribe = false;
        options.max_participants = config_.webrtc.max_sessions;
        target = std::make_shared<room::Room>(room::RoomInfo{roomId, roomId}, options);
    }
    ObserveRoom(target);
    auto member = std::make_unique<Membership>();
    member->caller = caller; member->room = target;
    member->participant = std::make_shared<room::Participant>(room::ParticipantIdentity{
        id, init.participant.identity.name, member->caller.subject_id}, init.participant.properties,
        ParticipantPermissions(caller.video));
    if (!member->participant->BindSignaling(connection)) return Error("Could not bind participant signaling");
    member->binding = member->participant->GetSignaling();
    member->resume_token = std::move(token);
    auto participant = member->participant;
    // 提前登记回滚所需的索引；后续失败由 Handle 的本次资源边界清理。
    memberships_.emplace(connection, std::move(member));
    if (!capacity_->AcquireParticipant()) { RemoveSession(connection); return Error("Room participant limit reached"); }
    memberships_.at(connection)->capacity_reserved = true;
    participant_connections_.emplace(id, connection);
    rooms_.emplace(roomId, target);
    if (!caller.assignment_id.empty())
    {
        auto& assignment = assignments_[roomId];
        assignment.id = caller.assignment_id;
        assignment.expires = std::max(assignment.expires, caller.expires_at_unix_seconds + 30);
    }
    if (!target->Join(participant)) { RemoveSession(connection); return Error("Could not join room"); }
    memberships_.at(connection)->notified_participant_revision = target->ParticipantRevision();
    response["revision"] = target->ParticipantRevision();
    response["participant"] = ParticipantMessage(participant->GetInfo());
    LOG_EVENT(BaseLogger::INFO, "room_participant_joined", "Room participant joined",
        {{"room_id", roomId}, {"participant_id", id}, {"connection_id", connection},
         {"assignment_id", caller.assignment_id}});
    return response;
}

/* 统计等待恢复信令连接的成员 */
std::size_t RoomSignalHandler::ReconnectingCount() const
{
    std::size_t count = 0;
    for (const auto& item : memberships_) if (item.second->reconnect_deadline_ms) ++count;
    return count;
}

/* 推进超时处理、媒体恢复和房间通知 */
void RoomSignalHandler::Tick()
{
    if (!started_) return;
    ReconcileMediaTracks();
    const auto now = Timestamp::NowMs();
    std::set<std::string> expired;
    for (const auto& item : memberships_)
    {
        if (item.second->reconnect_deadline_ms && now >= item.second->reconnect_deadline_ms)
        {
            ++stats_.recovery_expired;
            expired.insert(item.first);
            LOG_EVENT(BaseLogger::INFO, "room_participant_reconnect_expired", "Room participant reconnect window expired",
                {{"room_id", item.second->room->Id()}, {"participant_id", item.second->participant->Id()},
                 {"connection_id", item.first}});
        }

    }

    struct ClosedMedia
    {
        std::string connection;
        bool subscriber;
        uint64_t id;
    };
    std::vector<ClosedMedia> closed;
    for (const auto& item : sessions_)
    {
        for (const auto& media : {item.second.publish, item.second.subscribe})
        {
            if (!media) continue;
            auto& session = *media;
            if (!session.rtc->Tick(now))
            {
                ++stats_.media_closed;
                closed.push_back({item.first, session.subscriber, session.id});
                continue;
            }
            if (session.endpoint && session.rtc->State() == WebRtcSessionState::Connected)
                session.endpoint->ScheduleRecoveryTick();
            if (session.negotiation_deadline_ms && now >= session.negotiation_deadline_ms)
            {
                session.rtc->RollbackNegotiation();
                const auto id = std::move(session.pending_offer_id);
                session.pending_offer_id.clear();
                session.negotiation_deadline_ms = 0;
                ++stats_.negotiation_timeouts;
                LOG_EVENT(BaseLogger::INFO, "room_negotiation_timed_out", "Pending SDP negotiation timed out",
                    SdpLogFields(item.first, "server_offer", {{"negotiation_id", id},
                        {"timeout_ms", kNegotiationTimeoutMs}}, &session));
                if (!emit_ || !emit_(item.first, Json{{"type", "error"}, {"session_id", session.id},
                    {"error", "Negotiation timed out; previous media retained"}, {"negotiation_id", id}}, false))
                    expired.insert(item.first);
            }

            if(session.subscriber && session.rtc->State() == WebRtcSessionState::Connected)
            {
                NotifySubscriptionStates(item.first, session);
            }
        }

        

    }
    for (const auto& media : closed)
    {
        if (expired.count(media.connection)) continue;
        RemoveMediaSession(media.connection, media.subscriber);
        if (!sessions_.count(media.connection)) { expired.insert(media.connection); continue; }
        const auto member = memberships_.find(media.connection);
        if (member != memberships_.end() && !member->second->reconnect_deadline_ms && emit_ &&
            !emit_(media.connection, Json{{"type", "media_closed"}, {"session_id", media.id},
                {"role", media.subscriber ? "subscribe" : "publish"},
                {"reason", "WebRTC connection closed or timed out"}}, false))
            expired.insert(media.connection);
    }
    for (const auto& connection : expired)
    {
        const auto member = memberships_.find(connection);
        const bool suspended = member != memberships_.end() && member->second->reconnect_deadline_ms != 0;
        RemoveSession(connection);
        if (!suspended && emit_)
        {
            emit_(connection, Error("WebRTC connection closed or timed out"), true);
        }
    }

   

    NotifyTrackChanges();
    NotifyParticipantChanges();
    for (auto it = retired_assignments_.begin(); it != retired_assignments_.end();)
        if (it->second.reported && it->second.expires <= static_cast<int64_t>(std::time(nullptr))) it = retired_assignments_.erase(it);
        else ++it;
}

void RoomSignalHandler::NotifySubscriptionStates(const std::string& connection, Session& session)
{
    const auto member = memberships_.find(connection);
    if(!emit_ || !session.endpoint || member == memberships_.end() || member->second->reconnect_deadline_ms)
    {
        return;
    }

    using Staet = media::endpoint::DownlinkBandwidthState;
    auto& notified = session.notified_subscription_states;

    for(const auto& track_id : session.room_subscriptions)
    {
        const auto status = session.endpoint->GetSubscriptionBandwidthStatus(track_id);
        if (!status)
        {
            continue;
        }

        const auto previous = notified.find(track_id);
        if(previous != notified.end() && previous->second == status->state)
        {
            continue;
        }

        notified.insert_or_assign(track_id, status->state);
    }
}

/* 监听媒体注册表的轨道和流状态变化 */
void RoomSignalHandler::ObserveMediaRegistry()
{
    const std::weak_ptr<std::atomic<bool>> dirty = core_tracks_dirty_;
    const auto changed = [dirty](const auto&) {
        if (const auto flag = dirty.lock())
        {
            flag->store(true);
        }
    };
    auto& events = media::MediaStreamRegistry::Instance().Events();
    core_track_changed_ = events.Subscribe<media::MediaTrackStateEvent>(changed);
    core_stream_removed_ = events.Subscribe<media::StreamUnregisteredEvent>(changed);
}

/* 将媒体注册表中的暂停和移除状态同步到房间 */
void RoomSignalHandler::ReconcileMediaTracks()
{
    // 全局事件只更新一个有界脏标志；房间、接收器及协议资源均回到 owner 清理。
    if (!core_tracks_dirty_->exchange(false)) return;
    auto& registry = media::MediaStreamRegistry::Instance();
    std::vector<std::string> empty;
    for (const auto& item : sessions_)
    {
        if (!item.second.publish) continue;
        auto& session = *item.second.publish;
        if (!session.media_stream) continue;
        if (!registry.FindById(session.media_stream->GetId()))
        { empty.push_back(item.first); continue; }
        const auto member = memberships_.find(item.first);
        if (member == memberships_.end()) continue;
        const bool had_tracks = !session.room_tracks.empty();
        for (auto it = session.room_tracks.begin(); it != session.room_tracks.end();)
        {
            const auto track = member->second->participant->GetPublishedTrack(*it);
            const auto current = track ? registry.FindTrack(track->info().media_track) : std::nullopt;
            if (track && !current)
            {
                member->second->room->UnpublishTrack(*it);
                it = session.room_tracks.erase(it);
            }
            else
            {
                if (current) member->second->room->UpdateTrackMuted(*it, current->state == media::MediaTrackState::Paused);
                ++it;
            }
        }
        if (had_tracks && session.room_tracks.empty() && session.room_managed) empty.push_back(item.first);
    }
    for (const auto& connection : empty) RemoveMediaSession(connection, false);
}

}
