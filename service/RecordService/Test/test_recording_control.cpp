#include "RecordingFixture.h"
#include "RecordingService.h"
#include "RoomRecordingManager.h"
#include <chrono>
#include <condition_variable>
#include <functional>
#include <future>
#include <mutex>

using namespace recording_test;
namespace {
using State = service::RoomRecordingState;
using EventType = service::RecordingEventType;

class Events final : public service::IRecordingEventSink {
public:
    explicit Events(std::function<void(const service::RecordingEvent&)> on_event = {})
        : on_event_(std::move(on_event)) {}

    void OnRecordingEvent(const service::RecordingEvent& event) override {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            events_.push_back(event);
        }
        ready_.notify_all();
        if (on_event_) on_event_(event);
    }
    std::vector<service::RecordingEvent> Find(const std::string& session, service::RecordingEventType type) {
        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<service::RecordingEvent> result;
        for (const auto& event : events_)
            if (event.instance.session.session_id == session && event.type == type) result.push_back(event);
        return result;
    }
    bool WaitFor(const std::string& session, EventType type, size_t count = 1) {
        std::unique_lock<std::mutex> lock(mutex_);
        return ready_.wait_for(lock, std::chrono::seconds(5), [&] {
            return static_cast<size_t>(std::count_if(events_.begin(), events_.end(), [&](const auto& event) {
                return event.instance.session.session_id == session && event.type == type;
            })) >= count;
        });
    }
private:
    const std::function<void(const service::RecordingEvent&)> on_event_;
    std::mutex mutex_;
    std::condition_variable ready_;
    std::vector<service::RecordingEvent> events_;
};

std::vector<TimedFrame> Published(const std::vector<TimedFrame>& fixture, const char* session,
                                uint64_t endpoint, int64_t offset_us) {
    auto frames = fixture;
    for (auto& value : frames) {
        value.event.source.session_id = session;
        value.event.source.stream_id = "camera";
        value.event.source.endpoint_id = endpoint;
        auto frame = std::make_shared<media::EncodedFrame>(*value.event.frame);
        auto& timestamp = frame->info.timestamp;
        timestamp.pts += av_rescale_q(offset_us, AVRational{1, 1000000},
            AVRational{timestamp.time_base_num, timestamp.time_base_den});
        timestamp.dts = timestamp.pts;
        timestamp.receive_time_ms += offset_us / 1000;
        timestamp.capture_time_ms += offset_us / 1000;
        value.event.frame = std::move(frame);
        value.time_us += offset_us;
    }
    return frames;
}

