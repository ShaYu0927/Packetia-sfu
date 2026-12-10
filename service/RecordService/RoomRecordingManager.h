#ifndef _ROOM_RECORDING_MANAGER_H_
#define _ROOM_RECORDING_MANAGER_H_


#include "AppConfig.h"
#include "IRecordingService.h"
#include <string>

struct RoomRecordingTask
{
    std::string recording_id;  /*  录制任务 id  */
    std::string room_id;       /*  房间 id     */
    config::StreamKey stream;  /*  流标识       */
};

class RoomRecordingManager
{
public:
    explicit RoomRecordingManager(service::IRecordingService& recorder)
        : recorder_(recorder) {}

    std::optional<uint64_t> StartRoomRecording(const std::string& room_id, const config::StreamKey& stream);
    bool StopRoomRecording(uint64_t recording_id);

private:
    service::IRecordingService& recorder_;
    uint64_t next_recording_id_ = 1;
    std::unordered_map<uint64_t, RoomRecordingTask> active_tasks_;
};


#endif