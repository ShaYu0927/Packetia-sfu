#ifndef _SHARDEDWORKERPOOL_H_
#define _SHARDEDWORKERPOOL_H_

#include <algorithm>
#include <cstdint>
#include <cstddef>
#include <vector>
#include <deque>
#include <thread>
#include "ThreadManager.h"
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <functional>
#include <shared_mutex>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>

#include "SharedBuffer.h"
#include "MediaLatency.h"
#include "RuntimeMetrics.h"

// Shared names for worker pool registration, submission and shutdown.
#define POOL_MEDIA "media"
#define POOL_SIP "sip"
#define POOL_RTSP "rtsp"
#define POOL_ENDPOINT "endpoint_pool"
#define POOL_RECORD "recording"
#define POOL_TRANSCODE "transcode"

// Legacy endpoint pool spelling accepted by NormalizeName().
#define POOL_ENDPOINT_ALIAS "endpointpool"

enum class WorkType : uint32_t
{
    Invalid = 0,

    /* 媒体类 */
    Rtp,
    Rtcp,
    Stun,
    Dtls,

    /* 网络原始数据 */
    RawTcp,
    RawUdp,

    /* 控制/系统类 */
    Timer,
    Control,

    // Type-erased C++ task for globally managed business worker pools.
    Function,

    // Encoded media frame consumed by the recording module.
    Recording
};

struct WorkJob
{
    WorkJob() = default;
    WorkJob(const WorkJob&) = delete;
    WorkJob& operator=(const WorkJob&) = delete;
    WorkJob(WorkJob&&) noexcept = default;
    WorkJob& operator=(WorkJob&&) noexcept = default;

    // key selects a worker shard. target_id identifies the endpoint/session
    // that owns the job; keeping them separate allows per-stream affinity.
    uint64_t key = 0;
    uint64_t target_id = 0;
    // Optional negotiated media binding (e.g. an RTSP SETUP track).
    std::string media_track_id;
    // Subscription media generation captured before cross-worker forwarding.
    uint64_t media_generation = 0;
    WorkType type = WorkType::Invalid;

    // Byte ownership and bounds always travel together across the queue.
    common::SharedBuffer payload;

    uint64_t enqueue_ts = 0;
    uint64_t metrics_enqueue_ns = 0;
    media_latency::PacketTrace media_trace;

    // Non-byte business objects, e.g. RecordingDispatcher::FrameJob.
    // Media packet bytes belong exclusively in payload.
    std::shared_ptr<void> owner;

    void (*handler)(WorkJob&, void* ctx) = nullptr;

    std::function<void()> function;
};

struct SessionEntry
{
    uint32_t type;   // UDP / TCP / HTTP / 
    void*    ptr;
};

struct WorkerContext
{
    std::unordered_map<uint64_t, SessionEntry> sessions;
};

enum : uint32_t
{
    WORKJOB_TYPE_UNKNOWN = 0,

    WORKJOB_TYPE_TCP_PACKET,
    WORKJOB_TYPE_UDP_PACKET,

    WORKJOB_TYPE_RTSP,
    WORKJOB_TYPE_RTP,
    WORKJOB_TYPE_RTCP,
    WORKJOB_TYPE_STUN,
    WORKJOB_TYPE_DTLS,

    WORKJOB_TYPE_FN,
};

struct IJobHandler
{
    virtual ~IJobHandler() = default;
    virtual void handle(WorkJob& job) = 0;
    // Modules that keep worker-local state can override these hooks. Existing
    // handlers continue to use handle(job) unchanged.
    virtual void handle(WorkJob& job, std::size_t worker_index)
    {
        (void)worker_index;
        handle(job);
    }
    virtual void on_worker_tick(std::size_t worker_index) { (void)worker_index; }
    virtual void on_worker_stop(std::size_t worker_index) { (void)worker_index; }
    virtual uint32_t worker_tick_interval_ms() const { return 100; }
};



class ShardedWorkerPool
{
public:
    enum class DropPolicy { DropHead, DropTail };
    static constexpr size_t kDefaultMaxQueueBytes = 16 * 1024 * 1024;

