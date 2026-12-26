#include "PacedSendQueue.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <deque>
#include <mutex>
#include <optional>
#include <utility>

namespace media::transport
{
namespace
{
uint64_t NowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
// Reserved capacity keeps a video burst from consuming audio/control slots.
constexpr std::array<std::size_t, 4> kByteLimits{16 * 1024, 48 * 1024, 192 * 1024, 32 * 1024};
constexpr std::array<std::size_t, 4> kPacketLimits{32, 96, 384, 64};
constexpr auto kProbeLane = static_cast<std::size_t>(PacedSendQueue::Priority::Probe);
constexpr double kBurstBytes = 1200;
}

struct PacedSendQueue::State
{
    Schedule schedule;
    Consume consume;
    Rate rate;
    Clock clock;
    mutable std::mutex mutex;
    std::array<std::deque<Packet>, kByteLimits.size()> queues;
    std::array<std::size_t, kByteLimits.size()> bytes{}, packets{};
    uint64_t rejected = 0, last_ms = 0;
    double credit = 0;
    uint32_t previous_rate = 0;
    int probe_cluster_id = -1;
    double next_probe_send_ms = 0;
    bool scheduled = false, closed = false;

    void Clear()
    {
        // A popped packet remains charged until its consume callback returns.
        for (std::size_t lane = 0; lane < queues.size(); ++lane)
        {
            for (const auto& packet : queues[lane]) { bytes[lane] -= packet.bytes.size(); --packets[lane]; }
            queues[lane].clear();
        }
        credit = 0;
        previous_rate = 0;
        last_ms = clock();
        probe_cluster_id = -1;
        next_probe_send_ms = 0;
    }
    bool Empty() const
    { return queues[0].empty() && queues[1].empty() && queues[2].empty() && queues[kProbeLane].empty(); }

    double ProbeWaitMs() const
    {
        const auto& probes = queues[kProbeLane];
        if (probes.empty() || probes.front().probe->cluster_id != probe_cluster_id) return 0;
        return std::max(0.0, std::floor(next_probe_send_ms) - static_cast<double>(clock()));
    }
};

PacedSendQueue::PacedSendQueue(Schedule schedule, Consume consume, Rate rate, Clock clock)
    : state_(std::make_shared<State>())
{
    state_->schedule = std::move(schedule);
    state_->consume = std::move(consume);
    state_->rate = std::move(rate);
    state_->clock = clock ? std::move(clock) : Clock{NowMs};
    state_->last_ms = state_->clock();
}

PacedSendQueue::~PacedSendQueue() { Close(); }

PacedSendQueue::Result PacedSendQueue::Send(Priority priority, const uint8_t* data, std::size_t size,
                                          std::function<bool()> valid, std::function<void()> on_sent,
                                          std::optional<RtpProbePacing> probe, std::optional<RtpVideoFrame> frame,
                                          std::optional<RtpQueueTag> media_tag)
{
    const auto state = state_;
    const auto lane = static_cast<std::size_t>(priority);
    bool wake = false;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->closed) return Result::Closed;
        // Serialize admission with DiscardMedia so an old packet cannot arrive after cleanup.
        if (media_tag && (!media_tag->owner ||
            media_tag->generation != media_tag->owner->generation.load()))
        {
            ++state->rejected;
            return Result::Stale;
        }
        if (!data || !size || lane >= state->queues.size() || (lane == kProbeLane) != probe.has_value() ||
            (probe && (probe->cluster_id < 0 || !std::isfinite(probe->interval_ms) || probe->interval_ms <= 0)) ||
            size > kByteLimits[lane] - state->bytes[lane] ||
            state->packets[lane] >= kPacketLimits[lane])
        {
            ++state->rejected;
            return Result::Full;
        }
        // Check capacity before allocating packet storage.
        try
        {
            const auto trace = priority == Priority::Control ? media_latency::SendTrace{} : media_latency::CurrentSend();
            state->queues[lane].push_back({priority, {data, data + size}, std::move(valid),
                                          std::move(on_sent), state->clock(), trace, trace ? media_latency::NowNs() : 0,
                                          probe, frame, std::move(media_tag)});
        }
        catch (const std::bad_alloc&)
        {
            ++state->rejected;
            return Result::Full;
        }

        state->bytes[lane] += size;
        ++state->packets[lane];
        if (!state->scheduled)
        {
            state->scheduled = true;
            wake = true;
        }
    }
    if (wake && !Wake(state, 0)) return Result::Closed;
    return Result::Accepted;
}

size_t PacedSendQueue::DiscardMedia(const std::shared_ptr<const MediaQueueState>& owner, uint64_t new_generation)
{
    if (!owner) return 0;
    const auto state = state_;
    std::vector<Packet> removed;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->closed) return 0;
        const auto lane = static_cast<size_t>(Priority::Media);
        auto& queue = state->queues[lane];
        // If storage is unavailable, send-time validity still cancels the old generation.
        try { removed.reserve(queue.size()); }
        catch (const std::bad_alloc&) { return 0; }
        for (auto it = queue.begin(); it != queue.end();)
        {
            const auto& tag = it->media_tag;
            if (!tag || tag->owner != owner || tag->generation >= new_generation)
            {
                ++it;
                continue;
            }
            const auto size = it->bytes.size();
            removed.push_back(std::move(*it));
            state->bytes[lane] -= size;
            --state->packets[lane];
            it = queue.erase(it);
        }
    }
    // Destroy bytes and callback captures after releasing the queue lock. Do not complete them.
    return removed.size();
}

