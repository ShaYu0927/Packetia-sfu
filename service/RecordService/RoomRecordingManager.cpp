#include "RoomRecordingManager.h"
#include "logger.h"


std::optional<uint64_t> RoomRecordingManager::StartRoomRecording(const std::string& room_id, const config::StreamKey& stream)
{
    if(room_id.empty() || stream.session_id.empty() || stream.stream_id.empty())
    {
        return std::nullopt;
    }

    for(const auto& entry : active_tasks_)
    {
        const auto& task = entry.second;
        const bool same_stream = task.stream.stream_id == stream.stream_id && task.stream.session_id == stream.session_id;
        if(task.room_id == room_id && same_stream)
        {
            return std::nullopt;
        }
    }

    const uint64_t recording_id = next_recording_id_++;
    active_tasks_.emplace(recording_id, RoomRecordingTask{std::to_string(recording_id), room_id, stream});

    try
    {
        if(!recorder_.StartRecording(stream))
        {
            active_tasks_.erase(recording_id);
            return std::nullopt;
        }
    }
    catch(const std::exception& e)
    {
        active_tasks_.erase(recording_id);
        LOG_ERROR("[RECORD] start room recording failed",
              " room_id=", room_id,
              " recording_id=", recording_id,
              " error=", e.what());
        return std::nullopt;
    }
    return recording_id;
}


bool RoomRecordingManager::StopRoomRecording(uint64_t recording_id)
{
    const auto task = active_tasks_.find(recording_id);
    if(task == active_tasks_.end())
    {
        return false;
    }

    const bool finished = recorder_.StopRecording(task->second.stream);
    active_tasks_.erase(task);
    return finished;
}