void TestControl(const std::vector<TimedFrame>& fixture, const std::filesystem::path& directory) {
    config::AppConfig config;
    config.stream_defaults.recording = false;
    config.recording.directory = directory.string();
    // All three recordings stop before discovery expires: Stop must force-open
    // buffered H264/AAC, drain pending packets and write a playable trailer.
    config.recording.discovery_ms = 60000;
    config.recording.idle_timeout_ms = 60000;
    config.recording.segment_ms = 0;
    config.recording.max_streams = 2;
    config.streams[{"zhangsan", "camera"}] = {false, true, false};
    auto settings = std::make_shared<config::ConfigStore>(config);
    auto router = std::make_shared<media::EncodedFrameRouter>();
    auto events = std::make_shared<Events>();
    auto rooms = std::make_shared<service::RoomRecordingManager>(settings, events);
    auto recording = std::make_shared<service::RecordingService>(router, config.recording, rooms, settings);
    rooms->AttachRecorder(recording);
    const config::StreamKey zhangsan{"zhangsan", "camera"}, lisi{"lisi", "camera"};
    const config::StreamKey overflow{"wangwu", "camera"};
    CHECK(!recording->StartRecording(zhangsan));
    CHECK(recording->Init() && recording->Start());
    CHECK(!recording->StartRecording({"", "camera"}));
    CHECK(recording->StopRecording({"not-published", "camera"}));
    settings->SetServiceEnabled(config::Feature::Recording, false);
    CHECK(!recording->StartRecording(zhangsan));
    settings->SetServiceEnabled(config::Feature::Recording, true);
    const auto task = rooms->StartRoomRecording("room-1", zhangsan);
    CHECK(task && recording->StartRecording(lisi));
    CHECK(rooms->StartRoomRecording("room-1", zhangsan) == task);
    CHECK(!rooms->StartRoomRecording("room-2", zhangsan));
    CHECK(recording->StartRecording(zhangsan)); // The reservation already exists.
    CHECK(!rooms->StartRoomRecording("room-1", overflow));
    CHECK(!settings->Resolve(overflow).recording);

    settings->SetStreamRecording(lisi, false);
    recording->RefreshStreamPolicies();
    const auto empty_task = rooms->StartRoomRecording("room-1", overflow);
    CHECK(empty_task);
    const auto empty_result = rooms->StopRoomRecording("room-1", *empty_task);
    CHECK(empty_result && empty_result->finalized && empty_result->files.empty());
    const auto empty_status = rooms->GetRoomRecording("room-1", *empty_task);
    CHECK(empty_status && empty_status->state == State::Empty && empty_status->files.empty());
    CHECK(recording->StartRecording(lisi));
    const auto overrides = settings->Snapshot()->streams.at(zhangsan);
    CHECK(overrides.ai == true && overrides.conference_mix == false);

    auto z0 = Published(fixture, "zhangsan", 101, 0);
    auto l0 = Published(fixture, "lisi", 102, 0);
    for (size_t i = 0; i < z0.size(); ++i) {
        CHECK(router->Publish(z0[i].event) == 1);
        CHECK(router->Publish(l0[i].event) == 1);
    }
    CHECK(!rooms->StopRoomRecording("room-2", *task));
    const auto stopped_task = rooms->StopRoomRecording("room-1", *task);
    CHECK(stopped_task && stopped_task->finalized && stopped_task->files.size() == 1);
    CHECK(recording->StopRecording(zhangsan));
    CHECK(recording->StartRecording(overflow));
    CHECK(recording->StopRecording(overflow));
    auto completed = events->Find("zhangsan", service::RecordingEventType::SegmentCompleted);
    CHECK(completed.size() == 1);
    CHECK(stopped_task->files.front() == std::filesystem::path(completed[0].path).filename().string());
    VerifyMp4(completed[0].path, z0);
    CHECK(events->Find("lisi", service::RecordingEventType::SessionStopped).empty());

    auto z1 = Published(fixture, "zhangsan", 101, 2000000);
    auto l1 = Published(fixture, "lisi", 102, 2000000);
    for (size_t i = 0; i < z1.size(); ++i) {
        CHECK(router->Publish(z1[i].event) == 0);
        CHECK(router->Publish(l1[i].event) == 1);
    }
    CHECK(recording->StartRecording(zhangsan));
    auto z2 = Published(fixture, "zhangsan", 101, 4000000);
    auto l2 = Published(fixture, "lisi", 102, 4000000);
    for (size_t i = 0; i < z2.size(); ++i) {
        CHECK(router->Publish(z2[i].event) == 1);
        CHECK(router->Publish(l2[i].event) == 1);
    }
    CHECK(recording->StopRecording(zhangsan));
    completed = events->Find("zhangsan", service::RecordingEventType::SegmentCompleted);
    CHECK(completed.size() == 2 && completed[0].path != completed[1].path);
    CHECK(completed[0].instance.generation != completed[1].instance.generation);
    VerifyMp4(completed[0].path, z0); // First file was not overwritten or appended.
    VerifyMp4(completed[1].path, z2);
    CHECK(recording->StopRecording(lisi));
    auto li_completed = events->Find("lisi", service::RecordingEventType::SegmentCompleted);
    CHECK(li_completed.size() == 1);
    l0.insert(l0.end(), l1.begin(), l1.end());
    l0.insert(l0.end(), l2.begin(), l2.end());
    VerifyMp4(li_completed[0].path, l0);
    const auto stopped = events->Find("zhangsan", service::RecordingEventType::SessionStopped);
    CHECK(stopped.size() == 2 && stopped.back().reason == service::RecordingStopReason::UserRequested);
    CHECK(recording->Stats().written == fixture.size() * 5);
    CHECK(recording->Stats().dropped == 0 && recording->Stats().errors == 0);

    // An undecodable short recording must not be reported as a successful file.
    const auto failed_task = rooms->StartRoomRecording("room-1", {"missing-keyframe", "camera"});
    CHECK(failed_task);
    auto delta = std::find_if(z0.begin(), z0.end(), [](const TimedFrame& value) {
        return value.event.frame->frame_type == media::EncodedFrameType::Delta;
    });
    CHECK(delta != z0.end());
    auto invalid = delta->event;
    invalid.source.session_id = "missing-keyframe";
    CHECK(router->Publish(invalid) == 1);
    const auto failed_result = rooms->StopRoomRecording("room-1", *failed_task);
    CHECK(failed_result && !failed_result->finalized);
    const auto failed_status = rooms->GetRoomRecording("room-1", *failed_task);
    CHECK(failed_status && failed_status->state == State::Failed && failed_status->files.empty());
    CHECK(events->Find("missing-keyframe", service::RecordingEventType::SessionFailed).size() == 1);
    CHECK(events->Find("missing-keyframe", service::RecordingEventType::SegmentCompleted).empty());
    recording->Stop();
    CHECK(router->Publish(z2.front().event) == 0);
    size_t files = 0;
    for (const auto& file : std::filesystem::directory_iterator(directory)) {
        if (file.path().filename() == ".index") continue;
        CHECK(file.path().extension() == ".mp4" && file.path().filename().string().front() != '.');
        ++files;
    }
    CHECK(files == 3);
    for (const auto& file : completed) std::cout << "zhangsan: " << file.path << '\n';
    std::cout << "lisi: " << li_completed[0].path << '\n';
}

