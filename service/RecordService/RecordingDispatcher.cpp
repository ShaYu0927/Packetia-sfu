#include "RecordingDispatcher.h"
#include "EncodedFrameRouter.h"
#include "logger.h"
#include <chrono>
#include <condition_variable>
#include <stdexcept>
#include <utility>

namespace service {
namespace {
uint64_t NowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
}

/** @brief 记录一路录制流的队列占用、Worker 会话状态和预留名额。 */
struct RecordingDispatcher::StreamEntry
{
    explicit StreamEntry(config::StreamKey value) : key(std::move(value)) {}
    config::StreamKey key;       ///< 由 session_id 和 stream_id 组成的流标识。
    size_t frames       = 0;     ///< 已入队和尚在处理的帧数。
    size_t bytes        = 0;     ///< 这些帧占用的内存，单位为字节。
    uint64_t epoch      = 0;     ///< 帧任务的当前代次，Worker 会丢弃旧代次的任务。
    bool restart        = false; ///< 收到下一帧有效任务时，结束旧会话并重建录制会话。
    bool policy_stop    = false; ///< 录制策略已关闭，通知 Worker 结束当前会话。
    bool draining       = false; ///< 正在停止录制，拒绝新帧并等待已接收的帧处理完毕。
    bool close_ok       = true;  ///< 累计当前录制的会话收尾结果，供主动停录返回。
    bool active         = false; ///< 对应的 Worker 当前持有这路流的录制会话。
    bool reserved       = false; ///< 标记手动启动是否已为这路流预留录制名额。
    std::condition_variable drained; ///< 只唤醒等待这一路收尾的调用方。

    bool IsDrained() const { return frames == 0 && !active; }
};

struct RecordingDispatcher::FrameJob
{
    media::EncodedFrameEvent event;
    std::shared_ptr<StreamEntry> stream;
    uint64_t epoch = 0;
};

class RecordingDispatcher::JobHandler final : public IJobHandler
{
public:
    struct SessionEntry
    {
        std::shared_ptr<StreamEntry> stream;
        std::unique_ptr<RecordingSession> session;
    };
    using Sessions = std::map<config::StreamKey, SessionEntry>;

    JobHandler(RecordingDispatcher& owner, size_t workers)
        : owner_(owner), sessions_(workers) {}

    void handle(WorkJob&) override {}

    void handle(WorkJob& job, size_t worker) override
    {
        if (job.type != WorkType::Recording || worker >= sessions_.size()) return;
        auto frame = std::static_pointer_cast<FrameJob>(job.owner);
        if (!frame || !frame->event.Valid()) return;

        bool stale = false;
        bool restart = false;
        auto reason = RecordingStopReason::QueueOverflow;
        const auto& key = frame->stream->key;
        {
            std::lock_guard<std::mutex> lock(owner_.mutex_);
            stale = frame->epoch != frame->stream->epoch;
            if (!frame->stream->draining && owner_.config_ &&
                !owner_.config_->Allows(config::Feature::Recording, key)) stale = true;
            if (!stale && frame->stream->restart) 
            {
                restart = true;
                frame->stream->restart = false;
                if (frame->stream->policy_stop) reason = RecordingStopReason::ConfigurationChanged;
                frame->stream->policy_stop = false;
            }
        }

        auto& shard = sessions_[worker];
        auto found = shard.find(key);
        if (stale) 
        {
            ++owner_.dropped_;
            owner_.Complete(frame->stream, frame->event.frame->StorageSize());
            return;
        }

        try {
            const auto now = NowMs();
            if (restart && found != shard.end()) 
            {
                found->second.session->Close(reason, now);
                shard.erase(found);
                found = shard.end();
            }
            if (found == shard.end()) 
            {
                SessionEntry entry;
                entry.stream = frame->stream;
                const RecordingSessionKey session_key{key.session_id, key.stream_id};
                entry.session = std::make_unique<RecordingSession>(
                    *owner_.context_, session_key, ++owner_.context_->instance_sequence, now);
                found = shard.emplace(key, std::move(entry)).first;
                std::lock_guard<std::mutex> lock(owner_.mutex_);
                frame->stream->active = true;
            }
            found->second.session->InputFrame(frame->event, now);
            if (found->second.session->Tick(now, false))
            {
                const bool ok = found->second.session->State() != RecordingSessionState::Failed;
                shard.erase(found);
                MarkInactive(frame->stream, ok);
            }
        } catch (const std::exception& error) 
        {
            LOG_ERROR("[RECORD] worker task failed, session=", key.session_id,
                      " stream=", key.stream_id, " error=", error.what());
            ++owner_.errors_;
            if (found != shard.end()) shard.erase(found);
            MarkInactive(frame->stream, false);
        } catch (...) 
        {
            LOG_ERROR("[RECORD] worker task failed, session=", key.session_id,
                      " stream=", key.stream_id, " error=unknown");
            ++owner_.errors_;
            if (found != shard.end()) shard.erase(found);
            MarkInactive(frame->stream, false);
        }
        owner_.Complete(frame->stream, frame->event.frame->StorageSize());
    }

