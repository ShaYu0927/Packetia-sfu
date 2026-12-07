#include "Room.h"
#include "Participant.h"
#include "SfuEndpoint.h"
#include "TrackPublication.h"
#include <utility>
#include "TimeUtil.h"
#include "logger.h"


namespace room
{

std::shared_ptr<Room> RoomManager::GetOrCreateRoom(std::string room_id, std::string room_name)
{
    if (room_id.empty()) return nullptr;
    std::lock_guard<std::mutex> lock(mutex_);
    auto& room = rooms_[room_id];
    if (!room || room->IsClosed()) room = std::make_shared<Room>(RoomInfo{room_id, std::move(room_name)});
    return room;
}

std::shared_ptr<Room> RoomManager::FindRoom(const std::string& room_id)
{
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = rooms_.find(room_id);
    return it == rooms_.end() ? nullptr : it->second;
}

Room::Room(RoomInfo info, RoomOptions options)
    : info_(std::move(info)),
      options_(options)
{
    if (info_.created_at_ms == 0)
    {
        info_.created_at_ms = Timestamp::NowMs();
    }
}

Room::~Room() = default;

room::TrackPublicationSnapshot Room::TrackSnapshotLocked(const std::string& track_id, const PublishedTrackInfo& info)
{
    room::TrackPublicationSnapshot snapshot;
    snapshot.room_id = info_.room_id;
    snapshot.publisher_id = info.publisher_id;
    snapshot.publication_id = info.publication_id;
    snapshot.revision = ++track_revision_;
    snapshot.track = info.track->info();
    snapshot.track.sid = track_id;
    return snapshot;
}

void Room::NotifyTrackEvent(const media::MediaEvent& event)
{
    const auto result = events_.Publish(event);
    LOG_EVENT(BaseLogger::INFO, "room_track_changed", "Room track changed",
        {{"room_id", Id()}, {"track_id", event.Meta().track_id}, {"change", event.Name()}});
    if (result.failed) LOG_ERROR("Room event callback failed: room=", info_.room_id,
        "event=", event.Name(), "failed=", result.failed);
}

bool Room::UpdateTrackMuted(const std::string& track_id, bool muted)
{
    TrackPublicationSnapshot snapshot;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto track = published_tracks_.find(track_id);
        if (track == published_tracks_.end()) return false;
        if (track->second.track->muted() == muted) return true;
        track->second.track->setMuted(muted);
        snapshot = TrackSnapshotLocked(track_id, track->second);
    }
    NotifyTrackEvent(TrackMutedEvent(std::move(snapshot)));
    return true;
}

const std::string& Room::Id() const
{
    return info_.room_id;
}

const std::string& Room::Name() const
{
    return info_.room_name;
}

RoomInfo Room::GetInfo() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return info_;
}

RoomState Room::State() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return info_.state;
}

bool Room::IsClosed() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return info_.state == RoomState::Closed;
}

bool Room::Join(const Participant::Ptr& participant)
{
    if (!participant)
    {
        return false;
    }

    std::vector<std::string> auto_subscribe_tracks;
    std::function<void(Participant::Ptr)> cb;

    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (!CanJoinLocked(participant))
        {
            return false;
        }

        const std::string participant_id = participant->Id();
        participants_[participant_id] = participant;

        if (info_.first_joined_at_ms == 0)
        {
            info_.first_joined_at_ms = Timestamp::NowMs();
        }

        if (options_.auto_subscribe)
        {
            auto_subscribe_tracks.reserve(published_tracks_.size());
            for (const auto& item : published_tracks_)
            {
                if (item.second.publisher_id != participant_id)
                {
                    auto_subscribe_tracks.push_back(item.first);
                }
            }
        }

        for (const auto& track_id : auto_subscribe_tracks)
        {
            SubscribeTrackLocked(participant_id, track_id);
        }

        UpdateStateLocked();
        cb = on_participant_changed_;
    }

    participant->SetState(ParticipantState::Joined);
    NotifyParticipantChanged(participant->Id());
    if (cb)
    {
        cb(participant);
    }

    return true;
}