bool PacedSendQueue::Wake(const std::shared_ptr<State>& state, uint32_t delay_ms)
{
    const std::weak_ptr<State> weak = state;
    bool accepted = false;
    try
    {
        accepted = state->schedule && state->schedule(delay_ms, [weak] {
            if (const auto current = weak.lock()) Pump(current);
        });
    }
    catch (...) {}
    if (!accepted)
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->closed = true;
        state->Clear();
    }
    return accepted;
}

void PacedSendQueue::Pump(const std::shared_ptr<State>& state)
{
    const auto rate = state->rate ? state->rate() : 0;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->closed) return;
        const auto now = state->clock();
        const auto elapsed = now >= state->last_ms ? now - state->last_ms : 0;
    
        state->credit = std::min(kBurstBytes, state->credit + static_cast<double>(elapsed) * state->previous_rate / 8000.0);
        state->last_ms = now;
        state->previous_rate = rate;
    }
    unsigned controls = 0;

    /* 优先级取包 */
    for (unsigned batch = 0; batch < 16; ++batch)
    {
        std::optional<Packet> packet;
        std::size_t lane;  /* 哪条发送队列发包 */
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            if (state->closed) return;
            if (controls < 4 && !state->queues[0].empty()) 
            { 
                lane = 0; 
                ++controls; 
            }
            else if (rate && state->credit >= 0 && !state->queues[1].empty()) lane = 1;
            else if (rate && state->credit >= 0 && !state->queues[2].empty()) lane = 2;
            else if (rate && state->credit >= 0 && !state->queues[kProbeLane].empty() && state->ProbeWaitMs() == 0)
                lane = kProbeLane;
            else break;
            packet.emplace(std::move(state->queues[lane].front()));
            state->queues[lane].pop_front();
        }
        const auto size = packet->bytes.size();
        bool failed = false;
        try
        {
            const auto& tag = packet->media_tag;
            const bool current = !tag || (tag->owner && tag->generation == tag->owner->generation.load());
            if (current && (!packet->valid || packet->valid()))
            {
                if(lane)
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    state->credit -= static_cast<double>(size);
                    if (packet->probe)
                    {
                        const auto now_ms = static_cast<double>(state->clock());
                        // Carry fractional milliseconds across on-time sends. After a late
                        // wakeup, resume from the current time without a catch-up burst.
                        const auto base_ms = state->probe_cluster_id == packet->probe->cluster_id ?
                            std::max(now_ms, state->next_probe_send_ms) : now_ms;
                        state->probe_cluster_id = packet->probe->cluster_id;
                        state->next_probe_send_ms = base_ms + std::max(1.0, packet->probe->interval_ms);
                    }
                }
                if (packet->trace)
                    media_latency::Observe(packet->priority == Priority::Audio ? media_latency::Stage::AudioPacerQueue :
                        media_latency::Stage::VideoPacerQueue, packet->queued_ns, media_latency::NowNs());
                media_latency::SendScope scope(packet->trace);
                state->consume(std::move(*packet));
            }
        }
        catch (...) { failed = true; }
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->bytes[lane] -= size;
            --state->packets[lane];
            if (failed) { state->closed = true; state->Clear(); return; }
        }
    }
    uint32_t delay = 1;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->closed || state->Empty()) 
        { 
            state->scheduled = false; 
            return; 
        }
        if (state->queues[0].empty() && state->credit < 0 && rate)
            delay = static_cast<uint32_t>(std::clamp(std::ceil(-state->credit * 8000.0 / rate), 1.0, 5.0));
        else if (!rate && state->queues[0].empty()) delay = 5;
        else if (state->queues[0].empty() && state->queues[1].empty() && state->queues[2].empty())
            delay = static_cast<uint32_t>(std::clamp(state->ProbeWaitMs(), 1.0, 5.0));
    }
    Wake(state, delay);
}

void PacedSendQueue::Reset()
{
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->Clear();
}

void PacedSendQueue::Close()
{
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->closed = true;
    state_->Clear();
}

PacedSendQueue::Stats PacedSendQueue::GetStats() const
{
    Stats result;
    // 与 Pump 一样，在队列锁外读取外部速率回调，避免锁顺序反转。
    result.pacing_bitrate_bps = state_->rate ? state_->rate() : 0;
    std::lock_guard<std::mutex> lock(state_->mutex);
    result.rejected_packets = state_->rejected;
    const auto now = state_->clock();
    for (std::size_t lane = 0; lane < state_->queues.size(); ++lane)
    {
        result.queued_bytes += state_->bytes[lane];
        result.queued_packets += state_->packets[lane];
        // 只统计仍在音频/媒体队列里等待的包，不含 RTCP 或已出队的包。
        if (lane != static_cast<std::size_t>(Priority::Control))
            for (const auto& packet : state_->queues[lane])
                result.queued_rtp_bytes += packet.bytes.size();
        if (!state_->queues[lane].empty() && now >= state_->queues[lane].front().queued_ms)
            result.oldest_wait_ms = std::max(result.oldest_wait_ms, now - state_->queues[lane].front().queued_ms);
    }
    if (result.queued_rtp_bytes == 0)
        result.estimated_drain_ms = 0;
    else if (result.pacing_bitrate_bps != 0)
    {
        const uint64_t bits_ms = static_cast<uint64_t>(result.queued_rtp_bytes) * 8000;
        result.estimated_drain_ms = (bits_ms + result.pacing_bitrate_bps - 1) / result.pacing_bitrate_bps;
    }
    return result;
}
}