    void on_worker_tick(size_t worker) override
    {
        if (worker >= sessions_.size()) return;
        auto& shard = sessions_[worker];
        const auto now = NowMs();
        for (auto it = shard.begin(); it != shard.end();) {
            bool ok = true;
            try {
                bool policy_stop, draining, queued;
                {
                    std::lock_guard<std::mutex> lock(owner_.mutex_);
                    draining = it->second.stream->draining;
                    queued = it->second.stream->frames != 0;
                    policy_stop = it->second.stream->policy_stop;
                    if (policy_stop) {
                        it->second.stream->policy_stop = false;
                        it->second.stream->restart = false;
                    }
                }
                if (draining && queued) { ++it; continue; }
                if (draining) it->second.session->Finish(RecordingStopReason::UserRequested, now);
                else if (policy_stop) it->second.session->Close(RecordingStopReason::ConfigurationChanged, now);
                else if (!it->second.session->Tick(now, false)) { ++it; continue; }
                ok = it->second.session->State() != RecordingSessionState::Failed;
            } catch (const std::exception& error) {
                LOG_ERROR("[RECORD] tick failed, session=", it->first.session_id,
                          " stream=", it->first.stream_id, " error=", error.what());
                ++owner_.errors_;
                ok = false;
            } catch (...) {
                ++owner_.errors_;
                ok = false;
            }
            auto stream = it->second.stream;
            it = shard.erase(it);
            MarkInactive(stream, ok);
        }
    }

    void on_worker_stop(size_t worker) override
    {
        if (worker >= sessions_.size()) return;
        for (auto& item : sessions_[worker]) {
            bool ok = false;
            try {
                bool draining;
                {
                    std::lock_guard<std::mutex> lock(owner_.mutex_);
                    draining = item.second.stream->draining;
                }
                const auto now = NowMs();
                if (draining) item.second.session->Finish(RecordingStopReason::UserRequested, now);
                else if (!item.second.session->Tick(now, true))
                    item.second.session->Close(RecordingStopReason::ServiceStopping, now);
                ok = item.second.session->State() != RecordingSessionState::Failed;
            } catch (...) {
                ++owner_.errors_;
            }
            MarkInactive(item.second.stream, ok);
        }
        sessions_[worker].clear();
    }

private:
    void MarkInactive(const std::shared_ptr<StreamEntry>& stream, bool ok)
    {
        bool notify;
        {
            std::lock_guard<std::mutex> lock(owner_.mutex_);
            stream->active = false;
            stream->close_ok &= ok;
            owner_.RetireLocked(stream);
            notify = stream->draining && stream->IsDrained();
        }
        if (notify) stream->drained.notify_all();
    }

