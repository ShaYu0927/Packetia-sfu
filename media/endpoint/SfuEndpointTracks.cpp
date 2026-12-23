#include "SfuEndpoint.h"
#include "MediaStreamAffinity.h"
#include "SdpTrackBinding.h"
#include "Sdp.h"
#include "Simulcast.h"
#include "RtpTrackAdapter.h"
#include "RtpHeaderExtensions.h"

#include <algorithm>
#include <limits>

namespace media
{
namespace
{
bool HasLiveSubscribers(const endpoint::PublishedTrack& track)
{
    for (const auto& weak : track.subscribers)
        if (const auto route = weak.lock(); route && !route->Closed()) return true;
    return false;
}

bool HasRepairGroup(const sdp::SdpMedia& media)
{
    for (const auto& group : media.ssrcGroups)
        if (group.semantics == "FID" || group.semantics == "FEC" || group.semantics == "FEC-FR") return true;
    return false;
}

// Keep each RID's SSRC and rate estimator across compatible reoffers.
bool ConfigureLayers(endpoint::PublishedTrack& track, const sdp::SdpMedia& media)
{
    const auto ids = sdp::SimulcastRids(media, "recv");
    const auto extension = FindRtpExtensionId(media, sdp::kRidUri);
    if (media.HasAttribute("simulcast") && (ids.empty() || !extension || media.media != "video")) return false;
    const bool same = ids.size() == track.layers.size() &&
        std::equal(ids.begin(), ids.end(), track.layers.begin(),
            [](const auto& id, const auto& layer) { return id == layer.rid; });
    if (!same)
    {
        // Live senders cannot change their RTP sequence base during a reoffer.
        if (HasLiveSubscribers(track)) return false;
        track.layers.clear();
        for (const auto& id : ids) track.layers.emplace_back().rid = id;
    }
    track.rid_extension_id = ids.empty() ? 0 : extension;
    return true;
}

/**
 * 比较影响媒体解码的编码参数。
 * channels 至少按 1 处理，因此 0 和 1 在这里视为等价。
 * fmtp 使用字符串直接比较；本函数没有对其中参数做语义归一化。
 */
bool SameEncoding(const ::TrackInfo& a, const ::TrackInfo& b)
{
    return a.type == b.type && a.codec_id == b.codec_id && a.clock_rate == b.clock_rate &&
        std::max(1, a.channels) == std::max(1, b.channels) && a.fmtp == b.fmtp;
}

/**
 * 判断旧接收器的配置是否仍可复用。
 * 除了编码参数，还比较 PT 和 TWCC 扩展 ID；发生变化时需要重建接收状态。
 * 这里只比较列出的字段，SSRC 和 MID 的一致性由其他逻辑检查。
 */
bool SameReceiver(const ::TrackInfo& a, const ::TrackInfo& b)
{
    return SameEncoding(a, b) && a.payload_type == b.payload_type &&
        a.transport_cc_extension_id == b.transport_cc_extension_id;
}
}

/**
 * 使用已有轨道描述注册一条发布轨道。
 * id 是端点内的业务轨道标识，mid 是协商使用的媒体标识。
 * mid_extension_id 是 RTP 头扩展中 MID 对应的 ID，0 表示未配置。
 * 拒绝非法配置、重复轨道 ID、重复索引、重复 MID 和已占用的初始 SSRC。
 * 复制 TrackInfo 创建内部描述，避免直接共享调用方提供的描述对象。
 */
bool SfuEndpoint::AddPublishedTrack(const std::string& id, std::shared_ptr<RtpTrackDescription> description, std::string mid, uint8_t mid_extension_id)
{
    std::lock_guard<std::recursive_mutex> guard(runtime_mutex_);
    if (id.empty() || !description || GetState() == State::kStopped ||
        GetState() == State::kStopping || published_tracks_.count(id) || retired_track_ids_.count(id)) return false;
    const auto& info = description->getTrackInfo();
    if (info.track_index < 0 || info.clock_rate == 0 || info.payload_type > 127 ||
        (info.ssrc && ssrc_bindings_.count(info.ssrc))) return false;
    for (const auto& entry : published_tracks_) 
    {
        if (entry.second.description->getTrackIndex() == info.track_index || (!mid.empty() && entry.second.mid == mid)) 
            return false;
    }
    PublishedTrack track;
    track.description = std::make_shared<RtpTrackDescription>(info);
    track.mid = std::move(mid);
    track.mid_extension_id = mid_extension_id;
    published_tracks_.emplace(id, std::move(track));
    if (info.ssrc) 
    { 
        ssrc_bindings_.emplace(info.ssrc, id); 
        retired_ssrcs_.erase(info.ssrc); 
    }
    return true;
}

/**
 * 将输入 SSRC 关联到发布轨道。
 * 同一个 SSRC 重复绑定到同一轨道属于幂等成功；绑定到其他轨道则失败。
 * 成功绑定后清除该 SSRC 的退役标记。此函数本身没有检查 ssrc 是否为 0。
 */
bool SfuEndpoint::BindSsrc(const std::string& id, uint32_t ssrc)
{
    std::lock_guard<std::recursive_mutex> guard(runtime_mutex_);
    if (!published_tracks_.count(id) || GetState() == State::kStopped) return false;
    const auto result = ssrc_bindings_.emplace(ssrc, id);
    if (result.second || result.first->second == id) retired_ssrcs_.erase(ssrc);
    return result.second || result.first->second == id;
}

/**
 * 从 SDP 媒体项构建 TrackInfo，并注册该媒体项声明的 SSRC。
 * 当前实现拒绝列出的修复流分组；主接收路径不负责先将其解封装。
 * 本函数持锁后调用另一个带锁重载，因此使用的是可重入的 recursive_mutex。
 */
bool SfuEndpoint::AddPublishedTrack(const std::string& id, const sdp::SdpMedia& media, int track_index)
{
    std::lock_guard<std::recursive_mutex> guard(runtime_mutex_);
    ::TrackInfo info;
    if (HasRepairGroup(media) || !BuildRtpTrackInfo(media, track_index, info)) return false;
    for (const auto& ssrc : media.ssrcs)
        if (ssrc_bindings_.count(ssrc.ssrc)) return false;
    PublishedTrack layers;
    if (!ConfigureLayers(layers, media)) return false;
    if (!AddPublishedTrack(id, std::make_shared<RtpTrackDescription>(info), media.mid,
        FindRtpExtensionId(media, "urn:ietf:params:rtp-hdrext:sdes:mid"))) return false;
    auto& track = published_tracks_.at(id);
    track.layers = std::move(layers.layers);
    track.rid_extension_id = layers.rid_extension_id;
    for (const auto& ssrc : media.ssrcs) BindSsrc(id, ssrc.ssrc);
    return true;
}

namespace
{
struct TrackCandidate
{
    const sdp::SdpMedia& media;
    ::TrackInfo info;
    uint8_t mid_extension;
    std::vector<uint32_t> ssrcs;
};

/** @brief 在加锁前校验协商结果，确保 MID 和显式 SSRC 在本次发布中唯一。 */
bool BuildTrackCandidates(const std::vector<sdp::SdpMedia>& medias, std::vector<TrackCandidate>& candidates)
{
    std::unordered_set<std::string> mids;
    std::unordered_set<uint32_t> sources;
    candidates.reserve(medias.size());
    for (const auto& media : medias)
    {
        if (media.mid.empty() || !mids.insert(media.mid).second) return false;
        if (media.codecs.size() != 1 || HasRepairGroup(media)) return false;
        const auto& codec = media.codecs.front();
        if (codec.payloadType < 0 || codec.payloadType > 127 || codec.clockRate <= 0 || codec.channels < 0)
            return false;

        TrackCandidate candidate{media, {}, FindRtpExtensionId(media, "urn:ietf:params:rtp-hdrext:sdes:mid"), {}};
        if (!BuildRtpTrackInfo(media, 0, candidate.info)) return false;
        for (const auto& source : media.ssrcs)
        {
            if (!source.ssrc || !sources.insert(source.ssrc).second) return false;
            candidate.ssrcs.push_back(source.ssrc);
        }
        candidates.push_back(std::move(candidate));
    }
    return true;
}

bool ContainsSsrc(const std::vector<uint32_t>& sources, uint32_t ssrc)
{
    return std::find(sources.begin(), sources.end(), ssrc) != sources.end();
}
}

/** @brief 持锁准备一次发布变更。只有 Commit 会修改端点和现有订阅。 */
struct SfuEndpoint::PublishedTrackUpdate
{
    explicit PublishedTrackUpdate(SfuEndpoint& source)
        : endpoint(source), paused(source.paused_published_tracks_), retired(source.retired_ssrcs_) {}

