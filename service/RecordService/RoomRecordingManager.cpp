#include "RoomRecordingManager.h"
#include "ConfigStore.h"

#include <algorithm>
#include <utility>

namespace service
{
RoomRecordingManager::RoomRecordingManager(std::shared_ptr<config::ConfigStore> settings,
                                           std::shared_ptr<IRecordingEventSink> events)
    : settings_(std::move(settings)), events_(std::move(events)) {}

void RoomRecordingManager::AttachRecorder(const std::shared_ptr<IRecordingService>& recorder)
{
    recorder_ = recorder;
}

std::optional<uint64_t> RoomRecordingManager::StartRoomRecording(const std::string& room_id, const config::StreamKey& stream)
{
    if (room_id.empty() || stream.session_id.empty() || stream.stream_id.empty()) return std::nullopt;
    std::lock_guard<std::mutex> command(command_mutex_);
    const auto recorder = recorder_.lock();
    if (!recorder) return std::nullopt;

    const auto id = next_recording_id_;
    {
        std::lock_guard<std::mutex> lock(recordings_mutex_);
        const auto existing = recordings_.find(stream);
        if (existing != recordings_.end())
        {
            return existing->second.room_id == room_id ? std::optional<uint64_t>(existing->second.id) : std::nullopt;
        }

        if (settings_->Resolve(stream).recording)
        {
            return std::nullopt;
        }
        recordings_.emplace(stream, ActiveRecording{id, room_id, {}});
    }

    try
    {
        if (recorder->StartRecording(stream))
        {
            ++next_recording_id_;
            return id;
        }
    }
    catch (...)
    {
        std::lock_guard<std::mutex> lock(recordings_mutex_);
        recordings_.erase(stream);
        throw;
    }

    std::lock_guard<std::mutex> lock(recordings_mutex_);
    recordings_.erase(stream);
    return std::nullopt;
}

std::optional<RoomRecordingResult> RoomRecordingManager::StopRoomRecording(const std::string& room_id, uint64_t recording_id)
{
    std::lock_guard<std::mutex> command(command_mutex_);
    config::StreamKey stream;
    {
        std::lock_guard<std::mutex> lock(recordings_mutex_);
        const auto task = std::find_if(recordings_.begin(), recordings_.end(), [&](const auto& item) {
            return item.second.id == recording_id && item.second.room_id == room_id;
        });
        if (task == recordings_.end()) return std::nullopt;
        stream = task->first;
    }
    return Finalize(stream);
}

std::optional<RoomRecordingResult> RoomRecordingManager::Finalize(const config::StreamKey& stream)
{
    const auto recorder = recorder_.lock();
    if (!recorder) return std::nullopt;
    // Stop drains the worker, which can emit SegmentCompleted during the call.
    const bool finalized = recorder->StopRecording(stream);
    std::lock_guard<std::mutex> lock(recordings_mutex_);
    auto task = recordings_.extract(stream);
    return RoomRecordingResult{finalized, std::move(task.mapped().files)};
}

void RoomRecordingManager::StopRoom(const std::string& room_id)
{
    std::lock_guard<std::mutex> command(command_mutex_);
    std::vector<config::StreamKey> streams;
    {
        std::lock_guard<std::mutex> lock(recordings_mutex_);
        for (const auto& item : recordings_)
            if (item.second.room_id == room_id) streams.push_back(item.first);
    }
    for (const auto& stream : streams) Finalize(stream);
}

void RoomRecordingManager::OnRecordingEvent(const RecordingEvent& event)
{
    if (event.type == RecordingEventType::SegmentCompleted && event.segment)
    {
        std::lock_guard<std::mutex> lock(recordings_mutex_);
        const auto& source = event.instance.session;
        const auto task = recordings_.find({source.session_id, source.stream_id});
        if (task != recordings_.end())
        {
            task->second.files.push_back(event.segment->relative_path);
        }
    }
    if (events_) events_->OnRecordingEvent(event);
}
}