    RecordingDispatcher& owner_;
    std::vector<Sessions> sessions_;
};

RecordingDispatcher::RecordingDispatcher(const RecordingOptions& options,
    std::shared_ptr<RecordingContext> context,
    std::atomic<uint64_t>& accepted, std::atomic<uint64_t>& dropped,
    std::atomic<uint64_t>& errors, std::shared_ptr<const config::ConfigStore> config)
    : options_(options), config_(std::move(config)), context_(std::move(context)), accepted_(accepted),
      dropped_(dropped), errors_(errors) {}

RecordingDispatcher::~RecordingDispatcher() { Stop(); }

void RecordingDispatcher::Start()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (started_) throw std::logic_error("recording dispatcher already started");
    if (!context_ || !options_.worker_count || !options_.max_queue_frames ||
        !options_.max_queue_bytes || !options_.max_stream_queue_frames ||
        !options_.max_stream_queue_bytes || !options_.max_streams)
        throw std::invalid_argument("invalid recording dispatcher limits");
    auto workers = std::make_unique<WorkerRegistry>();
    workers->Add({POOL_RECORD, options_.worker_count, options_.max_queue_frames,
                  ShardedWorkerPool::DropPolicy::DropTail},
                 std::make_shared<JobHandler>(*this, options_.worker_count));
    if (workers->Start() != 0)
    {
        throw std::runtime_error("start recording worker pool failed");
    }
    workers_ = std::move(workers);
    started_ = true;
    accepting_ = true;
}

void RecordingDispatcher::Stop()
{
    std::unique_ptr<WorkerRegistry> workers;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        accepting_ = false;
        started_ = false;
        workers = std::move(workers_);
    }
    if (workers) workers->Stop(true);
    std::lock_guard<std::mutex> lock(mutex_);
    streams_.clear();
    queued_ = {};
}

bool RecordingDispatcher::StartStream(const config::StreamKey& key, const std::function<void()>& enable)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!accepting_ || !started_) return false;

    auto found = streams_.find(key);
    const bool new_stream = found == streams_.end();
    if (new_stream)
    {
        if (streams_.size() >= options_.max_streams) return false;
        found = streams_.emplace(key, std::make_shared<StreamEntry>(key)).first;
    }
    else if (found->second->draining)
    {
        return false;
    }

    try
    {
        enable();
    }
    catch (...)
    {
        if (new_stream) streams_.erase(found);
        throw;
    }

    auto& entry = *found->second;
    if (!entry.reserved) entry.close_ok = true;
    entry.reserved = true;
    return true;
}

bool RecordingDispatcher::Post(const media::EncodedFrameEvent& event)
{
    if (!event.Valid())
    {
        return false;
    }

    const config::StreamKey key{event.source.session_id, event.source.stream_id};
    const auto affinity_key = AffinityKey(key);
    const size_t bytes = event.frame->StorageSize();

    std::lock_guard<std::mutex> lock(mutex_);
    if (!accepting_ || !started_)
    {
        return false;
    }
    if (config_ && !config_->Allows(config::Feature::Recording, key))
    {
        return false;
    }

    const auto found = streams_.find(key);
    const bool new_stream = found == streams_.end();
    if (new_stream && streams_.size() >= options_.max_streams)
    {
        ++dropped_;
        return false;
    }

    auto stream = new_stream ? nullptr : found->second;
    if (stream && stream->draining)
    {
        return false;
    }

    const bool global_queue_full = queued_.frames >= options_.max_queue_frames ||
        bytes > options_.max_queue_bytes - queued_.bytes;
    const size_t stream_frames = stream ? stream->frames : 0;
    const size_t stream_bytes = stream ? stream->bytes : 0;
    const bool stream_queue_full = stream_frames >= options_.max_stream_queue_frames ||
        bytes > options_.max_stream_queue_bytes - stream_bytes;
    if (global_queue_full || stream_queue_full)
    {
        if (stream)
        {
            ++stream->epoch;
            stream->restart = true;
        }
        ++dropped_;
        return false;
    }

    if (new_stream) stream = std::make_shared<StreamEntry>(key);

    WorkJob job{};
    job.key = affinity_key;
    job.type = WorkType::Recording;
    job.owner = std::make_shared<FrameJob>(FrameJob{event, stream, stream->epoch});

    if (new_stream) streams_.emplace(key, stream);
    int posted;
    try
    {
        posted = WorkerService::post(POOL_RECORD, std::move(job));
    }
    catch (...)
    {
        RetireLocked(stream);
        throw;
    }

    if (posted != 0)
    {
        RetireLocked(stream);
        ++dropped_;
        return false;
    }

    // Worker admission takes mutex_ before processing the job.
    ++stream->frames;
    stream->bytes += bytes;
    ++queued_.frames;
    queued_.bytes += bytes;
    ++accepted_;
    return true;
}