void TestStatusAcrossIdle(const std::vector<TimedFrame>& fixture, const std::filesystem::path& directory) {
    config::AppConfig config;
    config.stream_defaults.recording = false;
    config.recording.directory = directory.string();
    config.recording.discovery_ms = 50;
    config.recording.idle_timeout_ms = 800;
    config.recording.segment_ms = 0;
    auto settings = std::make_shared<config::ConfigStore>(config);
    auto router = std::make_shared<media::EncodedFrameRouter>();
    const config::StreamKey stream{"idle-test", "camera"};
    std::promise<void> entered_finish, finish;
    auto worker_finishing = entered_finish.get_future();
    auto allow_finish = finish.get_future();
    auto events = std::make_shared<Events>([&](const service::RecordingEvent& event) {
        if (event.instance.session.session_id == stream.session_id && event.type == EventType::SessionStopped &&
            event.reason == service::RecordingStopReason::UserRequested) {
            entered_finish.set_value();
            allow_finish.wait_for(std::chrono::seconds(10));
        }
    });
    auto rooms = std::make_shared<service::RoomRecordingManager>(settings, events);
    auto recording = std::make_shared<service::RecordingService>(router, config.recording, rooms, settings);
    rooms->AttachRecorder(recording);
    CHECK(recording->Init() && recording->Start());

    const auto id = rooms->StartRoomRecording("room-1", stream);
    CHECK(id);
    const auto status = [&] {
        const auto current = rooms->GetRoomRecording("room-1", *id);
        CHECK(current);
        return *current;
    };
    CHECK(status().state == State::Starting);
    CHECK(!rooms->GetRoomRecording("room-2", *id));

    const auto first = Published(fixture, "idle-test", 101, 0);
    for (const auto& frame : first) CHECK(router->Publish(frame.event) == 1);
    CHECK(events->WaitFor(stream.session_id, EventType::SessionRecording));
    CHECK(status().state == State::Recording);
    CHECK(events->WaitFor(stream.session_id, EventType::SessionStopped));
    const auto idle = status();
    CHECK(idle.state == State::WaitingForMedia && idle.files.size() == 1);

    const auto second = Published(fixture, "idle-test", 101, 2000000);
    for (const auto& frame : second) CHECK(router->Publish(frame.event) == 1);
    CHECK(events->WaitFor(stream.session_id, EventType::SessionRecording, 2));
    CHECK(status().state == State::Recording);
    const config::StreamKey other_stream{"other", "camera"};
    const auto other_frames = Published(fixture, other_stream.session_id.c_str(), 102, 0);
    auto pending_stop = std::async(std::launch::async, [&] { return rooms->StopRoomRecording("room-1", *id); });
    const bool finishing = worker_finishing.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
    auto other_room = std::async(std::launch::async, [&] {
        CHECK(status().state == State::Stopping);
        CHECK(!rooms->StartRoomRecording("room-1", stream));
        CHECK(!rooms->StopRoomRecording("room-1", *id));
        const auto other_id = rooms->StartRoomRecording("room-2", other_stream);
        CHECK(other_id);
        const auto other_stop = rooms->StopRoomRecording("room-2", *other_id);
        CHECK(other_stop && other_stop->finalized && other_stop->files.empty());
        const auto next_id = rooms->StartRoomRecording("room-2", other_stream);
        CHECK(next_id);
        for (const auto& frame : other_frames) CHECK(router->Publish(frame.event) == 1);
        return *next_id;
    });
    const bool other_room_finished = other_room.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
    finish.set_value();
    CHECK(finishing && other_room_finished);
    const auto other_id = other_room.get();
    const auto stopped = pending_stop.get();
    CHECK(stopped && stopped->finalized && stopped->files.size() == 2);
    const auto finished = status();
    CHECK(finished.state == State::Completed && finished.files == stopped->files);
    CHECK(finished.files.front() == idle.files.front());
    CHECK(!rooms->GetRoomRecording("room-2", *id));
    VerifyMp4((directory / finished.files[0]).string(), first);
    VerifyMp4((directory / finished.files[1]).string(), second);
    const auto other_stop = rooms->StopRoomRecording("room-2", other_id);
    CHECK(other_stop && other_stop->finalized && other_stop->files.size() == 1);
    VerifyMp4((directory / other_stop->files.front()).string(), other_frames);
}