bool Room::Leave(const std::string& participant_id)
{
    uint64_t revision = 0;
    Participant::Ptr participant;
    std::vector<std::string> published_track_ids;
    std::vector<room::TrackPublicationSnapshot> removed_tracks;
    std::function<void(Participant::Ptr)> cb;

    {
        std::lock_guard<std::mutex> lock(mutex_);

        auto it = participants_.find(participant_id);
        if (it == participants_.end())
        {
            return false;
        }

        participant = it->second;

        auto sub_it = participant_subscriptions_.find(participant_id);
        if (sub_it != participant_subscriptions_.end())
        {
            std::vector<std::string> track_ids(sub_it->second.begin(), sub_it->second.end());
            for (const auto& track_id : track_ids)
            {
                UnsubscribeTrackLocked(participant_id, track_id);
            }
        }

        for (const auto& item : published_tracks_)
        {
            if (item.second.publisher_id == participant_id)
            {
                published_track_ids.push_back(item.first);
            }
        }

        for (const auto& track_id : published_track_ids)
        {
            const auto subs = track_subscribers_.find(track_id);
            if (subs != track_subscribers_.end()) {
                const std::vector<std::string> ids(subs->second.begin(), subs->second.end());
                for (const auto& id : ids) UnsubscribeTrackLocked(id, track_id);
            }
            removed_tracks.push_back(TrackSnapshotLocked(track_id, published_tracks_.at(track_id)));
            published_tracks_.erase(track_id);
            track_subscribers_.erase(track_id);

            for (auto& sub_item : participant_subscriptions_)
            {
                sub_item.second.erase(track_id);
            }
        }

        participants_.erase(it);
        revision = ++participant_revision_;
        info_.last_left_at_ms = Timestamp::NowMs();
        UpdateStateLocked();
        cb = on_participant_changed_;
    }

    if (participant)
    {
        participant->Leave();
        events_.EmplacePublish<ParticipantChangedEvent>(Id(), revision, participant->GetInfo(), true);
        for (auto& snapshot : removed_tracks)
            NotifyTrackEvent(room::TrackUnpublishedEvent(std::move(snapshot)));
        if (cb)
        {
            cb(participant);
        }
    }

    return true;
}

uint64_t Room::ParticipantRevision() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return participant_revision_;
}

bool Room::UpdateParticipant(const std::string& id, std::string name,
                             ParticipantProperties properties, ParticipantPermissions permissions)
{
    ParticipantInfo info;
    uint64_t revision;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto found = participants_.find(id);
        if (found == participants_.end()) return false;
        found->second->UpdateInfo(std::move(name), std::move(properties), permissions);
        info = found->second->GetInfo();
        revision = ++participant_revision_;
    }
    events_.EmplacePublish<ParticipantChangedEvent>(Id(), revision, std::move(info), false);
    return true;
}

void Room::NotifyParticipantChanged(const std::string& id)
{
    ParticipantInfo info;
    uint64_t revision;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto found = participants_.find(id);
        if (found == participants_.end()) return;
        info = found->second->GetInfo();
        revision = ++participant_revision_;
    }
    events_.EmplacePublish<ParticipantChangedEvent>(Id(), revision, std::move(info), false);
}

Participant::Ptr Room::GetParticipant(const std::string& participant_id) const
{
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = participants_.find(participant_id);
    if (it == participants_.end())
    {
        return nullptr;
    }

    return it->second;
}

std::vector<Participant::Ptr> Room::GetParticipants() const
{
    std::lock_guard<std::mutex> lock(mutex_);

    std::vector<Participant::Ptr> result;
    result.reserve(participants_.size());
    for (const auto& item : participants_)
    {
        result.push_back(item.second);
    }

    return result;
}

size_t Room::ParticipantCount() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return participants_.size();
}