    typedef struct ThreadStats
    {
        std::uint64_t enqueued = 0;
        std::uint64_t dequeued = 0;
        std::uint64_t dropped  = 0;
        std::size_t   max_depth_seen = 0;
        std::size_t   queue_depth = 0;
        std::size_t   queue_bytes = 0;
        std::size_t   max_bytes_seen = 0;
        std::size_t   worker_count = 0;
    }ThreadStats;

    ShardedWorkerPool() = default;

    ~ShardedWorkerPool() { shutdown(true); }

    void shutdown(bool drain);

    int post(WorkJob&& job);

    int start(std::size_t worker_count,
               std::shared_ptr<IJobHandler> handler,
               std::size_t max_queue_len = 4096,
               DropPolicy drop = DropPolicy::DropHead,
               std::size_t max_queue_bytes = kDefaultMaxQueueBytes,
               std::string name = "worker");


    ThreadStats Status() const
    {
        std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mtx_);
        ThreadStats sum;
        sum.worker_count = workers_.size();
        for (auto& up : workers_)
        {
            std::lock_guard<std::mutex> lock(up->mtx);
            sum.enqueued += up->st.enqueued;
            sum.dequeued += up->st.dequeued;
            sum.dropped  += up->st.dropped;
            sum.queue_depth += up->q.size();
            sum.queue_bytes += up->st.queue_bytes;
            sum.max_bytes_seen = std::max(sum.max_bytes_seen, up->st.max_bytes_seen);
            if (up->st.max_depth_seen > sum.max_depth_seen)
                sum.max_depth_seen = up->st.max_depth_seen;
        }
        return sum;
    }

private:

    struct Worker
    {
        std::mutex mtx;
        std::condition_variable cv;
        std::deque<WorkJob> q;
        utils::ManagedThread th;

        std::atomic<bool> running{false};
        std::atomic<bool> draining{false};

        ThreadStats st;
        std::shared_ptr<monitoring::WorkerMetrics> metrics;
        void UpdateMetrics()
        {
            if (metrics) metrics->Queue(q.size(), st.queue_bytes,
                           q.empty() ? 0 : q.front().metrics_enqueue_ns, st.dropped);
        }
    };

    std::size_t shard_index(std::uint64_t key) const;

    void worker_loop(Worker& w, std::size_t idx);

    std::vector<std::unique_ptr<Worker>> workers_;
    std::shared_ptr<IJobHandler> handler_;

    std::size_t max_queue_len_ = 4096;
    std::size_t max_queue_bytes_ = kDefaultMaxQueueBytes;
    DropPolicy drop_policy_ = DropPolicy::DropHead;
    std::atomic<bool> started_{false};
    mutable std::mutex lifecycle_mtx_;

};



class WorkerService final 
{
public:
    struct PoolStatus
    {
        std::string name;
        ShardedWorkerPool::ThreadStats stats;
    };

    static int create_pool(const std::string& name,
                           std::size_t worker_count,
                           std::shared_ptr<IJobHandler> handler,
                           std::size_t max_queue_len = 2048,
                           ShardedWorkerPool::DropPolicy drop = ShardedWorkerPool::DropPolicy::DropHead,
                           std::size_t max_queue_bytes = ShardedWorkerPool::kDefaultMaxQueueBytes);

    static int create_function_pool(
        std::string_view name,
        std::size_t worker_count,
        std::size_t max_queue_len = 2048,
        ShardedWorkerPool::DropPolicy drop = ShardedWorkerPool::DropPolicy::DropTail);

    static void destroy_pool(std::string_view name, bool drain);
    static void destroy_all(bool drain = true);

    static int post(std::string_view name, WorkJob&& job);

    static int post_fn(std::string_view name, std::function<void()> fn);
    static int post_fn(std::string_view name, std::uint64_t affinity_key,
                       std::function<void()> fn);

    static bool exists(std::string_view name);

    static std::shared_ptr<ShardedWorkerPool> get_pool_shared(std::string_view name);
    [[deprecated("use get_pool_shared() for lifetime safety")]]
    static ShardedWorkerPool* get_pool(std::string_view name);

    static std::vector<PoolStatus> status();
    static std::vector<std::string> pool_names();


private:
    WorkerService() = delete;

    static std::string NormalizeName(std::string_view name);

    static std::shared_mutex mtx_;
    static std::unordered_map<std::string, std::shared_ptr<ShardedWorkerPool>> pools_;
};

#endif