    bool Prepare(std::vector<TrackCandidate>& candidates)
    {
        // 暂停的轨道仍占用原索引，恢复时要沿用它。
        int highest = -1;
        for (const auto& [id, track] : endpoint.published_tracks_)
            highest = std::max(highest, track.description->getTrackIndex());
        for (const auto& [id, saved] : paused)
            highest = std::max(highest, saved.track.description->getTrackIndex());
        if (highest == std::numeric_limits<int>::max()) return false;

        int nextIndex = highest + 1;
        for (auto& candidate : candidates)
            if (!StageTrack(candidate, nextIndex)) return false;

        PauseMissingTracks();
        for (const auto& [ssrc, id] : endpoint.ssrc_bindings_)
        {
            const bool removed = !bindings.count(ssrc);
            if (removed) retired.insert(ssrc);
            if (removed || reset.count(id)) removeReceivers.push_back(ssrc);
        }
        return true;
    }

    std::vector<std::shared_ptr<Subscription>> Commit()
    {
        for (const auto ssrc : removeReceivers) endpoint.RemoveMediaStreamOnOwner(ssrc);
        for (const auto& route : deactivate) route->Close();
        endpoint.published_tracks_.swap(tracks);
        endpoint.paused_published_tracks_.swap(paused);
        endpoint.ssrc_bindings_.swap(bindings);
        endpoint.retired_ssrcs_.swap(retired);
        return std::move(deactivate);
    }

private:
    struct TrackMatch
    {
        std::string id;
        const PublishedTrack* track;
        const PausedPublishedTrack* saved;
    };