bool Room::PublishTrack(const std::string& participant_id, const media::TrackPublicationPtr& track, uint32_t ssrc,
                        uint8_t payload_type, const std::string& source_track_id)
{
    if (!track || track->id().empty())
    {
        return false;
    }

    std::vector<std::string> auto_subscribers;
    Participant::Ptr publisher;
    room::TrackPublicationSnapshot snapshot;
    {
        std::lock_guard<std::mutex> lock(mutex_);

        auto participant_it = participants_.find(participant_id);
        if (info_.state == RoomState::Closed || participant_it == participants_.end())
        {
            return false;
        }

        const std::string track_id = track->id();
        const std::string endpoint_track_id = source_track_id.empty() ? track_id : source_track_id;
        if (published_tracks_.find(track_id) != published_tracks_.end())
        {
            return false;
        }

        const auto endpoint = participant_it->second->GetPublishEndpoint();
        if (!endpoint && participant_it->second->HasMediaBinding()) return false;
        if (endpoint) {
            ::TrackInfo info;
            if (!endpoint->IsRunning() || !endpoint->GetPublishedTrack(endpoint_track_id, info) ||
                info.payload_type != payload_type || (ssrc && !endpoint->BindSsrc(endpoint_track_id, ssrc))) return false;
        }

        if (!participant_it->second->AddPublishedTrack(track, false))
        {
            return false;
        }
        publisher = participant_it->second;

        PublishedTrackInfo info;
        info.publication_id = ++next_publication_id_;
        info.publisher_id = participant_id;
        info.source_track_id = endpoint_track_id;
        info.track = track;
        info.ssrc = ssrc;
        info.payload_type = payload_type;
        published_tracks_[track_id] = std::move(info);
        snapshot = TrackSnapshotLocked(track_id, published_tracks_.at(track_id));

        if (options_.auto_subscribe)
        {
            for (const auto& item : participants_)
            {
                if (item.first != participant_id)
                {
                    auto_subscribers.push_back(item.first);
                }
            }
        }

        for (const auto& subscriber_id : auto_subscribers)
        {
            SubscribeTrackLocked(subscriber_id, track_id);
        }
    }
    NotifyTrackEvent(room::TrackPublishedEvent(std::move(snapshot)));
    publisher->NotifyTrackPublished(track);
    return true;
}

bool Room::UnpublishTrack(const std::string& track_id)
{
    if (track_id.empty())
    {
        return false;
    }

    Participant::Ptr publisher;
    std::string source_track_id;
    room::TrackPublicationSnapshot snapshot;

    {
        std::lock_guard<std::mutex> lock(mutex_);

        auto track_it = published_tracks_.find(track_id);
        if (track_it == published_tracks_.end())
        {
            return false;
        }

        auto publisher_it = participants_.find(track_it->second.publisher_id);
        source_track_id = track_it->second.source_track_id;
        if (publisher_it != participants_.end())
        {
            publisher = publisher_it->second;
        }

        auto subscribers_it = track_subscribers_.find(track_id);
        if (subscribers_it != track_subscribers_.end())
        {
            std::vector<std::string> subscriber_ids(subscribers_it->second.begin(),
                                                    subscribers_it->second.end());
            for (const auto& subscriber_id : subscriber_ids)
            {
                UnsubscribeTrackLocked(subscriber_id, track_id);
            }
        }

        snapshot = TrackSnapshotLocked(track_id, track_it->second);
        published_tracks_.erase(track_it);
    }

    if (publisher)
    {
        if (auto endpoint = publisher->GetPublishEndpoint()) endpoint->RemovePublishedTrack(source_track_id);
        publisher->RemovePublishedTrack(track_id);
    }

    NotifyTrackEvent(room::TrackUnpublishedEvent(std::move(snapshot)));

    return true;
}

bool Room::SubscribeTrack(const std::string& subscriber_id, const std::string& track_id)
{
    std::lock_guard<std::mutex> lock(mutex_);
    return SubscribeTrackLocked(subscriber_id, track_id);
}

bool Room::UnsubscribeTrack(const std::string& subscriber_id, const std::string& track_id)
{
    std::lock_guard<std::mutex> lock(mutex_);

    const bool subscribed =
        participant_subscriptions_.find(subscriber_id) != participant_subscriptions_.end() &&
        participant_subscriptions_[subscriber_id].find(track_id) != participant_subscriptions_[subscriber_id].end();

    UnsubscribeTrackLocked(subscriber_id, track_id);
    return subscribed;
}

std::vector<SubscriptionInfo> Room::GetSubscriptionsByTrack(const std::string& track_id) const
{
    std::lock_guard<std::mutex> lock(mutex_);

    std::vector<SubscriptionInfo> result;
    auto subs_it = track_subscribers_.find(track_id);
    auto track_it = published_tracks_.find(track_id);
    if (subs_it == track_subscribers_.end() || track_it == published_tracks_.end())
    {
        return result;
    }

    result.reserve(subs_it->second.size());
    for (const auto& subscriber_id : subs_it->second)
    {
        result.push_back({subscriber_id, track_it->second.publisher_id, track_id});
    }

    return result;
}

