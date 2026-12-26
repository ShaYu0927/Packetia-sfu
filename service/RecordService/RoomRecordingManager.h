#pragma once

#include "AppConfig.h"
#include "IRecordingService.h"
#include "RecordingTypes.h"

#include <deque>
#include <map>
#include <mutex>

namespace config { class ConfigStore; }

namespace service
{
struct RoomRecordingResult
{
    bool finalized = false;
    std::vector<std::string> files;
};

enum class RoomRecordingState
{
    Starting,
    Recording,
    WaitingForMedia,
    Stopping,
    Completed,
    Empty,
    Failed
};

struct RoomRecordingStatus
{
    RoomRecordingState state = RoomRecordingState::Starting;
    std::vector<std::string> files;
};

class RoomRecordingManager final : public IRecordingEventSink
{
public:
    RoomRecordingManager(std::shared_ptr<config::ConfigStore> settings,
                         std::shared_ptr<IRecordingEventSink> events);
    void AttachRecorder(const std::shared_ptr<IRecordingService>& recorder);

    std::optional<uint64_t> StartRoomRecording(const std::string& room_id, const config::StreamKey& stream);
    std::optional<RoomRecordingResult> StopRoomRecording(const std::string& room_id, uint64_t recording_id);
    std::optional<RoomRecordingStatus> GetRoomRecording(const std::string& room_id, uint64_t recording_id) const;
    void StopRoom(const std::string& room_id);
    void OnRecordingEvent(const RecordingEvent& event) override;

private:
    struct RecordingTask
    {
        uint64_t id;
        std::string room_id;
        RoomRecordingStatus status;
        bool stopping = false;
    };

    RoomRecordingResult Finalize(const config::StreamKey& stream, IRecordingService& recorder);

    const std::shared_ptr<config::ConfigStore> settings_;
    const std::shared_ptr<IRecordingEventSink> events_;
    std::weak_ptr<IRecordingService> recorder_;
    // Control paths acquire command_mutex_ before recordings_mutex_.
    // Finalize enters the recorder with both locks released.
    std::mutex command_mutex_;
    mutable std::mutex recordings_mutex_;
    uint64_t next_recording_id_ = 1;
    std::map<config::StreamKey, RecordingTask> recordings_;
    std::deque<RecordingTask> recent_recordings_;
};
}