    TrackMatch FindByMid(const std::string& mid) const
    {
        for (const auto& [id, track] : endpoint.published_tracks_)
            if (track.mid == mid || (track.mid.empty() && id == mid)) return {id, &track, nullptr};
        for (const auto& [id, saved] : paused)
            if (saved.track.mid == mid) return {id, &saved.track, &saved};
        return {mid, nullptr, nullptr};
    }

    std::vector<uint32_t> BoundSsrcs(const std::string& id) const
    {
        std::vector<uint32_t> sources;
        for (const auto& [ssrc, owner] : endpoint.ssrc_bindings_)
            if (owner == id) sources.push_back(ssrc);
        return sources;
    }

    bool StageTrack(TrackCandidate& candidate, int& nextIndex)
    {
        const auto match = FindByMid(candidate.media.mid);
        const auto& id = match.id;
        if (tracks.count(id)) return false;

        if (match.track)
        {
            const auto& old = match.track->description->getTrackInfo();
            candidate.info.track_index = old.track_index;
            if (!SameEncoding(old, candidate.info) && HasLiveSubscribers(*match.track)) return false;
            if (!SameReceiver(old, candidate.info)) reset.insert(id);
        }
        else
        {
            if (endpoint.published_tracks_.count(id) || paused.count(id) || endpoint.retired_track_ids_.count(id))
                return false;
            if (nextIndex == std::numeric_limits<int>::max()) return false;
            candidate.info.track_index = nextIndex++;
        }

        PublishedTrack track = match.track ? *match.track : PublishedTrack();
        track.description = std::make_shared<RtpTrackDescription>(candidate.info);
        track.mid = candidate.media.mid;
        track.mid_extension_id = candidate.mid_extension;
        if (!ConfigureLayers(track, candidate.media)) return false;
        if (candidate.ssrcs.empty())
            candidate.ssrcs = match.saved ? match.saved->ssrcs : BoundSsrcs(id);
        if (!BindSources(match, track, candidate.ssrcs)) return false;

        tracks.emplace(id, std::move(track));
        paused.erase(id);
        return true;
    }