std::vector<SubscriptionInfo> Room::GetSubscriptionsBySubscriber(const std::string& subscriber_id) const
{
    std::lock_guard<std::mutex> lock(mutex_);

    std::vector<SubscriptionInfo> result;
    auto subs_it = participant_subscriptions_.find(subscriber_id);
    if (subs_it == participant_subscriptions_.end())
    {
        return result;
    }

    result.reserve(subs_it->second.size());
    for (const auto& track_id : subs_it->second)
    {
        auto track_it = published_tracks_.find(track_id);
        if (track_it == published_tracks_.end())
        {
            continue;
        }

        result.push_back({subscriber_id, track_it->second.publisher_id, track_id});
    }

    return result;
}

std::vector<Participant::Ptr> Room::GetSubscribers(const std::string& track_id) const
{
    std::lock_guard<std::mutex> lock(mutex_);

    std::vector<Participant::Ptr> result;
    auto subs_it = track_subscribers_.find(track_id);
    if (subs_it == track_subscribers_.end())
    {
        return result;
    }

    result.reserve(subs_it->second.size());
    for (const auto& subscriber_id : subs_it->second)
    {
        auto participant_it = participants_.find(subscriber_id);
        if (participant_it != participants_.end())
        {
            result.push_back(participant_it->second);
        }
    }

    return result;
}

media::TrackPublicationPtr Room::ResolveTrackForSubscriber(const std::string& subscriber_id, const std::string& track_id)
{
    std::lock_guard<std::mutex> lock(mutex_);

    auto participant_it = participant_subscriptions_.find(subscriber_id);
    if (participant_it == participant_subscriptions_.end() ||
        participant_it->second.find(track_id) == participant_it->second.end())
    {
        return nullptr;
    }

    auto track_it = published_tracks_.find(track_id);
    if (track_it == published_tracks_.end())
    {
        return nullptr;
    }

    return track_it->second.track;
}

void Room::Close()
{
    std::function<void(const std::string&)> cb;
    std::vector<Participant::Ptr> participants;
    std::vector<room::TrackPublicationSnapshot> removed_tracks;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (info_.state == RoomState::Closed)
        {
            return;
        }

        info_.state = RoomState::Closed;
        for (const auto& entry : published_tracks_)
            removed_tracks.push_back(TrackSnapshotLocked(entry.first, entry.second));
        for (const auto& entry : participants_) participants.push_back(entry.second);
        participants_.clear();
        published_tracks_.clear();
        track_subscribers_.clear();
        participant_subscriptions_.clear();
        info_.participant_count = 0;
        cb = on_room_closed_;
    }

    for (const auto& participant : participants) participant->Leave();
    for (auto& snapshot : removed_tracks)
        NotifyTrackEvent(room::TrackUnpublishedEvent(std::move(snapshot)));
    if (cb)
    {
        cb(info_.room_id);
    }
}

void Room::SetOnParticipantChanged(std::function<void(Participant::Ptr)> cb)
{
    std::lock_guard<std::mutex> lock(mutex_);
    on_participant_changed_ = std::move(cb);
}

void Room::SetOnRoomClosed(std::function<void(const std::string& room_id)> cb)
{
    std::lock_guard<std::mutex> lock(mutex_);
    on_room_closed_ = std::move(cb);
}

bool Room::CanJoinLocked(const Participant::Ptr& participant) const
{
    if (!participant || info_.state == RoomState::Closed)
    {
        return false;
    }

    const std::string participant_id = participant->Id();
    if (participant_id.empty() || participants_.find(participant_id) != participants_.end())
    {
        return false;
    }

    if (options_.max_participants > 0 &&
        participants_.size() >= options_.max_participants)
    {
        return false;
    }

    return true;
}

void Room::UpdateStateLocked()
{
    info_.participant_count = static_cast<uint32_t>(participants_.size());

    if (info_.state == RoomState::Closed)
    {
        return;
    }

    info_.state = participants_.empty() ? RoomState::Empty : RoomState::Active;
}

