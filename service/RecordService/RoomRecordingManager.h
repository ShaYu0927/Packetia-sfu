#pragma once

#include "AppConfig.h"
#include "IRecordingService.h"
#include "RecordingTypes.h"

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

// Room requests are serialized separately from recording worker callbacks.
class RoomRecordingManager final : public IRecordingEventSink
{
public:
    RoomRecordingManager(std::shared_ptr<config::ConfigStore> settings,
                         std::shared_ptr<IRecordingEventSink> events);
    void AttachRecorder(const std::shared_ptr<IRecordingService>& recorder);

    std::optional<uint64_t> StartRoomRecording(const std::string& room_id, const config::StreamKey& stream);
    std::optional<RoomRecordingResult> StopRoomRecording(const std::string& room_id, uint64_t recording_id);
    void StopRoom(const std::string& room_id);
    void OnRecordingEvent(const RecordingEvent& event) override;

private:
    struct ActiveRecording
    {
        uint64_t id;
        std::string room_id;
        std::vector<std::string> files;
    };

    using Recordings = std::map<config::StreamKey, ActiveRecording>;
    std::optional<RoomRecordingResult> Finalize(const config::StreamKey& stream);

    const std::shared_ptr<config::ConfigStore> settings_;
    const std::shared_ptr<IRecordingEventSink> events_;
    std::weak_ptr<IRecordingService> recorder_;
    std::mutex command_mutex_;
    std::mutex recordings_mutex_;
    uint64_t next_recording_id_ = 1;
    Recordings recordings_;
};
}
