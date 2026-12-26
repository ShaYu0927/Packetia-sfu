#include "DownlinkTrackManager.h"
#include "MediaStreamRegistry.h"
#include "SfuEndpoint.h"
#include "WebRtcMediaTransport.h"

#include <algorithm>
#include <cassert>
#include <chrono>

namespace media::endpoint
{
namespace
{
uint64_t NowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool IsPadding(const uint8_t* data, size_t size)
{
    if (!data || size < 13 || (data[0] & 0xe0) != 0xa0) return false;
    size_t header = 12 + (data[0] & 15) * 4;
    if (header > size) return false;
    if (data[0] & 0x10)
    {
        if (header + 4 > size) return false;
        header += 4 + ((size_t(data[header + 2]) << 8) | data[header + 3]) * 4;
    }
    return header < size && data[size - 1] && size - header == data[size - 1];
}

class ConsumerTransport final : public IMediaTransport
{
public:
    ConsumerTransport(std::shared_ptr<IMediaTransport> transport, const std::shared_ptr<Subscription>& route)
        : transport_(std::move(transport)), route_(route) {}
    uint64_t Id() const noexcept override { return transport_->Id(); }
    MediaTransportProtocol Protocol() const noexcept override { return transport_->Protocol(); }
    MediaTransportState State() const noexcept override
    {
        const auto route = route_.lock();
        return !route || route->Closed() ? MediaTransportState::Closed : transport_->State();
    }
    SendResult Send(MediaPacketType type, const uint8_t* data, size_t size, bool retransmit) override
    {
        const auto route = route_.lock();
        if (!route || route->Closed()) return SendResult::Closed;
        if (!route->CanDeliver()) return SendResult::NotWritable;
        if (type == MediaPacketType::Rtp && !route->CanSendMedia() &&
            !(route->probe_cluster_id.load() >= 0 && !retransmit && IsPadding(data, size)))
            return SendResult::NotWritable;
        const bool padding = type == MediaPacketType::Rtp && !retransmit && IsPadding(data, size);
        return transport_->SendWithValidity(type, data, size, retransmit,
            Validity(type, padding), {}, {},
            type == MediaPacketType::Rtp ? MediaTag(*route, padding) : std::nullopt);
    }
    SendResult SendRtpWithCompletion(const uint8_t* data, size_t size, bool retransmit, std::function<void()> on_sent) override
    {
        const auto route = route_.lock();
        if (!route || route->Closed()) return SendResult::Closed;
        if (!route->CanDeliver()) return SendResult::NotWritable;
        const bool padding = !retransmit && IsPadding(data, size);
        if (!route->CanSendMedia() && !(route->probe_cluster_id.load() >= 0 && padding))
            return SendResult::NotWritable;

        std::optional<RtpVideoFrame> frame;
        if (!retransmit && !padding && route->codec == CodecId::H264 && Protocol() == MediaTransportProtocol::WebRtc)
        {
            RtpHeader header;
            if (header.InputFromBuffer(data, size))
                frame = RtpVideoFrame{header.getSSRC(), header.getTimestamp(), header.getMarker()};
        }
        return transport_->SendWithValidity(
            MediaPacketType::Rtp,
            data,
            size,
            retransmit,
            Validity(MediaPacketType::Rtp, padding),
            std::move(on_sent),
            frame,
            MediaTag(*route, padding));
    }
    SendResult SendProbeRtp(const uint8_t* data, size_t size, RtpProbePacing probe,
                            std::function<bool()> valid, std::function<void()> on_sent) override
    {
        const auto route = route_.lock();
        if (!route || route->Closed()) return SendResult::Closed;
        if (!route->CanDeliver() || probe.cluster_id < 0 || route->probe_cluster_id.load() != probe.cluster_id)
            return SendResult::NotWritable;
        return transport_->SendProbeRtp(data, size, probe,
            Validity(MediaPacketType::Rtp, true, probe.cluster_id, std::move(valid)), std::move(on_sent));
    }
    void SetPacketSink(std::weak_ptr<IMediaPacketSink>) override {}
    void Close() override
    {
        if (const auto route = route_.lock())
            route->Close();
    }
    std::shared_ptr<media::SendSideController> GetSendSideController() override
    {
        return transport_->GetSendSideController();
    }

    size_t DiscardQueuedMedia(const std::shared_ptr<const MediaQueueState>& owner, uint64_t new_generation) override
    {
        return transport_->DiscardQueuedMedia(owner, new_generation);
    }
private:
    std::function<bool()> Validity(MediaPacketType type, bool padding, int probe_cluster_id = -1,
                                   std::function<bool()> valid = {}) const
    {
        const auto route = route_.lock();
        const int cluster = probe_cluster_id >= 0 ? probe_cluster_id :
            padding && route ? route->probe_cluster_id.load() : -1;
        const auto generation = route ? route->media_queue->generation.load() : 0;
        const auto probe_state = route ? route->bandwidth_state.load() : DownlinkBandwidthState::Paused;
        const std::weak_ptr<SendSideController> controller = transport_->GetSendSideController();
        return [weak = route_, controller, type, cluster, generation, probe_state, valid = std::move(valid)] {
            const auto route = weak.lock();
            if (!route || !route->CanDeliver() || (valid && !valid())) return false;
            if (cluster >= 0)
            {
                const auto current = controller.lock();
                return route->probe_cluster_id.load() == cluster &&
                    route->media_queue->generation.load() == generation &&
                    route->bandwidth_state.load() == probe_state && current &&
                    current->IsProbeActive(cluster, NowMs());
            }
            return type != MediaPacketType::Rtp ||
                (route->media_queue->generation.load() == generation && route->CanSendMedia());
        };
    }