bool Room::SubscribeTrackLocked(const std::string& subscriber_id, const std::string& track_id)
{
    if (subscriber_id.empty() || track_id.empty())
    {
        return false;
    }

    auto subscriber_it = participants_.find(subscriber_id);
    auto track_it = published_tracks_.find(track_id);
    if (subscriber_it == participants_.end() || track_it == published_tracks_.end())
    {
        return false;
    }

    if (track_it->second.publisher_id == subscriber_id)
    {
        return false;
    }

    auto& track_subscribers = track_subscribers_[track_id];
    if (track_subscribers.count(subscriber_id)) return false;
    const auto publisher_it = participants_.find(track_it->second.publisher_id);
    if (publisher_it == participants_.end()) return false;
    auto destination = subscriber_it->second->GetSubscribeEndpoint();
    auto source = publisher_it->second->GetPublishEndpoint();
    // Preserve metadata-only rooms; media-backed subscriptions must establish
    // a real route using previously negotiated downstream parameters.
    if (publisher_it->second->HasMediaBinding() || subscriber_it->second->HasMediaBinding()) {
        if (!source || !destination || !destination->Subscribe(track_id, source, track_it->second.source_track_id,
            track_it->second.track->info().media_track)) return false;
    }
    auto inserted = track_subscribers.insert(subscriber_id);
    if (!inserted.second)
    {
        return false;
    }

    participant_subscriptions_[subscriber_id].insert(track_id);
    subscriber_it->second->SubscribeTrack(track_id);
    return true;
}

void Room::UnsubscribeTrackLocked(const std::string& subscriber_id, const std::string& track_id)
{
    auto track_it = track_subscribers_.find(track_id);
    if (track_it != track_subscribers_.end())
    {
        track_it->second.erase(subscriber_id);
        if (track_it->second.empty())
        {
            track_subscribers_.erase(track_it);
        }
    }

    auto participant_it = participant_subscriptions_.find(subscriber_id);
    if (participant_it != participant_subscriptions_.end())
    {
        participant_it->second.erase(track_id);
        if (participant_it->second.empty())
        {
            participant_subscriptions_.erase(participant_it);
        }
    }

    auto subscriber_it = participants_.find(subscriber_id);
    if (subscriber_it != participants_.end())
    {
        if (auto endpoint = subscriber_it->second->GetSubscribeEndpoint()) endpoint->Unsubscribe(track_id);
        subscriber_it->second->UnsubscribeTrack(track_id);
    }
}


void RoomCommandHandler::HandleJoin(std::shared_ptr<Room>& room, const RoomCommand& cmd)
{
    if (!room) 
    {
        return;
    }

    if (cmd.participant_id.empty()) 
    {
        return;
    }

    auto participant = room->GetParticipant(cmd.participant_id);
    if (participant) 
    {
        return;
    }

    std::string name = cmd.participant_id;
    if (name.empty()) 
    {
        name = cmd.participant_id;
    }

    participant = std::make_shared<Participant>(cmd.participant_id, name);

    if (!room->Join(participant)) 
    {
        return;
    }
}

void RoomCommandHandler::HandlePublish(std::shared_ptr<Room>& room, const RoomCommand& cmd)
{
    if (!room) {
        return;
    }

    if (cmd.participant_id.empty()) 
    {
        return;
    }

    if (!cmd.track) 
    {
        return;
    }

    auto participant = room->GetParticipant(cmd.participant_id);
    if (!participant) 
    {
        std::string name = cmd.participant_id;
        if (name.empty()) 
        {
            name = cmd.participant_id;
        }

        participant = std::make_shared<Participant>(cmd.participant_id, name);

        if (!room->Join(participant)) 
        {
            return;
        }
    }

    if (!room->PublishTrack(cmd.participant_id, cmd.track, cmd.ssrc, cmd.payload_type)) 
    {
        return;
    }

}

void RoomCommandHandler::HandleSubscribe(std::shared_ptr<Room>& room, const RoomCommand& cmd)
{
    if (!room || cmd.participant_id.empty() || cmd.track_id.empty())
    {
        return;
    }

    auto participant = room->GetParticipant(cmd.participant_id);
    if (!participant) 
    {
        participant = std::make_shared<Participant>(cmd.participant_id, cmd.participant_id);

        if (!room->Join(participant)) 
        {
            return;
        }
    }

    room->SubscribeTrack(cmd.participant_id, cmd.track_id);
}

}