    bool BindSources(const TrackMatch& match, PublishedTrack& track, const std::vector<uint32_t>& sources)
    {
        for (const auto ssrc : sources)
        {
            const auto old = endpoint.ssrc_bindings_.find(ssrc);
            if (old != endpoint.ssrc_bindings_.end() && old->second != match.id) return false;

            // 只有原轨道恢复时才允许重新使用它保留的退役 SSRC。
            if (endpoint.retired_ssrcs_.count(ssrc) && (!match.saved || !ContainsSsrc(match.saved->ssrcs, ssrc)))
                return false;
            for (const auto& [id, saved] : paused)
                if (id != match.id && ContainsSsrc(saved.ssrcs, ssrc)) return false;
            if (!bindings.emplace(ssrc, match.id).second) return false;
            retired.erase(ssrc);
        }

        // 重协商不能绕过订阅端的切层流程直接替换当前源。
        for (const auto& weak : track.subscribers)
        {
            const auto route = weak.lock();
            if (!route || route->Closed()) continue;
            const auto ssrc = route->layers.empty() ? route->source_ssrc :
                track.layers[route->selected_layer.load()].ssrc;
            if (ssrc && !ContainsSsrc(sources, *ssrc)) return false;
        }
        for (auto& layer : track.layers)
            if (layer.ssrc && !bindings.count(*layer.ssrc)) layer.ssrc.reset();
        return true;
    }

    void PauseMissingTracks()
    {
        for (const auto& [id, track] : endpoint.published_tracks_)
        {
            if (tracks.count(id)) continue;
            PausedPublishedTrack saved{track, BoundSsrcs(id)};
            saved.track.subscribers.clear();
            paused.insert_or_assign(id, std::move(saved));
            for (const auto& weak : track.subscribers)
                if (auto route = weak.lock(); route && !route->Closed()) deactivate.push_back(std::move(route));
        }
    }