void TestQueueRejection(const TimedFrame& input, const std::filesystem::path& directory) {
    config::AppConfig config;
    config.recording.directory = directory.string();
    config.recording.max_streams = 1;
    config.recording.max_stream_queue_bytes = 1;
    config.stream_defaults.recording = true;
    auto settings = std::make_shared<config::ConfigStore>(config);
    auto router = std::make_shared<media::EncodedFrameRouter>();
    auto recording = std::make_shared<service::RecordingService>(router, config.recording, nullptr, settings);
    CHECK(recording->Init() && recording->Start());

    const config::StreamKey manual{"manual", "camera"};
    auto frame = input.event;
    CHECK(frame.frame->StorageSize() > config.recording.max_stream_queue_bytes);
    frame.source.session_id = "automatic";
    frame.source.stream_id = "camera";
    CHECK(!recording->SubmitFrame(frame));
    CHECK(recording->StartRecording(manual));

    frame.source.session_id = manual.session_id;
    CHECK(!recording->SubmitFrame(frame));
    CHECK(!recording->StartRecording({"next", "camera"}));
    const auto stats = recording->Stats();
    CHECK(stats.queue_depth == 0 && stats.queue_bytes == 0);
    CHECK(recording->StopRecording(manual));
    CHECK(recording->StartRecording({"next", "camera"}));
}
}

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    try {
        const std::filesystem::path directory(argv[2]);
        std::filesystem::create_directories(directory);
        CHECK(std::filesystem::is_empty(directory));
        auto frames = LoadFixture(argv[1]);
        Order(frames, false);
        CHECK(!frames.empty());
        TestControl(frames, directory);
        TestStatusAcrossIdle(frames, directory / "status-across-idle");
        TestQueueRejection(frames.front(), directory);
        std::cout << "Passed: recording status, reservations, queue rejection, stream start/stop/restart and finalization\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "Recording control regression failed: " << error.what() << "\nArtifacts: " << argv[2] << '\n';
        return 1;
    }
}
