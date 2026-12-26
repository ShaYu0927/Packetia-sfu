#include "RoomRecordingManager.h"
#include "ConfigStore.h"

#include <algorithm>
#include <utility>

namespace service
{
namespace
{
constexpr size_t kRecentRecordingLimit = 128;
}

RoomRecordingManager::RoomRecordingManager(std::shared_ptr<config::ConfigStore> settings,
                                           std::shared_ptr<IRecordingEventSink> events)
    : settings_(std::move(settings)), events_(std::move(events)) {}

void RoomRecordingManager::AttachRecorder(const std::shared_ptr<IRecordingService>& recorder)
{
    std::lock_guard<std::mutex> command(command_mutex_);
    recorder_ = recorder;
}

std::optional<uint64_t> RoomRecordingManager::StartRoomRecording(const std::string& room_id, const config::StreamKey& stream)
{
    if (room_id.empty() || stream.session_id.empty() || stream.stream_id.empty()) return std::nullopt;
    std::lock_guard<std::mutex> command(command_mutex_);
    const auto recorder = recorder_.lock();
    if (!recorder) return std::nullopt;

    uint64_t id;
    {
        std::lock_guard<std::mutex> lock(recordings_mutex_);
        const auto existing = recordings_.find(stream);
        if (existing != recordings_.end())
        {
            if (existing->second.stopping || existing->second.room_id != room_id) return std::nullopt;
            return existing->second.id;
        }

        if (settings_->Resolve(stream).recording)
        {
            return std::nullopt;
        }
        id = next_recording_id_;
        recordings_.emplace(stream, RecordingTask{id, room_id, {}});
    }

    try
    {
        if (recorder->StartRecording(stream))
        {
            std::lock_guard<std::mutex> lock(recordings_mutex_);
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
    std::shared_ptr<IRecordingService> recorder;
    config::StreamKey stream;
    {
        std::lock_guard<std::mutex> command(command_mutex_);
        recorder = recorder_.lock();
        if (!recorder) return std::nullopt;

        std::lock_guard<std::mutex> lock(recordings_mutex_);
        const auto task = std::find_if(recordings_.begin(), recordings_.end(), [&](const auto& item) {
            return item.second.id == recording_id && item.second.room_id == room_id;
        });
        if (task == recordings_.end() || task->second.stopping) return std::nullopt;
        stream = task->first;
        task->second.stopping = true;
    }
    return Finalize(stream, *recorder);
}

std::optional<RoomRecordingStatus> RoomRecordingManager::GetRoomRecording(
    const std::string& room_id, uint64_t recording_id) const
{
    std::lock_guard<std::mutex> lock(recordings_mutex_);
    // The task is inserted before enabling the recorder so early Worker events can find it.
    if (recording_id >= next_recording_id_) return std::nullopt;

    const auto matches = [&](const RecordingTask& task) {
        return task.id == recording_id && task.room_id == room_id;
    };
    const auto active = std::find_if(recordings_.begin(), recordings_.end(),
        [&](const auto& item) { return matches(item.second); });
    if (active != recordings_.end())
    {
        auto status = active->second.status;
        if (active->second.stopping) status.state = RoomRecordingState::Stopping;
        return status;
    }

    const auto recent = std::find_if(recent_recordings_.rbegin(), recent_recordings_.rend(), matches);
    if (recent == recent_recordings_.rend()) return std::nullopt;
    return recent->status;
}

RoomRecordingResult RoomRecordingManager::Finalize(const config::StreamKey& stream, IRecordingService& recorder)
{
    bool finalized;
    try
    {
        // The Worker can emit SegmentCompleted while StopRecording waits for it.
        finalized = recorder.StopRecording(stream);
    }
    catch (...)
    {
        std::lock_guard<std::mutex> lock(recordings_mutex_);
        recordings_.at(stream).stopping = false;
        throw;
    }

    std::lock_guard<std::mutex> lock(recordings_mutex_);
    auto task = recordings_.extract(stream);
    auto& finished = task.mapped();
    auto& status = finished.status;
    if (!finalized) status.state = RoomRecordingState::Failed;
    else if (status.files.empty()) status.state = RoomRecordingState::Empty;
    else status.state = RoomRecordingState::Completed;
    finished.stopping = false;
    recent_recordings_.push_back(std::move(finished));
    if (recent_recordings_.size() > kRecentRecordingLimit) recent_recordings_.pop_front();
    return RoomRecordingResult{finalized, recent_recordings_.back().status.files};
}

void RoomRecordingManager::StopRoom(const std::string& room_id)
{
    std::vector<uint64_t> recording_ids;
    {
        std::lock_guard<std::mutex> command(command_mutex_);
        std::lock_guard<std::mutex> lock(recordings_mutex_);
        for (const auto& item : recordings_)
            if (item.second.room_id == room_id && !item.second.stopping)
                recording_ids.push_back(item.second.id);
    }
    for (const auto id : recording_ids) StopRoomRecording(room_id, id);
}

void RoomRecordingManager::OnRecordingEvent(const RecordingEvent& event)
{
    {
        std::lock_guard<std::mutex> lock(recordings_mutex_);
        const auto& source = event.instance.session;
        const auto task = recordings_.find({source.session_id, source.stream_id});
        if (task != recordings_.end())
        {
            auto& status = task->second.status;
            switch (event.type)
            {
            case RecordingEventType::SessionRecording:
                status.state = RoomRecordingState::Recording;
                break;
            case RecordingEventType::SessionStopped:
            case RecordingEventType::SessionFailed:
                status.state = RoomRecordingState::WaitingForMedia;
                break;
            case RecordingEventType::SegmentCompleted:
                if (event.segment) status.files.push_back(event.segment->relative_path);
                break;
            default:
                break;
            }
        }
    }
    if (events_) events_->OnRecordingEvent(event);
}
}