    std::optional<RtpQueueTag> MediaTag(const Subscription& route, bool padding) const
    {
        if (route.audio || padding)
            return std::nullopt;

        return RtpQueueTag{
            route.media_queue,
            route.media_queue->generation.load()
        };
    }
    const std::shared_ptr<IMediaTransport> transport_;
    const std::weak_ptr<Subscription> route_;
};

}

DownlinkTrackManager::~DownlinkTrackManager() { Clear(); }

void DownlinkTrackManager::SetDispatcher(rtsp::RtcpDispatcher* dispatcher)
{
    assert(subscriptions_.empty() || dispatcher_ == dispatcher);
    dispatcher_ = dispatcher;
}

std::string DownlinkTrackManager::RequestedRid(const std::string& id) const
{
    const auto it = parameters_.find(id);
    return it == parameters_.end() ? std::string{} : it->second.rid;
}

bool DownlinkTrackManager::Configure(const std::string& id, const rtsp::RtpSenderTrackConfig& config,
    std::shared_ptr<IMediaTransport> transport, CodecId codec, std::string rid)
{
    Prune();
    if (id.empty() || !transport || codec == CodecId::Unknown || !config.local_ssrc ||
        config.payload_type > 127 || config.sample_rate <= 0 || subscriptions_.count(id)) return false;
    if (config.transport_cc_extension_id > 14 || config.mid_extension_id > 14 ||
        (config.mid_extension_id && (config.mid.empty() || config.mid.size() > 16 ||
                                    config.mid_extension_id == config.transport_cc_extension_id)) ||
        (!config.mid_extension_id && !config.mid.empty())) return false;
    for (const auto& entry : parameters_)
        if (entry.first != id && entry.second.config.local_ssrc == config.local_ssrc) return false;

    if(config.rtx_enabled)
    {
         if (config.rtx_ssrc == 0 || config.rtx_ssrc == config.local_ssrc)
         {
            return false;
         }

         if(config.rtx_payload_type > 127 || config.rtx_payload_type == config.payload_type)
         {
            return false;
         }
    }
    parameters_[id] = {std::move(rid), config, std::move(transport), codec};
    parameters_[id].config.rewrite_payload_type = true;
    parameters_[id].config.rewrite_header_extensions = true;
    return true;
}

bool DownlinkTrackManager::Subscribe(const std::string& id, const ::TrackInfo& source_info, MediaTrackRef ref, const std::shared_ptr<Subscription>& route, Callbacks callbacks)
{
    Prune();
    const auto params = parameters_.find(id);
    if (!dispatcher_ || !route || route->Closed() || subscriptions_.count(id) || params == parameters_.end() ||
        params->second.codec != source_info.codec_id ||
        params->second.config.sample_rate != static_cast<int>(source_info.clock_rate)) return false;
    const auto source = route->source.lock();
    const auto destination = route->destination.lock();
    const auto transport = params->second.transport.lock();
    if (!source || !destination || !transport || transport->IsClosed()) return false;
    const auto transport_id = transport->Id();
    const auto controller = transport->GetSendSideController();
    auto group = transports_.find(transport_id);
    if (group != transports_.end() && group->second.controller != controller) return false;
    if (route->SelectedRid().empty() && source_info.ssrc) route->source_ssrc = source_info.ssrc;
    try
    {
        if (ref.Valid())
        {
            auto& registry = MediaStreamRegistry::Instance();
            const auto registered = registry.FindTrack(ref);
            if (!registered || registered->endpoint_id != source->Id() ||
                ref.track_id != static_cast<TrackId>(source_info.track_index)) return false;
            route->consumer = registry.AttachConsumer(ref,
                "rtp:" + std::to_string(destination->Id()) + ":" + id, std::move(callbacks.source_closed));
            if (!route->consumer || route->consumer->Closed()) return false;
        }
        route->transport_id = transport_id;
        route->codec = source_info.codec_id;
        route->audio = source_info.codec_id != CodecId::H264 && source_info.codec_id != CodecId::H265;
        route->send_transport = std::make_shared<ConsumerTransport>(transport, route);
        auto config = params->second.config;
        config.sample_video_frames = route->codec == CodecId::H264 && transport->Protocol() == MediaTransportProtocol::WebRtc;
        route->sender = std::make_shared<rtsp::RtpSenderTrack>(config, route->send_transport);
        route->sender->SetKeyFrameRequestCallback(std::move(callbacks.request_keyframe));
        route->sender->SetRetransmitScheduler(std::move(callbacks.schedule_retransmit));
        subscriptions_.emplace(id, route);
        dispatcher_->AddSenderTrack(route->sender->GetSsrc(), route->sender);
        if (group == transports_.end())
        {
            group = transports_.try_emplace(transport_id).first;
            group->second.controller = controller;
            group->second.transport = transport;
            group->second.transport_id = transport_id;
            if (controller && schedule_) group->second.observer = controller->AddBudgetObserver(schedule_);
        }
        group->second.subscription_ids.push_back(id);
    }
    catch (...)
    {
        if (!Unsubscribe(id)) route->Close();
        throw;
    }
    if (QosTraceEnabled())
    {
        WriteQosEvent("qos_subscription", {{"transport_id", transport_id}, {"subscription_id", id},
            {"source_track_id", route->source_track_id}, {"sender_ssrc", route->sender->GetSsrc()},
            {"source_endpoint_id", source->Id()}, {"destination_endpoint_id", destination->Id()},
            {"kind", route->audio ? "audio" : "video"}, {"twcc_extension_id", params->second.config.transport_cc_extension_id}, {"monotonic_ms", NowMs()}});
    }
    return true;
}

bool DownlinkTrackManager::Unsubscribe(const std::string& id)
{
    const auto it = subscriptions_.find(id);
    if (it == subscriptions_.end()) return false;
    const auto transport_id = it->second->transport_id;
    it->second->Close();
    if (dispatcher_) dispatcher_->RemoveSenderTrack(it->second->sender->GetSsrc());
    // Clear() can pass the map key itself as id. Keep the key alive for cleanup.
    const auto subscription = subscriptions_.extract(it);
    const auto& subscription_id = subscription.key();
    const auto group = transports_.find(transport_id);
    if (group != transports_.end())
    {
        auto& ids = group->second.subscription_ids;
        ids.erase(std::remove(ids.begin(), ids.end(), subscription_id), ids.end());
        if (group->second.probe_track == subscription_id)
            FinishProbe(group->second, NowMs(), ProbeEventType::Aborted);
        group->second.allocator.Remove(subscription_id);
        if (ids.empty())
        {
            if (group->second.controller) group->second.controller->RemoveBudgetObserver(group->second.observer);
            transports_.erase(group);
        }
    }
    if (schedule_) schedule_();
    return true;
}

void DownlinkTrackManager::Prune()
{
    for (auto it = subscriptions_.begin(); it != subscriptions_.end();)
    {
        if (it->second->Closed() || it->second->source.expired())
        {
            const auto id = it++->first;
            Unsubscribe(id);
        }
        else ++it;
    }
    // 保留仍有连接的协商参数以支持重新订阅；过期连接不再占用 SSRC。
    for (auto it = parameters_.begin(); it != parameters_.end();)
    {
        if (it->second.transport.expired()) it = parameters_.erase(it);
        else ++it;
    }
}

void DownlinkTrackManager::Clear()
{
    while (!subscriptions_.empty()) Unsubscribe(subscriptions_.begin()->first);
    parameters_.clear();
    next_tick_ms_ = 0;
}

size_t DownlinkTrackManager::Count() const
{
    return std::count_if(subscriptions_.begin(), subscriptions_.end(),
        [](const auto& entry) { return !entry.second->Closed(); });
}

void DownlinkTrackManager::Deliver(const std::shared_ptr<Subscription>& route, common::BufferView packet,
    const std::string& rid, std::optional<uint64_t> generation)
{
    const auto now_ms = NowMs();
    if (route && generation && route->media_queue->generation.load() != *generation) return;
    if (route && !route->layers.empty() && route->SelectedRid() != rid) return;
    if (route && route->CanDeliver() && !packet.Empty() &&
        route->bandwidth_state.load() == DownlinkBandwidthState::Paused)
    {
        // Include this packet before Tick can release the cache. A sequence gap
        // here must invalidate the cache before switching back to live video.
        route->recovery.Push(route->codec, packet.Data(), packet.Size(), now_ms, true);
        Tick(now_ms);
        return;
    }
    Tick(now_ms);
    if (!route || !route->CanDeliver() || packet.Empty()) return;
    if (generation && route->media_queue->generation.load() != *generation) return;
    // Tick can change the selected RID after the publisher queued this packet.
    if (!route->layers.empty() && route->SelectedRid() != rid) return;
    const auto state = route->bandwidth_state.load();
    if (state != DownlinkBandwidthState::Forwarding)
    {
        const auto recovery = route->recovery.Push(route->codec, packet.Data(), packet.Size(), now_ms,
            state == DownlinkBandwidthState::Paused);
        if (!recovery.empty()) SendRecoveredVideo(*route, recovery, "complete_keyframe", now_ms);
        return;
    }
    media_latency::Count(media_latency::Counter::SenderAttempts);
    if (!route->sender->InputRtpPacket(packet.Data(), packet.Size()))
        media_latency::Count(media_latency::Counter::SenderRejected);
}

void DownlinkTrackManager::SendRecoveredVideo(Subscription& route, const rtsp::VideoResumeBuffer::Frame& packets,
                                               const char* reason, uint64_t now_ms) const
{
    route.sender->BeginDiscontinuity();
    route.bandwidth_state.store(DownlinkBandwidthState::Forwarding);
    media_latency::PacketScope recovery_scope({});
    const bool trace = QosTraceEnabled();
    size_t accepted = 0;
    for (const auto& packet : packets)
    {
        if (!route.sender->InputRtpPacket(packet.data(), packet.size(), trace && accepted == 0)) break;
        ++accepted;
    }
    const bool complete = accepted == packets.size();
    if (trace) try
    {
        const auto started = route.keyframe_wait_started_ms;
        WriteQosEvent("qos_video_recovery", {{"transport_id", route.transport_id}, {"monotonic_ms", now_ms},
            {"source_track_id", route.source_track_id}, {"sender_ssrc", route.sender->GetSsrc()},
            {"selected_rid", route.SelectedRid()}, {"media_generation", route.media_queue->generation.load()},
            {"keyframe_source", reason}, {"outcome", complete ? "queued" : "enqueue_rejected"},
            {"keyframe_packets", packets.size()}, {"accepted_packets", accepted},
            {"keyframe_wait_ms", started && now_ms >= *started
                ? std::optional<uint64_t>(now_ms - *started) : std::nullopt}});
    }
    catch (...) {}
    if (!complete)
    {
        route.bandwidth_state.store(DownlinkBandwidthState::WaitingKeyFrame);
        TraceState(route, DownlinkBandwidthState::Forwarding, "recovery_send_rejected", now_ms);
        route.sender->BeginDiscontinuity();
        route.next_keyframe_request_ms = 0;
        return;
    }
    route.keyframe_wait_started_ms.reset();
    TraceState(route, DownlinkBandwidthState::WaitingKeyFrame, reason, now_ms);
}

void DownlinkTrackManager::ApplyVideoAllocation(Subscription& route, const DownlinkAllocation& allocation,
                                                bool network_available, uint64_t now_ms) const
{
    const auto state = route.bandwidth_state.load();
    const bool allowed = !route.bandwidth_policy.enabled || allocation.allowed;
    const auto previous_layer = route.selected_layer.load();
    if (allowed && !route.layers.empty() && allocation.layer != previous_layer)
    {
        const auto generation = route.media_queue->generation.fetch_add(1) + 1;
        route.bandwidth_state.store(DownlinkBandwidthState::WaitingKeyFrame);
        const auto discarded = route.send_transport->DiscardQueuedMedia(route.media_queue, generation);
        route.selected_layer.store(allocation.layer);
        route.keyframe_wait_started_ms = now_ms;
        if (QosTraceEnabled()) try
        {
            WriteQosEvent("qos_layer_switch", {{"transport_id", route.transport_id}, {"monotonic_ms", now_ms},
                {"source_track_id", route.source_track_id}, {"sender_ssrc", route.sender->GetSsrc()},
                {"from_rid", route.layers[previous_layer].rid}, {"to_rid", route.SelectedRid()},
                {"media_generation", generation}, {"pacer_discarded_packets", discarded}});
        }
        catch (...) {}
        route.sender->BeginDiscontinuity(true);
        route.recovery.Reset();
        route.next_keyframe_request_ms = 0;
        TraceState(route, state, "layer_changed", now_ms);
    }
    else if (!allowed && state != DownlinkBandwidthState::Paused)
    {
        route.bandwidth_state.store(DownlinkBandwidthState::Paused);
        route.keyframe_wait_started_ms.reset();
        route.sender->BeginDiscontinuity();
        route.recovery.Reset();
        TraceState(route, state, "allocation_denied", now_ms);
    }
    else if (allowed && state == DownlinkBandwidthState::Paused)
    {
        route.bandwidth_state.store(DownlinkBandwidthState::WaitingKeyFrame);

        const auto generation = route.media_queue->generation.fetch_add(1) + 1;
        const auto discarded = route.send_transport->DiscardQueuedMedia(route.media_queue, generation);
        route.sender->BeginDiscontinuity();

        route.recovery.Restart();
        route.keyframe_wait_started_ms = now_ms;
        route.next_keyframe_request_ms = 0;
        const char* reason = allocation.resumed_after_probe ? "allocation_allowed_after_probe" : "allocation_allowed";
        TraceState(route, state, reason, now_ms, discarded);
        const auto cached = route.recovery.TakeCached(now_ms);
        if (!cached.empty() && route.CanDeliver() && network_available)
            SendRecoveredVideo(route, cached, "cached_keyframe", now_ms);
    }
    if (route.bandwidth_state.load() == DownlinkBandwidthState::WaitingKeyFrame &&
        route.CanDeliver() && network_available && now_ms >= route.next_keyframe_request_ms)
    {
        route.next_keyframe_request_ms = now_ms + 1000;
        route.sender->OnRtcpPli();
    }
}

void DownlinkTrackManager::TraceState(const Subscription& route, DownlinkBandwidthState before,
                                      const char* reason, uint64_t now_ms,
                                      std::optional<size_t> pacer_discarded_packets) const
{
    if (!QosTraceEnabled()) return;
    const auto after = route.bandwidth_state.load();
    if (after == before) return;
    const auto name = [](DownlinkBandwidthState state) {
        switch (state)
        {
            case DownlinkBandwidthState::Forwarding: return "forwarding";
            case DownlinkBandwidthState::Paused: return "paused";
            case DownlinkBandwidthState::WaitingKeyFrame: return "waiting_keyframe";
        }
        return "unknown";
    };
    const auto controller = route.send_transport ? route.send_transport->GetSendSideController() : nullptr;
    WriteQosEvent("qos_track_state", {{"transport_id", route.transport_id}, {"monotonic_ms", now_ms},
        {"path_epoch", controller ? std::optional<uint64_t>(controller->PathEpoch()) : std::nullopt},
        {"source_track_id", route.source_track_id}, {"sender_ssrc", route.sender->GetSsrc()},
        {"from", name(before)}, {"to", name(after)}, {"reason", reason},
        {"selected_rid", route.SelectedRid()}, {"required_bps", RequiredBitrate(route)},
        {"media_generation", route.media_queue->generation.load()}, {"pacer_discarded_packets", pacer_discarded_packets}});
}

uint32_t DownlinkTrackManager::RequiredBitrate(const Subscription& route) const
{
    const auto& estimator = route.layers.empty() ? route.source_bitrate : route.layers[route.selected_layer.load()].bitrate;
    const auto measured = estimator ? estimator->Bitrate() : 0;
    return measured ? measured : route.bandwidth_policy.bitrate_hint_bps ?
        route.bandwidth_policy.bitrate_hint_bps : route.audio ? 32000 : 500000;
}

bool DownlinkTrackManager::SetAudioMuted(const std::string& id, bool muted, bool& changed)
{
    changed = false;
    const auto it = subscriptions_.find(id);
    if (it == subscriptions_.end() || it->second->Closed() || !it->second->audio || !it->second->consumer)
        return false;
    const auto& consumer = it->second->consumer;
    const bool previous = consumer->Paused();
    if (!MediaStreamRegistry::Instance().SetConsumerPaused(consumer->Id(), muted)) return false;
    changed = previous != muted;
    return true;
}

bool DownlinkTrackManager::SetPolicy(const std::string& id, const DownlinkSubscriptionPolicy& policy)
{
    const auto it = subscriptions_.find(id);
    if (it == subscriptions_.end() || it->second->Closed()) return false;
    it->second->bandwidth_policy = policy;
    Tick(NowMs(), true);
    return true;
}

std::optional<DownlinkBandwidthStatus> DownlinkTrackManager::GetStatus(const std::string& id) const
{
    const auto it = subscriptions_.find(id);
    if (it == subscriptions_.end() || it->second->Closed()) return std::nullopt;
    return DownlinkBandwidthStatus{it->second->bandwidth_state.load(),
        it->second->bandwidth_policy, RequiredBitrate(*it->second), it->second->SelectedRid()};
}

void DownlinkTrackManager::Tick(uint64_t now_ms, bool force)
{
    if (!force && now_ms < next_tick_ms_) return;
    next_tick_ms_ = now_ms + 20;
    for (const auto& entry : subscriptions_)
        if (!entry.second->Closed()) entry.second->sender->Tick(now_ms);

    struct TransportBudget
    {
        uint64_t transport_id;
        std::shared_ptr<SendSideController> controller;
        DownlinkBandwidthBudget budget;
    };
    std::vector<TransportBudget> budgets;
    budgets.reserve(transports_.size());
    for (const auto& entry : transports_)
        if (entry.second.controller) budgets.push_back({entry.first, entry.second.controller, {}});

    bool refresh_budgets = false;
    for (auto& entry : budgets)
    {
        const auto budget = entry.controller->ProcessIntervalAndGetBudget(now_ms);
        if (budget)
            entry.budget = *budget;
        else
            refresh_budgets = true;
    }

    if (refresh_budgets)
    {
        budgets.clear();
        for (const auto& entry : transports_)
            if (const auto& controller = entry.second.controller)
                budgets.push_back({entry.first, controller, controller->GetBandwidthBudget()});
    }

    for (const auto& entry : budgets)
    {
        const auto transport = transports_.find(entry.transport_id);
        if (transport == transports_.end() || transport->second.controller != entry.controller) continue;
        auto& group = transport->second;
        const auto& budget = entry.budget;
        std::vector<DownlinkDemand> demands;
        demands.reserve(group.subscription_ids.size());
        for (const auto& id : group.subscription_ids)
        {
            const auto& route = subscriptions_.at(id);
            if (group.path_epoch && group.path_epoch != budget.path_epoch && !route->audio)
            {
                route->sender->BeginDiscontinuity();
                route->recovery.Reset();
                route->next_keyframe_request_ms = 0;
                const auto state = route->bandwidth_state.load();
                if (state != DownlinkBandwidthState::Paused) route->keyframe_wait_started_ms = now_ms;
                if (state == DownlinkBandwidthState::Forwarding)
                {
                    route->bandwidth_state.store(DownlinkBandwidthState::WaitingKeyFrame);
                    TraceState(*route, DownlinkBandwidthState::Forwarding, "path_changed", now_ms);
                }
            }
            // Policy-exempt tracks keep flowing, but still reserve their cost.
            demands.push_back({id, route->audio || !route->bandwidth_policy.enabled,
                route->CanDeliver(), route->bandwidth_policy.priority, RequiredBitrate(*route)});
            auto& demand = demands.back();
            demand.current_layer = route->selected_layer.load();
            for (const auto& layer : route->layers)
                demand.layer_bps.push_back(layer.bitrate->RecentBitrate(now_ms));
        }
        if (group.path_epoch != budget.path_epoch || group.probe_generation != budget.probe_generation)
        {
            FinishProbe(group, now_ms, ProbeEventType::Aborted);
            group.last_probe_ms.reset();
        }
        group.path_epoch = budget.path_epoch;
        group.probe_generation = budget.probe_generation;
        const auto allocations = group.allocator.Allocate(budget, demands, now_ms);
        const bool trace_sample = QosTraceEnabled() && group.trace.SampleDue(now_ms);
        for (const auto& allocation : allocations)
        {
            const auto& route = subscriptions_.at(allocation.id);
            if (!route->audio) ApplyVideoAllocation(*route, allocation, budget.network_available, now_ms);
            if (trace_sample)
            {
                WriteQosEvent("qos_allocation", {{"transport_id", entry.transport_id}, {"monotonic_ms", now_ms},
                    {"path_epoch", budget.path_epoch}, {"subscription_id", allocation.id},
                    {"source_track_id", route->source_track_id}, {"sender_ssrc", route->sender->GetSsrc()},
                    {"kind", route->audio ? "audio" : "video"}, {"eligible", route->CanDeliver()},
                    {"priority", route->bandwidth_policy.priority}, {"policy_enabled", route->bandwidth_policy.enabled},
                    {"selected_rid", route->SelectedRid()}, {"required_bps", RequiredBitrate(*route)}, {"allowed", allocation.allowed},
                    {"committed_bps", allocation.bandwidth_requested_bps}, {"delta_bps", allocation.bandwidth_delta_bps},
                    {"budget_estimate_valid", budget.estimate_valid}, {"budget_measured_at_ms", budget.measured_at_ms},
                    {"budget_target_bps", budget.target_bps}});
                // Record the same rate snapshot used by the allocator, including unselected layers.
                const auto demand = std::find_if(demands.begin(), demands.end(),
                    [&](const auto& item) { return item.id == allocation.id; });
                if (demand != demands.end())
                    for (size_t layer = 0; layer < demand->layer_bps.size(); ++layer)
                        WriteQosEvent("qos_layer_demand", {{"transport_id", entry.transport_id},
                            {"monotonic_ms", now_ms}, {"path_epoch", budget.path_epoch},
                            {"subscription_id", allocation.id}, {"sender_ssrc", route->sender->GetSsrc()},
                            {"layer", layer}, {"rid", route->layers[layer].rid},
                            {"selected_layer", allocation.layer}, {"rate_bps", demand->Rate(layer)},
                            {"live", demand->layer_bps[layer] != 0}, {"budget_target_bps", budget.target_bps}});
            }
        }
        // Probe for the cheapest live encoding of a paused track.
        for (auto& demand : demands)
        {
            if (demand.layer_bps.empty()) continue;
            const auto& route = subscriptions_.at(demand.id);
            demand.current_layer = route->selected_layer.load();
            demand.required_bps = RequiredBitrate(*route);
            if (route->bandwidth_state.load() == DownlinkBandwidthState::Paused)
                for (auto rate : demand.layer_bps)
                    if (rate) demand.required_bps = std::min(demand.required_bps, rate);
        }
        Probe(group, budget, demands, now_ms);
        if (QosTraceEnabled())
        {
            std::optional<transport::PacedSendQueue::Stats> queue;
            if (group.trace.SampleDue(now_ms))
                if (const auto adapter = std::dynamic_pointer_cast<transport::WebRtcMediaTransport>(group.transport.lock()))
                    queue = adapter->GetPacerStats();
            std::vector<FrameBandwidthSample> recovery_frames;
            const auto diagnostics = group.controller->GetQosDiagnostics(now_ms, recovery_frames);
            group.trace.Observe(entry.transport_id, diagnostics, queue ? &*queue : nullptr, recovery_frames);
        }
    }
}

void DownlinkTrackManager::Probe(TransportGroup& group, const DownlinkBandwidthBudget& budget,
    const std::vector<DownlinkDemand>& demands, uint64_t now_ms)
{
    if (!budget.network_available)
    {
        FinishProbe(group, now_ms, ProbeEventType::Aborted);
        return;
    }
    if (group.probe_started_ms)
    {
        const auto started_ms = *group.probe_started_ms;
        if (!ProbeTargetValid(group, now_ms) || now_ms < started_ms)
            FinishProbe(group, now_ms, ProbeEventType::Aborted);
        else if (now_ms - started_ms >= group.probe_plan->duration_ms)
            FinishProbe(group, now_ms, ProbeEventType::Finished);
        else if (!group.controller->IsProbeActive(group.probe_plan->cluster_id, now_ms))
            FinishProbe(group, now_ms, ProbeEventType::Aborted);
    }
    if (!group.probe_started_ms && !TryStartProbe(group, budget, demands, now_ms)) 
        return;
    SendProbePadding(group, now_ms);
}

bool DownlinkTrackManager::TryStartProbe(TransportGroup& group, const DownlinkBandwidthBudget& budget, const std::vector<DownlinkDemand>& demands, uint64_t now_ms)
{
    struct Candidate
    {
        const DownlinkDemand* demand;
        ProbePurpose purpose;
        size_t from_layer;
        size_t to_layer;
        uint32_t target_bps;
        uint64_t required_budget_bps = 0;
    };
    std::optional<Candidate> candidate;
    uint64_t active_bps = 0;
    for (const auto& demand : demands)
    {
        const auto& route = subscriptions_.at(demand.id);
        if (demand.eligible && route->bandwidth_state.load() != DownlinkBandwidthState::Paused)
            active_bps += demand.required_bps;
    }
    for (const auto& demand : demands)
    {
        const auto& route = subscriptions_.at(demand.id);
        if (!demand.eligible || route->audio ||
            !route->bandwidth_policy.enabled || !parameters_.at(demand.id).config.transport_cc_extension_id) continue;
        const auto state = route->bandwidth_state.load();
        Candidate option{&demand, ProbePurpose::Resume, demand.current_layer, demand.current_layer, demand.required_bps};
        std::optional<uint64_t> required;
        if (state == DownlinkBandwidthState::Paused)
        {
            required = group.allocator.RequiredBudgetToResume(active_bps, demand.required_bps);
            for (size_t layer = 0; layer < demand.layer_bps.size(); ++layer)
                if (demand.layer_bps[layer] == demand.required_bps) { option.to_layer = layer; break; }
        }
        else if (state == DownlinkBandwidthState::Forwarding && budget.estimate_valid && budget.target_bps &&
                 demand.current_layer < demand.layer_bps.size() && demand.layer_bps[demand.current_layer])
        {
            option.purpose = ProbePurpose::Upgrade;
            // Replace this subscription's low layer; the two encodings do not flow together.
            const auto other_bps = active_bps - demand.required_bps;
            for (size_t layer = demand.current_layer + 1; layer < demand.layer_bps.size(); ++layer)
            {
                if (!demand.layer_bps[layer]) continue;
                const auto threshold = group.allocator.RequiredBudgetToResume(other_bps, demand.layer_bps[layer]);
                if (!threshold || *threshold > budget.max_bps) continue;
                // Let the allocator's stable wait finish when the next live layer already fits.
                if (budget.target_bps >= *threshold) break;
                option.to_layer = layer;
                option.target_bps = demand.layer_bps[layer];
                required = threshold;
                break;
            }
        }
        if (!required || *required > budget.max_bps) continue;
        option.required_budget_bps = *required;
        // Equal-priority paused video gets a chance before spending on higher resolution.
        if (!candidate || demand.priority > candidate->demand->priority ||
            (demand.priority == candidate->demand->priority &&
             (option.purpose < candidate->purpose ||
              (option.purpose == candidate->purpose && demand.id < candidate->demand->id))))
            candidate = option;
    }
    if (!candidate) return false;
    const auto& id = candidate->demand->id;
    const auto& route = subscriptions_.at(id);
    const auto required_budget_bps = candidate->required_budget_bps;
    const auto purpose = candidate->purpose == ProbePurpose::Upgrade ? "upgrade" : "resume";
    const auto decision = group.controller->GetProbeDecision({now_ms, budget.path_epoch, active_bps, candidate->target_bps, required_budget_bps});
    if (QosTraceEnabled() && (!group.last_probe_reason || *group.last_probe_reason != decision.reason))
    {
        WriteQosEvent("qos_probe_decision", {{"transport_id", route->transport_id},
            {"subscription_id", id}, {"monotonic_ms", now_ms}, {"path_epoch", budget.path_epoch},
            {"purpose", purpose}, {"from_layer", candidate->from_layer}, {"to_layer", candidate->to_layer},
            {"reason", ToString(decision.reason)}, {"active_bps", active_bps},
            {"candidate_bps", candidate->target_bps}, {"required_budget_bps", required_budget_bps},
            {"target_bps", budget.target_bps}, {"max_bps", budget.max_bps}});
        group.last_probe_reason = decision.reason;
    }
    ProbePlan plan;
    if (decision.handled)
    {
        if (!decision.plan) return false;
        plan = *decision.plan;
    }
    else
    {
        // Compatibility policy for injected controllers that leave planning unhandled.
        if (group.last_probe_ms && (now_ms < *group.last_probe_ms || now_ms - *group.last_probe_ms < 3000)) return false;
        const uint64_t ceiling = std::min<uint64_t>(budget.max_bps, budget.target_bps ?
            std::max<uint64_t>(uint64_t(budget.target_bps) * 3 / 2, uint64_t(budget.target_bps) + 64000) : budget.start_bps);
        const auto replaced_bps = candidate->purpose == ProbePurpose::Upgrade ? candidate->demand->required_bps : 0;
        const auto total = std::min<uint64_t>(ceiling, (active_bps - replaced_bps + candidate->target_bps) * 150 / 100);
        if (total <= active_bps) return false;
        plan = {static_cast<uint32_t>(total - active_bps), 500, 128 * 1024};
    }
    // Bound execution independently of the selected planning algorithm.
    if (!plan.bitrate_bps || !plan.duration_ms || plan.max_bytes < 300 || active_bps >= budget.max_bps) 
        return false;
    plan.bitrate_bps = static_cast<uint32_t>(std::min<uint64_t>(plan.bitrate_bps, budget.max_bps - active_bps));
    plan.duration_ms = std::min<uint32_t>(plan.duration_ms, 500);
    plan.max_bytes = std::min<uint64_t>(plan.max_bytes, 128 * 1024);
    plan.generation = budget.probe_generation;
    plan.pacing_bitrate_bps = static_cast<uint32_t>(active_bps + plan.bitrate_bps);
    group.probe_plan = group.controller->StartProbe(plan, now_ms, budget.path_epoch);
    if (!group.probe_plan) return false;
    group.probe_started_ms = group.last_probe_ms = now_ms;
    group.probe_track = id;
    group.probe_purpose = candidate->purpose;
    group.probe_from_layer = candidate->from_layer;
    group.probe_to_layer = candidate->to_layer;
    group.probe_media_generation = route->media_queue->generation.load();
    group.probe_bytes = 0;
    if (QosTraceEnabled())
        WriteQosEvent("qos_probe_started", {{"transport_id", route->transport_id},
            {"subscription_id", id}, {"monotonic_ms", now_ms}, {"path_epoch", budget.path_epoch},
            {"purpose", purpose}, {"from_layer", group.probe_from_layer}, {"to_layer", group.probe_to_layer},
            {"media_generation", group.probe_media_generation},
            {"cluster_id", group.probe_plan->cluster_id}, {"generation", group.probe_plan->generation},
            {"required_budget_bps", required_budget_bps}, {"active_bps", active_bps}, {"target_bps", budget.target_bps},
            {"padding_bps", group.probe_plan->bitrate_bps}, {"total_pacing_bps", group.probe_plan->pacing_bitrate_bps},
            {"duration_ms", group.probe_plan->duration_ms}, {"max_bytes", group.probe_plan->max_bytes},
            {"recovery_check", group.probe_plan->recovery_check}, {"recovery_followup", group.probe_plan->recovery_followup}});
    route->probe_cluster_id.store(group.probe_plan->cluster_id);
    return true;
}

bool DownlinkTrackManager::ProbeTargetValid(const TransportGroup& group, uint64_t now_ms) const
{
    const auto it = subscriptions_.find(group.probe_track);
    if (it == subscriptions_.end()) return false;
    const auto& route = it->second;
    if (!route->CanDeliver() || !route->bandwidth_policy.enabled ||
        route->media_queue->generation.load() != group.probe_media_generation) return false;
    if (group.probe_purpose == ProbePurpose::Resume)
        return route->bandwidth_state.load() == DownlinkBandwidthState::Paused;
    return route->bandwidth_state.load() == DownlinkBandwidthState::Forwarding &&
        route->selected_layer.load() == group.probe_from_layer &&
        group.probe_to_layer > group.probe_from_layer && group.probe_to_layer < route->layers.size() &&
        route->layers[group.probe_from_layer].bitrate->RecentBitrate(now_ms) != 0 &&
        route->layers[group.probe_to_layer].bitrate->RecentBitrate(now_ms) != 0;
}

void DownlinkTrackManager::SendProbePadding(TransportGroup& group, uint64_t now_ms)
{
    const auto it = subscriptions_.find(group.probe_track);
    if (!ProbeTargetValid(group, now_ms))
    { 
        FinishProbe(group, now_ms, ProbeEventType::Aborted); 
        return; 
    }
    const uint64_t elapsed = now_ms - *group.probe_started_ms + 20;
    const auto allowance = std::min<uint64_t>(group.probe_plan->max_bytes, uint64_t(group.probe_plan->bitrate_bps) * elapsed / 8000);
    const auto& route = it->second;
    constexpr uint64_t accounted_packet_bytes = 300;
    const double interval_ms = accounted_packet_bytes * 8000.0 / group.probe_plan->bitrate_bps;
    // Bound admission when the worker tick is delayed. The pacer spaces the packets.
    for (size_t sent = 0; sent < 16384 && group.probe_bytes + accounted_packet_bytes <= allowance; sent += accounted_packet_bytes)
    {
        if (!route->sender->SendPadding(240, group.probe_plan->cluster_id, interval_ms)) break;
        group.probe_bytes += accounted_packet_bytes; // Includes a conservative header/crypto allowance.
    }
}

void DownlinkTrackManager::FinishProbe(TransportGroup& group, uint64_t now_ms, ProbeEventType type)
{
    const auto route = subscriptions_.find(group.probe_track);
    if (route != subscriptions_.end()) route->second->probe_cluster_id.store(-1);
    if (group.probe_plan && QosTraceEnabled())
        WriteQosEvent("qos_probe_execution", {{"transport_id", group.transport_id},
            {"subscription_id", group.probe_track}, {"monotonic_ms", now_ms}, {"path_epoch", group.path_epoch},
            {"purpose", group.probe_purpose == ProbePurpose::Upgrade ? "upgrade" : "resume"},
            {"from_layer", group.probe_from_layer}, {"to_layer", group.probe_to_layer},
            {"media_generation", group.probe_media_generation},
            {"cluster_id", group.probe_plan->cluster_id}, {"generation", group.probe_plan->generation},
            {"execution", type == ProbeEventType::Finished ? "finished" : "aborted"},
            {"accounted_bytes", group.probe_bytes}});
    if (group.probe_plan)
        group.controller->OnProbeEvent({type, *group.probe_plan, group.path_epoch, now_ms, group.probe_bytes});
    group.probe_started_ms.reset();
    group.probe_plan.reset();
    group.probe_track.clear();
    group.probe_bytes = 0;
}
}