RecordingDispatcher::QueueStats RecordingDispatcher::Stats() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return queued_;
}

void RecordingDispatcher::RefreshStreamPolicies()
{
    if (!config_) return;
    std::lock_guard<std::mutex> lock(mutex_);
    const auto snapshot = config_->Snapshot();
    for (auto it = streams_.begin(); it != streams_.end();)
    {
        auto& stream = *it->second;
        if (stream.draining || snapshot->Resolve(it->first).recording)
        {
            ++it;
            continue;
        }

        stream.reserved = false;
        if (!stream.frames && !stream.active)
        {
            it = streams_.erase(it);
            continue;
        }

        // Preserve the boundary even if the stream is enabled again before
        // the next worker tick. Old queued frames cannot enter the new file.
        ++stream.epoch;
        stream.restart = true;
        stream.policy_stop = true;
        ++it;
    }
}

std::shared_ptr<RecordingDispatcher::StreamEntry> RecordingDispatcher::BeginDrain(
    const config::StreamKey& key, const std::function<void()>& disable)
{
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = streams_.find(key);
    // Post and worker admission use the same mutex, so no frame can slip
    // between publishing the disabled policy and marking admitted work to drain.
    disable();
    if (it == streams_.end()) return {};
    auto stream = it->second;
    stream->draining = true;
    stream->policy_stop = false;
    return stream;
}

bool RecordingDispatcher::WaitForDrain(const std::shared_ptr<StreamEntry>& stream)
{
    std::unique_lock<std::mutex> lock(mutex_);
    stream->drained.wait(lock, [&] { return stream->IsDrained(); });
    const auto retired = streams_.find(stream->key);
    if (retired != streams_.end() && retired->second == stream) streams_.erase(retired);
    return stream->close_ok;
}

void RecordingDispatcher::Complete(const std::shared_ptr<StreamEntry>& stream, size_t bytes)
{
    bool notify;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        --stream->frames;
        stream->bytes -= bytes;
        --queued_.frames;
        queued_.bytes -= bytes;
        RetireLocked(stream);
        notify = stream->draining && stream->IsDrained();
    }
    if (notify) stream->drained.notify_all();
}

void RecordingDispatcher::RetireLocked(const std::shared_ptr<StreamEntry>& stream)
{
    if (stream->reserved || stream->draining || stream->frames || stream->active) return;
    const auto found = streams_.find(stream->key);
    if (found != streams_.end() && found->second == stream) streams_.erase(found);
}

uint64_t RecordingDispatcher::AffinityKey(const config::StreamKey& key)
{
    const auto first = static_cast<uint64_t>(std::hash<std::string>{}(key.session_id));
    const auto second = static_cast<uint64_t>(std::hash<std::string>{}(key.stream_id));
    return first ^ (second + 0x9e3779b97f4a7c15ULL + (first << 6) + (first >> 2));
}

}