    SfuEndpoint& endpoint;
    std::unordered_map<std::string, PublishedTrack> tracks;
    std::unordered_map<std::string, PausedPublishedTrack> paused;
    std::unordered_map<uint32_t, std::string> bindings;
    std::unordered_set<uint32_t> retired;
    std::unordered_set<std::string> reset;
    std::vector<uint32_t> removeReceivers;
    std::vector<std::shared_ptr<Subscription>> deactivate;
};

/** @brief 按 MID 更新发布轨道，整批校验通过后再替换现有绑定。 */
bool SfuEndpoint::ReplacePublishedTracks(const std::vector<sdp::SdpMedia>& medias)
{
    std::vector<TrackCandidate> candidates;
    if (!BuildTrackCandidates(medias, candidates)) return false;

    std::vector<std::shared_ptr<Subscription>> closed;
    {
        std::lock_guard<std::recursive_mutex> guard(runtime_mutex_);
        if (GetState() == State::kStopped || GetState() == State::kStopping) return false;

        PublishedTrackUpdate update(*this);
        if (!update.Prepare(candidates)) return false;
        closed = update.Commit();
    }

    for (const auto& route : closed)
    {
        try { ScheduleSubscriptionPrune(route->destination); }
        catch (const std::bad_alloc&) { /* 路由已关闭，目标端下次处理控制消息时仍会清理。 */ }
    }
    return true;
}

/** @brief 在目标端所属的媒体 Worker 上回收已关闭的订阅。 */
void SfuEndpoint::ScheduleSubscriptionPrune(std::weak_ptr<SfuEndpoint> target)
{
    if (const auto destination = target.lock())
        WorkerService::post_fn(POOL_MEDIA, destination->Id(), [target]
        {
            if (const auto endpoint = target.lock())
            {
                std::lock_guard<std::recursive_mutex> guard(endpoint->runtime_mutex_);
                endpoint->PruneSubscriptions();
            }
        });
}

/**
 * 查询一条当前发布轨道的 TrackInfo，复制到输出参数。
 * 只查询发布集合，不包含暂停保存的轨道；不存在时返回 false。
 */
bool SfuEndpoint::GetPublishedTrack(const std::string& id, ::TrackInfo& info) const
{
    std::lock_guard<std::recursive_mutex> guard(runtime_mutex_);
    const auto it = published_tracks_.find(id);
    if (it == published_tracks_.end()) return false;
    info = it->second.description->getTrackInfo();
    return true;
}

/**
 * 返回当前发布集合的大小，不包含暂停集合。
 */
size_t SfuEndpoint::PublishedTrackCount() const
{
    std::lock_guard<std::recursive_mutex> guard(runtime_mutex_);
    return published_tracks_.size();
}

/**
 * 返回下行管理器中尚未关闭的订阅数。
 * 此函数不会清理路由，也没有额外检查发布端弱引用是否已经失效。
 */
size_t SfuEndpoint::SubscriptionCount() const
{
    std::lock_guard<std::recursive_mutex> guard(runtime_mutex_);
    return downlinks_.Count();
}

/**
 * 移除指定发布轨道及其 SSRC 绑定、接收状态，并停用相关订阅。
 * retire_identity 为 true 时，将删除的轨道 ID 和 SSRC 标记为退役，限制后续复用。
 * 与 ReplacePublishedTracks 的暂停流程不同，这里不会创建暂停快照。
 * 源端先停用路由，再投递任务让各目标端回收自己的订阅发送器。
 */
bool SfuEndpoint::RemovePublishedTrack(const std::string& id, bool retire_identity)
{
    std::lock_guard<std::recursive_mutex> guard(runtime_mutex_);
    const auto it = published_tracks_.find(id);
    if (it == published_tracks_.end()) return false;
    for (const auto& weak : it->second.subscribers) 
    {
        if (auto route = weak.lock()) 
        {
            route->Close();
            ScheduleSubscriptionPrune(route->destination);
        }
    }
    // 一条轨道可能绑定多个 SSRC，必须遍历并清理全部对应的接收状态。
    for (auto binding = ssrc_bindings_.begin(); binding != ssrc_bindings_.end();) {
        if (binding->second == id) 
        {
            RemoveMediaStreamOnOwner(binding->first);
            if (retire_identity) retired_ssrcs_.insert(binding->first);
            binding = ssrc_bindings_.erase(binding);
        } else ++binding;
    }
    if (retire_identity) retired_track_ids_.insert(id);
    published_tracks_.erase(it);
    return true;
}

/**
 * 识别输入 RTP 包所属轨道，并尝试建立 SSRC 绑定。
 * 综合上层 hint、已有 SSRC 映射、MID 头扩展和 PT；已有信息之间必须一致。
 * 只有无法通过前述信息选定轨道时，才使用“唯一 PT 匹配”作为兜底。
 * 本函数未在入口单独加锁，由调用路径（此文件中的 OnRtp）持有状态锁。
 * 读取固定头字段前的长度/格式校验依赖 ReadRtpHeaderExtensions 及上层保证。
 */
bool SfuEndpoint::ResolveRtpTrack(common::BufferView packet, const std::string& hint)
{
    std::unordered_map<uint8_t, std::string> extensions;
    if (!rtsp::ReadRtpHeaderExtensions(packet.Data(), packet.Size(), extensions)) return false;

    // 从 RTP 固定头读取源 SSRC；PT 的最高位是 Marker 位，因此使用 & 127
    const uint32_t ssrc = media_affinity::ReadUint32BE(packet.Data() + 8);
    if (retired_ssrcs_.count(ssrc)) return false;
    const uint8_t pt = packet.Data()[1] & 127;
    std::string selected = hint;

    // 已绑定 SSRC 可以直接确定轨道；若上层 hint 与已有映射矛盾则拒绝。
    const auto bound = ssrc_bindings_.find(ssrc);
    if (bound != ssrc_bindings_.end()) 
    {
        if (!selected.empty() && selected != bound->second) return false;
        selected = bound->second;
    }

    // 查找各轨道协商的 MID 扩展 ID。
    // 一旦包里存在这些 ID 对应的扩展，就要求 MID 能匹配轨道且不与已有选择冲突。
    bool has_mid = false;
    std::string mid_track;
    for (const auto& entry : published_tracks_) 
    {
        const auto ext = extensions.find(entry.second.mid_extension_id);
        if (!entry.second.mid_extension_id || ext == extensions.end()) continue;
        has_mid = true;
        if (ext->second == entry.second.mid) 
        {
            if (!mid_track.empty() && mid_track != entry.first) return false;
            mid_track = entry.first;
        }
    }
    if (has_mid) 
    {
        if (mid_track.empty() || (!selected.empty() && selected != mid_track)) return false;
        selected = mid_track;
    }

    // 没有 hint、SSRC 或 MID 帮助定位时，仅允许 PT 唯一对应某条轨道。
    // 多条同编码轨道可能共用 PT，此时不能猜测其归属。
    if (selected.empty()) 
    {
        for (const auto& entry : published_tracks_) 
        {
            if (entry.second.description->getPayloadType() != pt) continue;
            if (!selected.empty()) return false; // Ambiguous PT cannot bind a new SSRC.
            selected = entry.first;
        }
    }

    // 即使已经识别出轨道，仍需核对包的 PT 是否与该轨道配置一致。
    const auto track = published_tracks_.find(selected);
    if (track == published_tracks_.end() || track->second.description->getPayloadType() != pt) return false;
    auto& layers = track->second.layers;
    if (!layers.empty())
    {
        const auto rid = extensions.find(track->second.rid_extension_id);
        const auto boundLayer = std::find_if(layers.begin(), layers.end(),
            [ssrc](const auto& layer) { return layer.ssrc == ssrc; });
        // RID may be omitted once the receiver has learned the source.
        if (boundLayer != layers.end())
            return rid == extensions.end() || rid->second == boundLayer->rid;
        if (rid == extensions.end()) return false;
        const auto layer = std::find_if(layers.begin(), layers.end(),
            [&](const auto& item) { return item.rid == rid->second; });
        if (layer == layers.end() || layer->ssrc || !BindSsrc(selected, ssrc)) return false;
        layer->ssrc = ssrc;
        return true;
    }
    return BindSsrc(selected, ssrc);
}

/**
 * RTP 任务入口：检查运行状态、识别轨道，然后处理收包与订阅转发。
 * 将处理期间积累的 pending_frames_ 取到本地，在解锁后触发编码帧分发。
 */
void SfuEndpoint::OnRtp(WorkJob& job)
{
    std::vector<media::EncodedFrame::Ptr> frames;
    {
        std::lock_guard<std::recursive_mutex> guard(runtime_mutex_);
        if (!IsRunning() || job.payload.Empty() || !ResolveRtpTrack(job.payload.View(), job.media_track_id)) return;
        media_latency::PacketScope trace_scope(job.media_trace);
        HandleRtpPacket(job.payload.View());

        // swap 将当前待分发列表移到局部变量，同时让端点的待分发列表变为空。
        frames.swap(pending_frames_);
    }
    // Business/recording callbacks can enter Room or change subscriptions.
    // Never invoke them while holding the endpoint's media-state lock.
    for (const auto& frame : frames) DispatchEncodedFrame(frame);
}

/**
 * RTCP 任务入口：检查端点和显式轨道提示，然后解析/分发反馈。
 * 有明确轨道提示且首个 RTCP 包为 SR（PT=200）时，允许用其发送者 SSRC 提前绑定来源。
 * 不能根据 NACK/PLI 等反馈中的被反馈 SSRC 推断发布源。
 * 这里的特殊分支只检查包起始处是否为 SR，不遍历复合包中每个子包来建立绑定。
 */
void SfuEndpoint::OnRtcp(WorkJob& job)
{
    std::lock_guard<std::recursive_mutex> guard(runtime_mutex_);
    if (!IsRunning()) return;
    PruneSubscriptions();
    if (!job.media_track_id.empty() && !published_tracks_.count(job.media_track_id)) return;
    // An explicit transport binding also lets an SR preceding the first RTP
    // establish the source. Never infer a source from a feedback media SSRC.
    if (!job.media_track_id.empty() && job.payload.Size() >= 8 && job.payload.Data()[1] == 200) 
    {
        rtcpx::RtcpPacketInfo info;
        if (!rtcpx::InspectRtcpPacket(job.payload.Data(), job.payload.Size(), &info)) return;
        const auto ssrc = media_affinity::ReadUint32BE(job.payload.Data() + 4);
        if (retired_ssrcs_.count(ssrc) || !BindSsrc(job.media_track_id, ssrc)) return;
    }
    if (!job.payload.Empty()) HandleRtcpPacket(job.payload.View());
}

/**
 * 设置某条发布轨道专用的 RTCP 发送回调。
 * 轨道不存在时不做任何操作；传入空回调可取消该轨道的专用发送方式。
 */
void SfuEndpoint::SetTrackRtcpSendCallback(const std::string& id, SendRtcpCallback cb)
{
    std::lock_guard<std::recursive_mutex> guard(runtime_mutex_);
    const auto it = published_tracks_.find(id);
    if (it != published_tracks_.end()) it->second.send_rtcp = std::move(cb);
}

/**
 * 根据来源 SSRC 选择 RTCP 发送方式。
 * 优先使用发布轨道专用回调；没有专用回调时使用端点默认 send_rtcp_cb_。
 * 访问轨道和绑定集合的同步依赖调用方；此处只显式锁住默认回调的专用互斥量。
 */
SfuEndpoint::SendRtcpCallback SfuEndpoint::RtcpSenderFor(uint32_t ssrc)
{
    const auto binding = ssrc_bindings_.find(ssrc);
    if (binding != ssrc_bindings_.end()) 
    {
        const auto track = published_tracks_.find(binding->second);
        if (track != published_tracks_.end() && track->second.send_rtcp) return track->second.send_rtcp;
    }
    std::lock_guard<std::mutex> lock(rtcp_send_mutex_);
    return send_rtcp_cb_;
}

bool SfuEndpoint::ConfigureSubscription(const std::string& id, const rtsp::RtpSenderTrackConfig& config,
    std::shared_ptr<IMediaTransport> transport, CodecId codec, std::string rid)
{
    std::lock_guard<std::recursive_mutex> guard(runtime_mutex_);
    if (GetState() == State::kStopped) return false;
    return downlinks_.Configure(id, config, std::move(transport), codec, std::move(rid));
}

bool SfuEndpoint::Subscribe(const std::string& id, const std::shared_ptr<SfuEndpoint>& source,
    const std::string& source_track_id, MediaTrackRef ref)
{
    if (!source || source.get() == this) return false;
    // 源轨道登记与目标发送器创建作为一次操作，统一获取两端状态锁。
    std::scoped_lock lock(runtime_mutex_, source->runtime_mutex_);
    const auto track = source->published_tracks_.find(source_track_id);
    if (!IsRunning() || !source->IsRunning() || track == source->published_tracks_.end()) return false;
    const auto& info = track->second.description->getTrackInfo();
    if (!ref.Valid() && source->media_stream_id_)
        ref = {source->media_stream_id_, static_cast<TrackId>(info.track_index)};
    auto route = std::make_shared<Subscription>();
    route->source = source;
    route->destination = shared_from_this();
    route->source_track_id = source_track_id;
    route->source_bitrate = track->second.source_bitrate;
    route->source_rid = downlinks_.RequestedRid(id);
    const auto& layers = track->second.layers;
    if (route->source_rid.empty() && layers.size() > 1)
    {
        for (const auto& layer : layers) route->layers.push_back({layer.rid, layer.bitrate});
        route->selected_layer.store(layers.size() - 1);
    }
    else if (!route->source_rid.empty() || !layers.empty())
    {
        if (route->source_rid.empty()) route->source_rid = layers.back().rid;
        const auto layer = std::find_if(layers.begin(), layers.end(),
            [&](const auto& item) { return item.rid == route->source_rid; });
        if (layer == layers.end()) return false;
        route->source_bitrate = layer->bitrate;
        route->source_ssrc = layer->ssrc;
    }
    const std::weak_ptr<Subscription> weak = route;
    const auto destination = weak_from_this();
    endpoint::DownlinkTrackManager::Callbacks callbacks;
    callbacks.source_closed = [destination] { ScheduleSubscriptionPrune(destination); };
    callbacks.request_keyframe = [weak] {
        if (const auto route = weak.lock(); route && route->CanDeliver())
            if (const auto upstream = route->source.lock())
                WorkerService::post_fn(POOL_MEDIA, upstream->Id(), [weak] {
                    if (const auto current = weak.lock(); current && current->CanDeliver())
                        if (auto publisher = current->source.lock())
                            publisher->RequestKeyFrame(current->source_track_id, current->SelectedRid());
                });
    };
    callbacks.schedule_retransmit = [weak](std::function<void()> task) {
        const auto route = weak.lock();
        const auto target = route ? route->destination.lock() : nullptr;
        if (!target || !target->IsRunning() || route->Closed()) return false;
        return media_affinity::PostToMediaStream(target->Id(), route->sender->GetSsrc(),
            [weak, task = std::move(task)] {
                const auto current = weak.lock();
                const auto endpoint = current ? current->destination.lock() : nullptr;
                if (!endpoint) return;
                std::lock_guard<std::recursive_mutex> guard(endpoint->runtime_mutex_);
                if (endpoint->IsRunning() && !current->Closed()) task();
            }) == 0;
    };
    if (!downlinks_.Subscribe(id, info, ref, route, std::move(callbacks))) return false;
    try { track->second.subscribers.push_back(route); }
    catch (...) { downlinks_.Unsubscribe(id); throw; }
    return true;
}

bool SfuEndpoint::Unsubscribe(const std::string& id)
{
    std::lock_guard<std::recursive_mutex> guard(runtime_mutex_);
    return downlinks_.Unsubscribe(id);
}

bool SfuEndpoint::SetAudioSubscriptionMuted(const std::string& id, bool muted, bool& changed)
{
    std::lock_guard<std::recursive_mutex> guard(runtime_mutex_);
    changed = false;
    return IsRunning() && downlinks_.SetAudioMuted(id, muted, changed);
}

bool SfuEndpoint::SetSubscriptionBandwidthPolicy(const std::string& id, const DownlinkSubscriptionPolicy& policy)
{
    std::lock_guard<std::recursive_mutex> guard(runtime_mutex_);
    return IsRunning() && downlinks_.SetPolicy(id, policy);
}

std::optional<endpoint::DownlinkBandwidthStatus> SfuEndpoint::GetSubscriptionBandwidthStatus(const std::string& id) const
{
    std::lock_guard<std::recursive_mutex> guard(runtime_mutex_);
    return downlinks_.GetStatus(id);
}

void SfuEndpoint::PruneSubscriptions()
{
    downlinks_.Prune();
}

void SfuEndpoint::Deliver(const std::shared_ptr<Subscription>& route, common::SharedBuffer packet,
    const std::string& rid, uint64_t generation)
{
    std::lock_guard<std::recursive_mutex> guard(runtime_mutex_);
    if (IsRunning()) downlinks_.Deliver(route, packet.View(), rid, generation);
}

/**
 * 请求指定发布轨道的关键帧。
 * 指定 RID 时只向对应的编码层发送 PLI。
 * 本函数不直接构造 RTCP 字节；PLI 的生成、合并或限频需查看 OnTrackPli 实现。
 */
void SfuEndpoint::RequestKeyFrame(const std::string& track_id, const std::string& rid)
{
    std::lock_guard<std::recursive_mutex> guard(runtime_mutex_);
    if (!IsRunning()) return;
    if (!rid.empty())
    {
        const auto track = published_tracks_.find(track_id);
        if (track == published_tracks_.end()) return;
        for (const auto& layer : track->second.layers)
            if (layer.rid == rid && layer.ssrc) OnTrackPli(*layer.ssrc);
        return;
    }
    for (const auto& binding : ssrc_bindings_)
        if (binding.second == track_id) OnTrackPli(binding.first);
}
} // namespace media
