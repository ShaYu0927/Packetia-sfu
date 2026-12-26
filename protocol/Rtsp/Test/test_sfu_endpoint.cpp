#include <gtest/gtest.h>
#include "SfuEndpoint.h"
#include "Room.h"
#include "Participant.h"
#include "TrackPublication.h"
#include "MediaStreamRegistry.h"
#include "SdpTrackBinding.h"
#include "Sdp.h"
#include "RtpTrackAdapter.h"
#include "MediaStreamAffinity.h"
#include "WorkerRegistry.h"
#include "RtcpNack.h"
#include "RtcpFeedback.h"
#include <future>
#include <atomic>
#include <thread>

namespace
{
class CaptureTransport : public IMediaTransport
{
public:
    uint64_t Id() const noexcept override { return 100; }
    MediaTransportProtocol Protocol() const noexcept override { return MediaTransportProtocol::Udp; }
    MediaTransportState State() const noexcept override { return MediaTransportState::Connected; }
    SendResult Send(MediaPacketType, const uint8_t* data, size_t size, bool = false) override {
        std::lock_guard<std::mutex> lock(mutex);
        packets.emplace_back(data, data + size);
        return SendResult::Ok;
    }
    void SetPacketSink(std::weak_ptr<IMediaPacketSink>) override {}
    void Close() override {}
    size_t Count() { std::lock_guard<std::mutex> lock(mutex); return packets.size(); }
    std::vector<uint8_t> Last() { std::lock_guard<std::mutex> lock(mutex); return packets.back(); }
    std::mutex mutex;
    std::vector<std::vector<uint8_t>> packets;
};

class DeferredCaptureTransport : public CaptureTransport
{
public:
    SendResult SendWithValidity(MediaPacketType type, const uint8_t* data, size_t size, bool retransmit,
                               std::function<bool()> valid, std::function<void()> on_sent = {},
                               std::optional<RtpVideoFrame> = {}, std::optional<RtpQueueTag> media_tag = {}) override
    {
        std::vector<uint8_t> bytes(data, data + size);
        std::lock_guard<std::mutex> lock(mutex);
        pending.push_back([this, type, retransmit, bytes = std::move(bytes),
                           valid = std::move(valid), on_sent = std::move(on_sent), media_tag] {
            if (media_tag && (!media_tag->owner ||
                media_tag->generation != media_tag->owner->generation.load())) return;
            if (valid && !valid()) return;
            CaptureTransport::Send(type, bytes.data(), bytes.size(), retransmit);
            if (on_sent) on_sent();
        });
        return SendResult::Ok;
    }
    void Flush()
    {
        std::vector<std::function<void()>> tasks;
        { std::lock_guard<std::mutex> lock(mutex); tasks.swap(pending); }
        for (auto& task : tasks) task();
    }
    size_t PendingCount() { std::lock_guard<std::mutex> lock(mutex); return pending.size(); }
    std::vector<std::function<void()>> pending;
};

std::shared_ptr<RtpTrackDescription> Description(int index, bool audio, uint8_t pt)
{
    ::TrackInfo info;
    info.track_index = index;
    info.type = audio ? TrackAudio : TrackVideo;
    info.codec_id = audio ? CodecId::OPUS : CodecId::H264;
    info.codec_name = audio ? "opus" : "H264";
    info.payload_type = pt;
    info.clock_rate = audio ? 48000 : 90000;
    info.channels = audio ? 2 : 0;
    return std::make_shared<RtpTrackDescription>(info);
}

sdp::SdpMedia Negotiated(const std::string& mid, bool audio, uint8_t pt, uint32_t ssrc = 0)
{
    sdp::SdpMedia result;
    result.mid = mid;
    result.media = audio ? "audio" : "video";
    result.port = 9;
    result.proto = "UDP/TLS/RTP/SAVPF";
    result.direction = sdp::MediaDirection::RecvOnly;
    result.rtcpMux = true;
    result.codecs.push_back({pt, audio ? "opus" : "H264", audio ? 48000 : 90000,
        audio ? 2 : 0, "", {}});
    result.headerExtensions.push_back({1, "urn:ietf:params:rtp-hdrext:sdes:mid"});
    if (ssrc) result.ssrcs.push_back({ssrc, {}});
    return result;
}

std::vector<uint8_t> Packet(uint32_t ssrc, uint8_t pt, uint16_t seq = 1, const std::string& mid = {})
{
    std::vector<uint8_t> p{0x80, static_cast<uint8_t>(0x80 | pt), static_cast<uint8_t>(seq >> 8),
        static_cast<uint8_t>(seq), 0, 0, 0, 1, static_cast<uint8_t>(ssrc >> 24),
        static_cast<uint8_t>(ssrc >> 16), static_cast<uint8_t>(ssrc >> 8), static_cast<uint8_t>(ssrc)};
    if (!mid.empty()) {
        p[0] |= 0x10;
        p.insert(p.end(), {0xBE, 0xDE, 0, 1, static_cast<uint8_t>(0x10 | (mid.size() - 1))});
        p.insert(p.end(), mid.begin(), mid.end());
        while (p.size() % 4) p.push_back(0);
    }
    p.insert(p.end(), {0x65, 0xAA, 0xBB});
    return p;
}

void Input(const std::shared_ptr<media::SfuEndpoint>& endpoint, const std::vector<uint8_t>& bytes,
           const std::string& hint = {}, bool rtcp = false)
{
    WorkJob job;
    job.payload = common::SharedBuffer::TryCopy(bytes.data(), bytes.size());
    job.media_track_id = hint;
    if (rtcp) endpoint->OnRtcp(job); else endpoint->OnRtp(job);
}

class SfuConference : public ::testing::Test
{
protected:
    void SetUp() override {
        registry.Add({POOL_MEDIA, 4, 128, ShardedWorkerPool::DropPolicy::DropTail},
            std::make_shared<utils::EndpointJobHandler>(&utils::EndpointManager::Instance()));
        ASSERT_EQ(registry.Start(), 0);
    }
    void TearDown() override { registry.Stop(); }
    void Drain(uint64_t key) {
        auto done = std::make_shared<std::promise<void>>();
        auto future = done->get_future();
        ASSERT_EQ(WorkerService::post_fn(POOL_MEDIA, key, [done] { done->set_value(); }), 0);
        ASSERT_EQ(future.wait_for(std::chrono::seconds(2)), std::future_status::ready);
    }
    void Configure(const std::shared_ptr<media::SfuEndpoint>& endpoint, const std::string& id,
                   const std::shared_ptr<CaptureTransport>& transport, bool audio, uint32_t ssrc, uint8_t pt) {
        rtsp::RtpSenderTrackConfig config;
        config.local_ssrc = ssrc;
        config.payload_type = pt;
        config.sample_rate = audio ? 48000 : 90000;
        ASSERT_TRUE(endpoint->ConfigureSubscription(id, config, transport, audio ? CodecId::OPUS : CodecId::H264));
    }
    WorkerRegistry registry;
};

class BlockedMediaWorker
{
public:
    explicit BlockedMediaWorker(uint64_t key)
    {
        const auto waiting = release_->get_future().share();
        auto entered = std::make_shared<std::promise<void>>();
        ready = entered->get_future();
        posted = WorkerService::post_fn(POOL_MEDIA, key, [entered, waiting] {
            entered->set_value();
            waiting.wait();
        });
    }
    ~BlockedMediaWorker() { Release(); }
    void Release()
    {
        if (!released_) { released_ = true; release_->set_value(); }
    }
    int posted = -1;
    std::future<void> ready;
private:
    std::shared_ptr<std::promise<void>> release_ = std::make_shared<std::promise<void>>();
    bool released_ = false;
};

struct RegisteredReceiver
{
    std::shared_ptr<media::SfuEndpoint> endpoint;
    ~RegisteredReceiver() {
        endpoint->Stop();
        utils::EndpointManager::Instance().Remove(endpoint->Id());
    }
};

TEST_F(SfuConference, GlobalTrackControlsGateRtpRetransmissionAndIndependentConsumers)
{
    auto source = std::make_shared<media::SfuEndpoint>(9100001);
    auto b = std::make_shared<media::SfuEndpoint>(9100002);
    auto c = std::make_shared<media::SfuEndpoint>(9100003);
    ASSERT_TRUE(source->AddPublishedTrack("camera", Description(0, false, 102)));
    ASSERT_TRUE(source->Start());
    ASSERT_TRUE(b->Start());
    ASSERT_TRUE(c->Start());
    auto& streams = media::MediaStreamRegistry::Instance();
    const auto baseline = streams.Size();
    auto stream = std::make_shared<media::MediaStream>("global-track-control-test");
    ASSERT_TRUE(stream->ReplaceTracks({{0, media::MediaType::Video, media::CodecType::H264}}));
    ASSERT_TRUE(stream->BindTrackEndpoint(0, source->Id()));
    ASSERT_TRUE(stream->StartPublishing());
    ASSERT_TRUE(streams.Register(stream));
    struct Registration
    {
        media::MediaStream::Ptr stream;
        ~Registration() { media::MediaStreamRegistry::Instance().Remove(stream); }
    } cleanup{stream};
    const auto ref = stream->GetTracks()[0].ref;
    auto toB = std::make_shared<CaptureTransport>(), toC = std::make_shared<CaptureTransport>();
    Configure(b, "camera", toB, false, 777, 96);
    Configure(c, "camera", toC, false, 778, 96);
    auto imposter = std::make_shared<media::SfuEndpoint>(9100004);
    ASSERT_TRUE(imposter->AddPublishedTrack("camera", Description(0, false, 102)));
    ASSERT_TRUE(imposter->Start());
    EXPECT_FALSE(b->Subscribe("camera", imposter, "camera", ref));
    EXPECT_FALSE(b->Subscribe("camera", source, "camera", {ref.stream_id, 1}));
    ASSERT_TRUE(b->Subscribe("camera", source, "camera", ref));
    ASSERT_TRUE(c->Subscribe("camera", source, "camera", ref));
    ASSERT_EQ(streams.FindTrack(ref)->consumers.size(), 2U);
    EXPECT_EQ(streams.Size(), baseline + 1);
    const auto bConsumer = streams.FindTrack(ref)->consumers[0].id;
    const auto drain = [&] {
        Drain(media_affinity::MakeStreamKey(b->Id(), 777));
        Drain(media_affinity::MakeStreamKey(c->Id(), 778));
    };
    Input(source, Packet(11, 102, 1));
    drain();
    ASSERT_EQ(toB->Count(), 1U);
    ASSERT_EQ(toC->Count(), 1U);
    const auto sent = toB->Last();
    const uint16_t seq = uint16_t(sent[2] << 8) | sent[3];
    const auto nack = rtcpx::RtRtcpNack::Build(888, 777, {seq});

    ASSERT_TRUE(streams.SetTrackPaused(ref, true));
    Input(source, Packet(11, 102, 2));
    Input(b, nack, {}, true); // 暂停也必须阻止发送器绕过转发入口重传缓存包。
    drain();
    EXPECT_EQ(toB->Count(), 1U);
    EXPECT_EQ(toC->Count(), 1U);
    EXPECT_EQ(b->SubscriptionCount(), 1U);
    ASSERT_TRUE(streams.SetTrackPaused(ref, false));
    ASSERT_TRUE(streams.SetConsumerPaused(bConsumer, true));
    Input(source, Packet(11, 102, 3));
    Input(b, nack, {}, true);
    drain();
    EXPECT_EQ(toB->Count(), 1U);
    EXPECT_EQ(toC->Count(), 2U);
    ASSERT_TRUE(streams.SetConsumerPaused(bConsumer, false));
    Input(b, nack, {}, true);
    drain();
    EXPECT_EQ(toB->Count(), 2U); // 恢复使用原发送器及重传缓存。
    ASSERT_TRUE(streams.DetachConsumer(bConsumer));
    Drain(b->Id());
    EXPECT_EQ(b->SubscriptionCount(), 0U);
    EXPECT_EQ(c->SubscriptionCount(), 1U);
    ASSERT_TRUE(streams.RemoveTrack(ref));
    Drain(c->Id());
    Input(source, Packet(11, 102, 4));
    drain();
    EXPECT_EQ(toC->Count(), 2U);
    EXPECT_EQ(c->SubscriptionCount(), 0U);
    EXPECT_FALSE(streams.FindTrack(ref));
    source->Stop(); b->Stop(); c->Stop();
}

TEST_F(SfuConference, AudioMuteKeepsRoutesAndOtherReceiversIndependent)
{
    auto source = std::make_shared<media::SfuEndpoint>(9200001);
    auto a = std::make_shared<media::SfuEndpoint>(9200002);
    auto c = std::make_shared<media::SfuEndpoint>(9200003);
    ASSERT_TRUE(source->AddPublishedTrack("mic", Description(0, true, 111)));
    ASSERT_TRUE(source->Start()); ASSERT_TRUE(a->Start()); ASSERT_TRUE(c->Start());
    auto& streams = media::MediaStreamRegistry::Instance();
    auto stream = std::make_shared<media::MediaStream>("audio-mute-test");
    ASSERT_TRUE(stream->ReplaceTracks({{0, media::MediaType::Audio, media::CodecType::Opus, 48000, 2}}));
    ASSERT_TRUE(stream->BindTrackEndpoint(0, source->Id()));
    ASSERT_TRUE(stream->StartPublishing()); ASSERT_TRUE(streams.Register(stream));
    struct Registration {
        media::MediaStream::Ptr stream;
        ~Registration() { media::MediaStreamRegistry::Instance().Remove(stream); }
    } cleanup{stream};
    const auto ref = stream->GetTracks()[0].ref;
    auto toA = std::make_shared<CaptureTransport>(), toC = std::make_shared<CaptureTransport>();
    Configure(a, "mic", toA, true, 777, 111); Configure(c, "mic", toC, true, 778, 111);
    ASSERT_TRUE(a->Subscribe("mic", source, "mic", ref));
    ASSERT_TRUE(c->Subscribe("mic", source, "mic", ref));
    const auto send = [&](uint16_t seq) {
        Input(source, Packet(11, 111, seq));
        Drain(media_affinity::MakeStreamKey(a->Id(), 777));
        Drain(media_affinity::MakeStreamKey(c->Id(), 778));
    };
    send(1);
    ASSERT_EQ(toA->Count(), 1U); ASSERT_EQ(toC->Count(), 1U);
    const auto sent = toA->Last();
    const auto nack = rtcpx::RtRtcpNack::Build(888, 777, {uint16_t((sent[2] << 8) | sent[3])});
    bool changed = false;
    ASSERT_TRUE(a->SetAudioSubscriptionMuted("mic", true, changed)); EXPECT_TRUE(changed);
    ASSERT_TRUE(a->SetAudioSubscriptionMuted("mic", true, changed)); EXPECT_FALSE(changed);
    EXPECT_FALSE(a->SetAudioSubscriptionMuted("missing", true, changed));
    send(2); Input(a, nack, {}, true);
    Drain(media_affinity::MakeStreamKey(a->Id(), 777));
    EXPECT_EQ(toA->Count(), 1U); EXPECT_EQ(toC->Count(), 2U);
    ASSERT_TRUE(streams.SetTrackPaused(ref, true));
    send(3);
    EXPECT_EQ(toA->Count(), 1U); EXPECT_EQ(toC->Count(), 2U);
    ASSERT_TRUE(a->SetAudioSubscriptionMuted("mic", false, changed));
    send(4);
    EXPECT_EQ(toA->Count(), 1U); EXPECT_EQ(toC->Count(), 2U);
    ASSERT_TRUE(a->SetAudioSubscriptionMuted("mic", true, changed));
    ASSERT_TRUE(streams.SetTrackPaused(ref, false));
    send(5);
    EXPECT_EQ(toA->Count(), 1U); EXPECT_EQ(toC->Count(), 3U);
    ASSERT_TRUE(a->SetAudioSubscriptionMuted("mic", false, changed)); EXPECT_TRUE(changed);
    send(6);
    EXPECT_EQ(toA->Count(), 2U); EXPECT_EQ(toC->Count(), 4U);
    EXPECT_EQ(a->SubscriptionCount(), 1U); EXPECT_EQ(c->SubscriptionCount(), 1U);
    source->Stop(); a->Stop(); c->Stop();
}

TEST_F(SfuConference, QueuedAudioIsCancelledWhenMutedOrUnsubscribed)
{
    auto source = std::make_shared<media::SfuEndpoint>(9200011);
    auto destination = std::make_shared<media::SfuEndpoint>(9200012);
    ASSERT_TRUE(source->AddPublishedTrack("mic", Description(0, true, 111)));
    ASSERT_TRUE(source->Start()); ASSERT_TRUE(destination->Start());
    auto& streams = media::MediaStreamRegistry::Instance();
    auto stream = std::make_shared<media::MediaStream>("queued-audio-control-test");
    ASSERT_TRUE(stream->ReplaceTracks({{0, media::MediaType::Audio, media::CodecType::Opus, 48000, 2}}));
    ASSERT_TRUE(stream->BindTrackEndpoint(0, source->Id()));
    ASSERT_TRUE(stream->StartPublishing()); ASSERT_TRUE(streams.Register(stream));
    struct Registration {
        media::MediaStream::Ptr stream;
        ~Registration() { media::MediaStreamRegistry::Instance().Remove(stream); }
    } cleanup{stream};
    auto transport = std::make_shared<DeferredCaptureTransport>();
    Configure(destination, "mic", transport, true, 777, 111);
    ASSERT_TRUE(destination->Subscribe("mic", source, "mic", stream->GetTracks()[0].ref));
    const auto enqueue = [&](uint16_t seq) {
        Input(source, Packet(11, 111, seq));
        Drain(media_affinity::MakeStreamKey(destination->Id(), 777));
    };
    enqueue(1);
    ASSERT_EQ(transport->PendingCount(), 1U);
    bool changed = false;
    ASSERT_TRUE(destination->SetAudioSubscriptionMuted("mic", true, changed));
    transport->Flush();
    EXPECT_EQ(transport->Count(), 0U);
    ASSERT_TRUE(destination->SetAudioSubscriptionMuted("mic", false, changed));
    enqueue(2); transport->Flush();
    EXPECT_EQ(transport->Count(), 1U);
    enqueue(3);
    ASSERT_EQ(transport->PendingCount(), 1U);
    ASSERT_TRUE(destination->Unsubscribe("mic"));
    transport->Flush();
    EXPECT_EQ(transport->Count(), 1U);
    source->Stop(); destination->Stop();
}

TEST_F(SfuConference, IdleAudioGapExpiresOnOwningWorkerWithoutAnotherPacket)
{
    auto endpoint = std::make_shared<media::SfuEndpoint>(9001001);
    RegisteredReceiver cleanup{endpoint};
    ASSERT_TRUE(endpoint->AddPublishedTrack("audio", Description(0, true, 111)));
    ASSERT_TRUE(endpoint->Start());
    ASSERT_TRUE(utils::EndpointManager::Instance().Add(endpoint));
    struct Observed {
        std::mutex mutex;
        std::vector<uint16_t> sequences;
        std::vector<std::thread::id> threads;
        std::promise<void> released;
    };
    auto observed = std::make_shared<Observed>();
    auto released = observed->released.get_future();
    endpoint->AddEncodedFrameCallback([observed](const auto& frame) {
        std::lock_guard<std::mutex> lock(observed->mutex);
        observed->sequences.push_back(frame->rtp.first_sequence);
        observed->threads.push_back(std::this_thread::get_id());
        if (observed->sequences.size() == 2) observed->released.set_value();
    });
    const auto key = media_affinity::MakeStreamKey(endpoint->Id(), 11);
    auto post = [&](uint16_t seq) {
        const auto bytes = Packet(11, 111, seq);
        WorkJob job;
        job.type = WorkType::Rtp;
        job.target_id = endpoint->Id();
        job.key = key;
        job.media_track_id = "audio";
        job.payload = common::SharedBuffer::TryCopy(bytes.data(), bytes.size());
        return WorkerService::post(POOL_MEDIA, std::move(job));
    };
    ASSERT_EQ(post(100), 0);
    ASSERT_EQ(post(102), 0);
    ASSERT_EQ(released.wait_for(std::chrono::seconds(2)), std::future_status::ready);
    ASSERT_EQ(post(101), 0); // Late retransmission must not be emitted.
    ASSERT_EQ(post(103), 0);
    Drain(key);
    std::lock_guard<std::mutex> lock(observed->mutex);
    EXPECT_EQ(observed->sequences, (std::vector<uint16_t>{100, 102, 103}));
    ASSERT_EQ(observed->threads.size(), 3U);
    EXPECT_NE(observed->threads.front(), std::this_thread::get_id());
    EXPECT_EQ(observed->threads[0], observed->threads[1]);
    EXPECT_EQ(observed->threads[1], observed->threads[2]);
}

TEST_F(SfuConference, IdleVideoGapRequestsKeyframeAndPreservesNegotiatedParameterSets)
{
    auto endpoint = std::make_shared<media::SfuEndpoint>(9001002);
    RegisteredReceiver cleanup{endpoint};
    auto info = Description(0, false, 96)->getTrackInfo();
    info.fmtp = "sprop-parameter-sets=Z0IAH5WoFAFuQA==,aM4G4g==";
    ASSERT_TRUE(endpoint->AddPublishedTrack("video", std::make_shared<RtpTrackDescription>(info)));
    ASSERT_TRUE(endpoint->Start());
    ASSERT_TRUE(utils::EndpointManager::Instance().Add(endpoint));
    auto pli = std::make_shared<std::promise<void>>();
    auto requested = pli->get_future();
    auto notified = std::make_shared<std::atomic<bool>>(false);
    endpoint->SetTrackRtcpSendCallback("video", [pli, notified](const uint8_t* data, size_t size) {
        if (size >= 12 && data[1] == 206 && (data[0] & 31) == 1 && !notified->exchange(true))
            pli->set_value();
        return true;
    });
    auto frame_promise = std::make_shared<std::promise<media::EncodedFrame::ConstPtr>>();
    auto recovered = frame_promise->get_future();
    auto frames = std::make_shared<std::atomic<unsigned>>(0);
    endpoint->AddEncodedFrameCallback([frame_promise, frames](const auto& frame) {
        if (frames->fetch_add(1) == 0) frame_promise->set_value(frame);
    });
    const auto key = media_affinity::MakeStreamKey(endpoint->Id(), 22);
    auto post = [&](uint16_t seq, uint8_t timestamp, bool marker, std::initializer_list<uint8_t> payload) {
        auto bytes = Packet(22, 96, seq);
        bytes.resize(12);
        bytes[1] = static_cast<uint8_t>(96 | (marker ? 0x80 : 0));
        bytes[7] = timestamp;
        bytes.insert(bytes.end(), payload);
        WorkJob job;
        job.type = WorkType::Rtp;
        job.target_id = endpoint->Id();
        job.key = key;
        job.media_track_id = "video";
        job.payload = common::SharedBuffer::TryCopy(bytes.data(), bytes.size());
        return WorkerService::post(POOL_MEDIA, std::move(job));
    };
    ASSERT_EQ(post(65534, 1, false, {0x7C, 0x85, 0x80}), 0);
    ASSERT_EQ(post(0, 1, true, {0x7C, 0x45, 0xBB}), 0);
    ASSERT_EQ(requested.wait_for(std::chrono::seconds(2)), std::future_status::ready);
    EXPECT_EQ(frames->load(), 0U);
    ASSERT_EQ(post(65535, 1, false, {0x7C, 0x05, 0xCC}), 0);
    ASSERT_EQ(post(1, 2, true, {0x65, 0x80}), 0);
    ASSERT_EQ(recovered.wait_for(std::chrono::seconds(2)), std::future_status::ready);
    const auto frame = recovered.get();
    EXPECT_TRUE(frame->IsComplete());
    EXPECT_TRUE(frame->IsKeyFrame());
    EXPECT_EQ(frame->rtp.first_sequence, 1U);
    EXPECT_TRUE(frame->video.has_sps);
    EXPECT_TRUE(frame->video.has_pps);
    EXPECT_TRUE(frame->video.parameter_sets_injected);
    Drain(key);
    EXPECT_EQ(frames->load(), 1U);
}

TEST_F(SfuConference, SharedPayloadNeedsMidOrExplicitBindingAndCannotChangeTracks)
{
    auto endpoint = std::make_shared<media::SfuEndpoint>(1001);
    ASSERT_TRUE(endpoint->AddPublishedTrack("audio", Description(0, true, 96), "a", 1));
    ASSERT_TRUE(endpoint->AddPublishedTrack("video", Description(1, false, 96), "v", 1));
    ASSERT_TRUE(endpoint->Start());
    std::vector<media::TrackId> frames;
    endpoint->AddEncodedFrameCallback([&](const auto& frame) { frames.push_back(frame->info.track_id); });
    Input(endpoint, Packet(11, 96)); // Ambiguous PT must not claim an SSRC.
    EXPECT_TRUE(frames.empty());
    Input(endpoint, Packet(11, 96, 1, "v"));
    ASSERT_EQ(frames.size(), 1U);
    EXPECT_EQ(frames.back(), 1U);
    Input(endpoint, Packet(11, 96, 2, "a")); // Existing binding cannot move.
    EXPECT_EQ(frames.size(), 1U);
    Input(endpoint, Packet(22, 96, 1), "audio");
    ASSERT_EQ(frames.size(), 2U);
    EXPECT_EQ(frames.back(), 0U);
    ASSERT_TRUE(endpoint->RemovePublishedTrack("video"));
    Input(endpoint, Packet(11, 96, 3)); // A late video packet must not become audio.
    EXPECT_EQ(frames.size(), 2U);
    Input(endpoint, Packet(22, 96, 2), "audio");
    EXPECT_EQ(frames.size(), 3U);
    endpoint->Stop();
    Input(endpoint, Packet(22, 96, 3), "audio");
    EXPECT_EQ(frames.size(), 3U);
}

TEST_F(SfuConference, KeyFrameRequestsFromManySubscribersShareThePublishedTrackBudget)
{
    auto endpoint = std::make_shared<media::SfuEndpoint>(1110);
    ASSERT_TRUE(endpoint->AddPublishedTrack("camera", Description(0, false, 102)));
    ASSERT_TRUE(endpoint->AddPublishedTrack("screen", Description(1, false, 102)));
    ASSERT_TRUE(endpoint->BindSsrc("camera", 11));
    ASSERT_TRUE(endpoint->BindSsrc("screen", 22));
    ASSERT_TRUE(endpoint->Start());
    size_t camera_requests = 0, screen_requests = 0;
    endpoint->SetTrackRtcpSendCallback("camera", [&](const uint8_t*, size_t) {
        ++camera_requests; return true;
    });
    endpoint->SetTrackRtcpSendCallback("screen", [&](const uint8_t*, size_t) {
        ++screen_requests; return true;
    });
    for (int subscriber = 0; subscriber < 100; ++subscriber) endpoint->OnTrackPli(11);
    endpoint->OnTrackPli(22);
    EXPECT_EQ(camera_requests, 1U);
    EXPECT_EQ(screen_requests, 1U);
}

TEST_F(SfuConference, LargeVideoGapRequestsPliThroughThePublishedTrackBudget)
{
    auto endpoint = std::make_shared<media::SfuEndpoint>(1112);
    ASSERT_TRUE(endpoint->AddPublishedTrack("camera", Description(0, false, 102)));
    ASSERT_TRUE(endpoint->AddPublishedTrack("screen", Description(1, false, 102)));
    ASSERT_TRUE(endpoint->BindSsrc("camera", 11));
    ASSERT_TRUE(endpoint->BindSsrc("screen", 22));
    ASSERT_TRUE(endpoint->Start());
    std::vector<uint32_t> requested_sources;
    auto capture = [&](const uint8_t* data, size_t size) {
        uint32_t sender = 0, source = 0;
        if (rtcpx::RtcpFeedback::ParsePli(data, size, &sender, &source))
            requested_sources.push_back(source);
        return true;
    };
    endpoint->SetTrackRtcpSendCallback("camera", capture);
    endpoint->SetTrackRtcpSendCallback("screen", capture);
    Input(endpoint, Packet(11, 102, 100));
    EXPECT_TRUE(requested_sources.empty());
    Input(endpoint, Packet(11, 102, 1000));
    ASSERT_EQ(requested_sources, (std::vector<uint32_t>{11}));
    // Explicit subscriber requests share the budget consumed by gap recovery.
    for (int subscriber = 0; subscriber < 100; ++subscriber) endpoint->OnTrackPli(11);
    Input(endpoint, Packet(11, 102, 2000));
    EXPECT_EQ(requested_sources, (std::vector<uint32_t>{11}));
    Input(endpoint, Packet(22, 102, 100));
    Input(endpoint, Packet(22, 102, 1000));
    EXPECT_EQ(requested_sources, (std::vector<uint32_t>{11, 22}));
}

TEST_F(SfuConference, PeriodicRecoveryCanSendNackAfterRtpStops)
{
    auto endpoint = std::make_shared<media::SfuEndpoint>(1111);
    ASSERT_TRUE(endpoint->AddPublishedTrack("camera", Description(0, false, 102)));
    ASSERT_TRUE(endpoint->BindSsrc("camera", 11));
    ASSERT_TRUE(endpoint->Start());
    std::vector<uint8_t> feedback;
    endpoint->SetTrackRtcpSendCallback("camera", [&](const uint8_t* data, size_t size) {
        feedback.assign(data, data + size); return true;
    });
    Input(endpoint, Packet(11, 102, 100));
    Input(endpoint, Packet(11, 102, 102));
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
    ASSERT_TRUE(endpoint->ScheduleRecoveryTick());
    Drain(media_affinity::MakeStreamKey(endpoint->Id(), 0));
    uint32_t sender = 0, source = 0;
    std::vector<uint16_t> missing;
    ASSERT_TRUE(rtcpx::RtRtcpNack::Parse(feedback.data(), feedback.size(), &sender, &source, &missing));
    EXPECT_EQ(source, 11U);
    EXPECT_EQ(missing, (std::vector<uint16_t>{101}));
    endpoint->Stop();
    EXPECT_FALSE(endpoint->ScheduleRecoveryTick());
    feedback.clear();
    endpoint->TickRecovery();
    EXPECT_TRUE(feedback.empty());
}

TEST_F(SfuConference, ReplacePublishedTracksPausesAndResumesMidWithOriginalIndexAndRtcpCallback)
{
    auto endpoint = std::make_shared<media::SfuEndpoint>(1101);
    ASSERT_TRUE(endpoint->AddPublishedTrack("camera", Description(7, false, 102), "v", 1));
    ASSERT_TRUE(endpoint->Start());
    std::vector<media::TrackId> frames;
    endpoint->AddEncodedFrameCallback([&](const auto& frame) { frames.push_back(frame->info.track_id); });
    size_t feedback = 0;
    endpoint->SetTrackRtcpSendCallback("camera", [&](const uint8_t*, size_t) { ++feedback; return true; });
    Input(endpoint, Packet(11, 102, 1, "v"));
    ASSERT_EQ(frames.size(), 1U);
    EXPECT_EQ(frames.back(), 7U);
    ASSERT_TRUE(endpoint->ReplacePublishedTracks({}));
    EXPECT_EQ(endpoint->PublishedTrackCount(), 0U);
    Input(endpoint, Packet(11, 102, 2, "v"));
    Input(endpoint, Packet(11, 102, 2));
    EXPECT_EQ(frames.size(), 1U);

    // No a=ssrc is required to resume a previously learned source on this MID.
    ASSERT_TRUE(endpoint->ReplacePublishedTracks({Negotiated("v", false, 102)}));
    ::TrackInfo info;
    ASSERT_TRUE(endpoint->GetPublishedTrack("camera", info));
    EXPECT_EQ(info.track_index, 7);
    Input(endpoint, Packet(11, 102, 1, "v")); // Recreated receiver accepts a reset sequence.
    ASSERT_EQ(frames.size(), 2U);
    EXPECT_EQ(frames.back(), 7U);
    endpoint->OnTrackPli(11);
    EXPECT_EQ(feedback, 1U);
}

TEST_F(SfuConference, NegotiatedRidsRouteEachSsrcToItsSubscriberAcrossReoffers)
{
    auto source = std::make_shared<media::SfuEndpoint>(1102);
    auto low = std::make_shared<media::SfuEndpoint>(1103);
    auto high = std::make_shared<media::SfuEndpoint>(1104);
    auto video = Negotiated("v", false, 102);
    video.headerExtensions.push_back({2, "urn:ietf:params:rtp-hdrext:sdes:rtp-stream-id",
        sdp::MediaDirection::RecvOnly, {}});
    video.attributes = {{"rid", "q recv"}, {"rid", "f recv"}, {"simulcast", "recv q;f"}};
    ASSERT_TRUE(source->ReplacePublishedTracks({video}));
    ASSERT_TRUE(source->Start());
    ASSERT_TRUE(low->Start());
    ASSERT_TRUE(high->Start());
    auto lowTransport = std::make_shared<CaptureTransport>();
    auto highTransport = std::make_shared<CaptureTransport>();
    rtsp::RtpSenderTrackConfig config;
    config.local_ssrc = 777;
    config.payload_type = 96;
    config.sample_rate = 90000;
    ASSERT_TRUE(low->ConfigureSubscription("video", config, lowTransport, CodecId::H264, "q"));
    Configure(high, "video", highTransport, false, 778, 96);
    ASSERT_TRUE(low->Subscribe("video", source, "v"));
    ASSERT_TRUE(high->Subscribe("video", source, "v"));
    const auto send = [&](uint32_t ssrc, const std::string& rid) {
        auto packet = Packet(ssrc, 102, 1, rid);
        packet[16] = 0x20; // One-byte RID extension, id 2, length 1.
        Input(source, packet);
    };
    const auto drain = [&] {
        Drain(media_affinity::MakeStreamKey(low->Id(), 777));
        Drain(media_affinity::MakeStreamKey(high->Id(), 778));
    };
    Input(source, Packet(99, 102));
    send(99, "x");
    send(22, "f");
    drain();
    EXPECT_EQ(lowTransport->Count(), 0U);
    EXPECT_EQ(highTransport->Count(), 1U);
    send(11, "q");
    send(33, "q");
    ASSERT_TRUE(source->ReplacePublishedTracks({video}));
    Input(source, Packet(11, 102, 2));
    Input(source, Packet(22, 102, 2));
    drain();
    EXPECT_EQ(lowTransport->Count(), 2U);
    EXPECT_EQ(highTransport->Count(), 2U);
}

TEST_F(SfuConference, ReplacePublishedTracksChangesPayloadAndAddsTrackWithoutResettingOtherReceiversOrRoutes)
{
    auto source = std::make_shared<media::SfuEndpoint>(1102);
    auto destination = std::make_shared<media::SfuEndpoint>(1103);
    auto audio = Negotiated("a", true, 111, 22);
    auto video = Negotiated("v", false, 102, 11);
    ASSERT_TRUE(source->ReplacePublishedTracks({audio, video}));
    ASSERT_TRUE(source->Start());
    ASSERT_TRUE(destination->Start());
    ::TrackInfo oldAudio, oldVideo;
    ASSERT_TRUE(source->GetPublishedTrack("a", oldAudio));
    ASSERT_TRUE(source->GetPublishedTrack("v", oldVideo));
    auto transport = std::make_shared<CaptureTransport>();
    Configure(destination, "audio", transport, true, 778, 109);
    Configure(destination, "video", transport, false, 777, 96);
    ASSERT_TRUE(destination->Subscribe("audio", source, "a"));
    ASSERT_TRUE(destination->Subscribe("video", source, "v"));
    size_t audioFrames = 0, videoFrames = 0;
    source->AddEncodedFrameCallback([&](const auto& frame)
    {
        if (frame->info.track_id == static_cast<media::TrackId>(oldAudio.track_index)) ++audioFrames;
        if (frame->info.track_id == static_cast<media::TrackId>(oldVideo.track_index)) ++videoFrames;
    });
    Input(source, Packet(22, 111));
    Input(source, Packet(11, 102));
    Drain(media_affinity::MakeStreamKey(destination->Id(), 777));
    Drain(media_affinity::MakeStreamKey(destination->Id(), 778));
    ASSERT_EQ(transport->Count(), 2U);
    ASSERT_EQ(audioFrames, 1U);
    ASSERT_EQ(videoFrames, 1U);

    video.codecs.front().payloadType = 103;
    ASSERT_TRUE(source->ReplacePublishedTracks({video, audio, Negotiated("screen", false, 104, 33)}));
    ::TrackInfo current;
    ASSERT_TRUE(source->GetPublishedTrack("a", current));
    EXPECT_EQ(current.track_index, oldAudio.track_index);
    ASSERT_TRUE(source->GetPublishedTrack("v", current));
    EXPECT_EQ(current.track_index, oldVideo.track_index);
    ASSERT_TRUE(source->GetPublishedTrack("screen", current));
    EXPECT_NE(current.track_index, oldVideo.track_index);
    EXPECT_NE(current.track_index, oldAudio.track_index);
    EXPECT_EQ(destination->SubscriptionCount(), 2U);
    Input(source, Packet(22, 111)); // Duplicate: unchanged audio receiver must retain sequence history.
    EXPECT_EQ(audioFrames, 1U);
    Input(source, Packet(11, 102, 2));
    EXPECT_EQ(videoFrames, 1U); // Old video PT cannot reach the replaced receiver.
    Input(source, Packet(11, 103, 2));
    EXPECT_EQ(videoFrames, 2U); // The new PT really reaches the updated receiver.
    Input(source, Packet(22, 111, 2));
    EXPECT_EQ(audioFrames, 2U);
    Drain(media_affinity::MakeStreamKey(destination->Id(), 777));
    Drain(media_affinity::MakeStreamKey(destination->Id(), 778));
    EXPECT_GE(transport->Count(), 4U);
}

TEST_F(SfuConference, ReplacePublishedTracksRejectsInvalidSetsWithoutChangingOldBindings)
{
    auto source = std::make_shared<media::SfuEndpoint>(1104);
    auto audio = Negotiated("a", true, 111, 22);
    auto video = Negotiated("v", false, 102, 11);
    ASSERT_TRUE(source->ReplacePublishedTracks({audio, video}));
    ASSERT_TRUE(source->Start());
    size_t frames = 0;
    source->AddEncodedFrameCallback([&](const auto&) { ++frames; });
    Input(source, Packet(22, 111));
    ASSERT_EQ(frames, 1U);
    auto changedAudio = audio;
    changedAudio.codecs.front().payloadType = 112;
    auto invalid = video;
    invalid.mid = "a";
    EXPECT_FALSE(source->ReplacePublishedTracks({changedAudio, invalid}));
    invalid = video;
    invalid.ssrcs.front().ssrc = 22;
    EXPECT_FALSE(source->ReplacePublishedTracks({changedAudio, invalid}));
    invalid = video;
    invalid.codecs.front().encodingName = "H265";
    EXPECT_FALSE(source->ReplacePublishedTracks({changedAudio, invalid}));
    invalid = video;
    invalid.codecs.front().payloadType = 128;
    EXPECT_FALSE(source->ReplacePublishedTracks({changedAudio, invalid}));
    invalid = video;
    invalid.ssrcGroups.push_back({"FID", {11, 12}});
    EXPECT_FALSE(source->ReplacePublishedTracks({changedAudio, invalid}));
    ::TrackInfo current;
    ASSERT_TRUE(source->GetPublishedTrack("a", current));
    EXPECT_EQ(current.payload_type, 111);
    EXPECT_EQ(source->PublishedTrackCount(), 2U);
    Input(source, Packet(22, 112, 2));
    EXPECT_EQ(frames, 1U);
    Input(source, Packet(22, 111, 2));
    EXPECT_EQ(frames, 2U);
}

TEST_F(SfuConference, ReplacePublishedTracksRejectsSubscribedEncodingChangesAndOnlyDetachesPausedTrack)
{
    auto source = std::make_shared<media::SfuEndpoint>(1105);
    auto destination = std::make_shared<media::SfuEndpoint>(1106);
    auto audio = Negotiated("a", true, 111, 22);
    auto video = Negotiated("v", false, 102, 11);
    ASSERT_TRUE(source->ReplacePublishedTracks({audio, video}));
    ASSERT_TRUE(source->Start());
    ASSERT_TRUE(destination->Start());
    auto videoTransport = std::make_shared<CaptureTransport>();
    auto audioTransport = std::make_shared<CaptureTransport>();
    Configure(destination, "video", videoTransport, false, 777, 96);
    Configure(destination, "audio", audioTransport, true, 778, 109);
    ASSERT_TRUE(destination->Subscribe("video", source, "v"));
    ASSERT_TRUE(destination->Subscribe("audio", source, "a"));
    Input(source, Packet(11, 102));
    Input(source, Packet(22, 111));
    Drain(media_affinity::MakeStreamKey(destination->Id(), 777));
    Drain(media_affinity::MakeStreamKey(destination->Id(), 778));
    ASSERT_EQ(videoTransport->Count(), 1U);
    ASSERT_EQ(audioTransport->Count(), 1U);

    video.codecs.front().fmtp = "packetization-mode=1;profile-level-id=42e01e";
    EXPECT_FALSE(source->ReplacePublishedTracks({audio, video}));
    ::TrackInfo previous;
    ASSERT_TRUE(source->GetPublishedTrack("v", previous));
    EXPECT_TRUE(previous.fmtp.empty());
    EXPECT_EQ(destination->SubscriptionCount(), 2U);
    ASSERT_TRUE(destination->Unsubscribe("video"));
    ASSERT_TRUE(source->ReplacePublishedTracks({audio, video}));
    size_t changedVideoFrames = 0;
    source->AddEncodedFrameCallback([&](const auto& frame)
    {
        if (frame->info.track_id == static_cast<media::TrackId>(previous.track_index)) ++changedVideoFrames;
    });
    Input(source, Packet(11, 102, 1));
    EXPECT_EQ(changedVideoFrames, 1U);
    ASSERT_TRUE(destination->Subscribe("video", source, "v"));
    ASSERT_TRUE(source->ReplacePublishedTracks({audio}));
    EXPECT_EQ(destination->SubscriptionCount(), 1U);
    Input(source, Packet(11, 102, 2));
    Input(source, Packet(11, 111, 2)); // Retired camera SSRC cannot be learned as audio.
    Input(source, Packet(22, 111, 2));
    Drain(media_affinity::MakeStreamKey(destination->Id(), 777));
    Drain(media_affinity::MakeStreamKey(destination->Id(), 778));
    EXPECT_EQ(videoTransport->Count(), 1U);
    EXPECT_EQ(audioTransport->Count(), 2U);
}

TEST_F(SfuConference, ReplacePublishedTracksRejectsSubscribedSourceSwitchAtomically)
{
    auto source = std::make_shared<media::SfuEndpoint>(1107);
    auto destination = std::make_shared<media::SfuEndpoint>(1108);
    const auto audio = Negotiated("a", true, 111, 22);
    const auto video = Negotiated("v", false, 102, 11);
    ASSERT_TRUE(source->ReplacePublishedTracks({audio, video}));
    ASSERT_TRUE(source->Start());
    ASSERT_TRUE(destination->Start());
    auto transport = std::make_shared<CaptureTransport>();
    Configure(destination, "video", transport, false, 777, 96);
    ASSERT_TRUE(destination->Subscribe("video", source, "v"));
    Input(source, Packet(11, 102, 1000));
    Drain(media_affinity::MakeStreamKey(destination->Id(), 777));
    ASSERT_EQ(transport->Count(), 1U);

    auto changedAudio = audio;
    changedAudio.codecs.front().payloadType = 112;
    auto changedVideo = video;
    changedVideo.ssrcs = {{33, {}}};
    EXPECT_FALSE(source->ReplacePublishedTracks({changedAudio, changedVideo}));
    ::TrackInfo current;
    ASSERT_TRUE(source->GetPublishedTrack("a", current));
    EXPECT_EQ(current.payload_type, 111);
    EXPECT_EQ(source->PublishedTrackCount(), 2U);
    EXPECT_EQ(destination->SubscriptionCount(), 1U);
    Input(source, Packet(33, 102, 1));
    Input(source, Packet(11, 102, 1001));
    Drain(media_affinity::MakeStreamKey(destination->Id(), 777));
    ASSERT_EQ(transport->Count(), 2U);
    const auto last = transport->Last();
    EXPECT_EQ((static_cast<uint16_t>(last[2]) << 8) | last[3], 1001);
    EXPECT_EQ(media_affinity::ReadUint32BE(last.data() + 8), 777U);

    ASSERT_TRUE(destination->Unsubscribe("video"));
    EXPECT_TRUE(source->ReplacePublishedTracks({changedAudio, changedVideo}));
    ASSERT_TRUE(source->GetPublishedTrack("a", current));
    EXPECT_EQ(current.payload_type, 112);
}

TEST_F(SfuConference, SubscriberOwnsSenderAndFeedbackReturnsToPublisher)
{
    auto publisher = std::make_shared<media::SfuEndpoint>(1002);
    auto subscriber = std::make_shared<media::SfuEndpoint>(1003);
    ASSERT_TRUE(publisher->AddPublishedTrack("camera", Description(0, false, 102)));
    ASSERT_TRUE(publisher->Start());
    ASSERT_TRUE(subscriber->Start());
    auto transport = std::make_shared<CaptureTransport>();
    Configure(subscriber, "camera", transport, false, 777, 96);
    ASSERT_TRUE(subscriber->Subscribe("camera", publisher, "camera"));
    Input(publisher, Packet(11, 102));
    Drain(media_affinity::MakeStreamKey(subscriber->Id(), 777));
    ASSERT_EQ(transport->Count(), 1U);
    const auto packet = transport->Last();
    EXPECT_EQ(packet[1] & 127, 96);
    EXPECT_EQ(media_affinity::ReadUint32BE(packet.data() + 8), 777U);
    const auto nack = rtcpx::RtRtcpNack::Build(888, 777, {1});
    Input(subscriber, nack, {}, true);
    Drain(media_affinity::MakeStreamKey(subscriber->Id(), 777));
    EXPECT_EQ(transport->Count(), 2U);
    Input(publisher, nack, {}, true); // Source endpoint does not own this sender.
    EXPECT_EQ(transport->Count(), 2U);
    auto pli_seen = std::make_shared<std::promise<uint32_t>>();
    auto pli = pli_seen->get_future();
    publisher->SetTrackRtcpSendCallback("camera", [pli_seen](const uint8_t* data, size_t len) {
        if (len >= 12 && data[1] == 206) pli_seen->set_value(media_affinity::ReadUint32BE(data + 8));
        return true;
    });
    Input(subscriber, rtcpx::RtcpFeedback::BuildPli(888, 777), {}, true);
    ASSERT_EQ(pli.wait_for(std::chrono::seconds(2)), std::future_status::ready);
    EXPECT_EQ(pli.get(), 11U);
    ASSERT_TRUE(publisher->RemovePublishedTrack("camera"));
    EXPECT_EQ(subscriber->SubscriptionCount(), 0U);
    Input(subscriber, nack, {}, true);
    EXPECT_EQ(transport->Count(), 2U);
}

TEST_F(SfuConference, NackFeedbackCoalescesUntilTheSubscribedMediaWorkerRuns)
{
    auto source = std::make_shared<media::SfuEndpoint>(1401);
    auto destination = std::make_shared<media::SfuEndpoint>(1402);
    ASSERT_TRUE(source->AddPublishedTrack("camera", Description(0, false, 102)));
    ASSERT_TRUE(source->Start());
    ASSERT_TRUE(destination->Start());
    auto transport = std::make_shared<CaptureTransport>();
    Configure(destination, "camera", transport, false, 777, 96);
    ASSERT_TRUE(destination->Subscribe("camera", source, "camera"));
    const auto key = media_affinity::MakeStreamKey(destination->Id(), 777);
    Input(source, Packet(11, 102));
    Drain(key);
    ASSERT_EQ(transport->Count(), 1U);
    BlockedMediaWorker blocked(key);
    ASSERT_EQ(blocked.posted, 0);
    ASSERT_EQ(blocked.ready.wait_for(std::chrono::seconds(2)), std::future_status::ready);
    const auto nack = rtcpx::RtRtcpNack::Build(888, 777, {1});
    for (int i = 0; i < 3; ++i) Input(destination, nack, {}, true);
    EXPECT_EQ(transport->Count(), 1U); // Parsing feedback did not retransmit inline.
    blocked.Release();
    Drain(key);
    EXPECT_EQ(transport->Count(), 2U); // Repeated requests still obey the cache interval.
    EXPECT_EQ(media_affinity::ReadUint16BE(transport->Last().data() + 2), 1);
}

TEST_F(SfuConference, QueuedRetransmissionCannotCrossUnsubscribeAndResubscribe)
{
    auto source = std::make_shared<media::SfuEndpoint>(1403);
    auto destination = std::make_shared<media::SfuEndpoint>(1404);
    ASSERT_TRUE(source->AddPublishedTrack("camera", Description(0, false, 102)));
    ASSERT_TRUE(source->Start());
    ASSERT_TRUE(destination->Start());
    auto transport = std::make_shared<CaptureTransport>();
    Configure(destination, "camera", transport, false, 777, 96);
    ASSERT_TRUE(destination->Subscribe("camera", source, "camera"));
    const auto key = media_affinity::MakeStreamKey(destination->Id(), 777);
    Input(source, Packet(11, 102));
    Drain(key);
    ASSERT_EQ(transport->Count(), 1U);
    BlockedMediaWorker blocked(key);
    ASSERT_EQ(blocked.posted, 0);
    ASSERT_EQ(blocked.ready.wait_for(std::chrono::seconds(2)), std::future_status::ready);
    Input(destination, rtcpx::RtRtcpNack::Build(888, 777, {1}), {}, true);
    ASSERT_TRUE(destination->Unsubscribe("camera"));
    ASSERT_TRUE(destination->Subscribe("camera", source, "camera"));
    blocked.Release();
    Drain(key);
    EXPECT_EQ(transport->Count(), 1U);
    Input(source, Packet(11, 102, 2));
    Drain(key);
    EXPECT_EQ(transport->Count(), 2U);
    EXPECT_EQ(media_affinity::ReadUint16BE(transport->Last().data() + 2), 2);
}

TEST_F(SfuConference, RoomRoutesMultipleTracksAndLeaveCleansOtherParticipants)
{
    room::RoomOptions options;
    options.auto_subscribe = false;
    room::Room conference({"test", "test"}, options);
    auto a = std::make_shared<room::Participant>("a", "A");
    auto b = std::make_shared<room::Participant>("b", "B");
    auto source = std::make_shared<media::SfuEndpoint>(1004);
    auto destination = std::make_shared<media::SfuEndpoint>(1005);
    ASSERT_TRUE(source->AddPublishedTrack("camera", Description(0, false, 102)));
    ASSERT_TRUE(source->AddPublishedTrack("mic", Description(1, true, 111)));
    ASSERT_TRUE(source->Start());
    ASSERT_TRUE(destination->Start());
    ASSERT_TRUE(a->BindEndpoint(source));
    ASSERT_TRUE(b->BindEndpoint(destination));
    ASSERT_TRUE(conference.Join(a));
    ASSERT_TRUE(conference.Join(b));
    a->OnTrackPublished([&](auto, auto) { EXPECT_EQ(conference.ParticipantCount(), 2U); });
    for (const auto& id : {"camera", "mic"}) {
        media::TrackPublicationInfo business;
        business.sid = id;
        ASSERT_TRUE(conference.PublishTrack("a", std::make_shared<media::TrackPublication>(business),
            std::string(id) == "camera" ? 11 : 22, std::string(id) == "camera" ? 102 : 111));
    }
    EXPECT_FALSE(conference.SubscribeTrack("b", "camera")); // No negotiated sender yet.
    auto transport = std::make_shared<CaptureTransport>();
    Configure(destination, "camera", transport, false, 777, 96);
    Configure(destination, "mic", transport, true, 778, 109);
    ASSERT_TRUE(conference.SubscribeTrack("b", "camera"));
    ASSERT_TRUE(conference.SubscribeTrack("b", "mic"));
    Input(source, Packet(11, 102));
    Input(source, Packet(22, 111));
    Drain(media_affinity::MakeStreamKey(destination->Id(), 777));
    Drain(media_affinity::MakeStreamKey(destination->Id(), 778));
    EXPECT_EQ(transport->Count(), 2U);
    ASSERT_TRUE(conference.UnpublishTrack("camera"));
    EXPECT_EQ(destination->SubscriptionCount(), 1U);
    EXPECT_FALSE(b->HasSubscribedTrack("camera"));
    Input(source, Packet(22, 111, 2));
    Drain(media_affinity::MakeStreamKey(destination->Id(), 778));
    EXPECT_EQ(transport->Count(), 3U);
    ASSERT_TRUE(conference.Leave("a"));
    EXPECT_TRUE(b->GetSubscribedTrackIds().empty());
    EXPECT_EQ(destination->SubscriptionCount(), 0U);
    EXPECT_FALSE(source->IsRunning());
    conference.Close();
    EXPECT_FALSE(destination->IsRunning());
}

TEST_F(SfuConference, RoomTrackIdentityCanDifferFromPublisherMid)
{
    room::RoomOptions options;
    options.auto_subscribe = false;
    room::Room conference({"identity", "identity"}, options);
    auto a = std::make_shared<room::Participant>("a", "A");
    auto b = std::make_shared<room::Participant>("b", "B");
    auto source = std::make_shared<media::SfuEndpoint>(1204);
    auto destination = std::make_shared<media::SfuEndpoint>(1205);
    ASSERT_TRUE(source->AddPublishedTrack("0", Description(0, false, 102)));
    ASSERT_TRUE(source->Start()); ASSERT_TRUE(destination->Start());
    ASSERT_TRUE(a->BindEndpoint(source)); ASSERT_TRUE(b->BindEndpoint(destination));
    ASSERT_TRUE(conference.Join(a)); ASSERT_TRUE(conference.Join(b));
    media::TrackPublicationInfo business;
    business.sid = "a:0";
    ASSERT_TRUE(conference.PublishTrack("a", std::make_shared<media::TrackPublication>(business), 11, 102, "0"));
    auto transport = std::make_shared<CaptureTransport>();
    Configure(destination, "a:0", transport, false, 777, 120);
    ASSERT_TRUE(conference.SubscribeTrack("b", "a:0"));
    Input(source, Packet(11, 102));
    Drain(media_affinity::MakeStreamKey(destination->Id(), 777));
    EXPECT_EQ(transport->Count(), 1U);
    ASSERT_TRUE(conference.UnpublishTrack("a:0"));
    EXPECT_EQ(source->PublishedTrackCount(), 0U);
    EXPECT_EQ(destination->SubscriptionCount(), 0U);
    EXPECT_FALSE(a->GetPublishedTrack("a:0"));
    conference.Close();
}

TEST_F(SfuConference, RoomKeepsPublishAndSubscribeEndpointsIsolatedDuringRoutingAndCleanup)
{
    room::RoomOptions options;
    options.auto_subscribe = false;
    room::Room conference({"dual-session", "dual-session"}, options);
    auto a = std::make_shared<room::Participant>("a", "A");
    auto b = std::make_shared<room::Participant>("b", "B");
    auto a_publish = std::make_shared<media::SfuEndpoint>(1301);
    auto a_subscribe = std::make_shared<media::SfuEndpoint>(1302);
    auto b_publish = std::make_shared<media::SfuEndpoint>(1303);
    auto b_subscribe = std::make_shared<media::SfuEndpoint>(1304);
    ASSERT_TRUE(a_publish->AddPublishedTrack("camera", Description(0, false, 102)));
    ASSERT_TRUE(a_publish->AddPublishedTrack("mic", Description(1, true, 111)));
    ASSERT_TRUE(b_publish->AddPublishedTrack("camera", Description(0, false, 103)));
    for (const auto& endpoint : {a_publish, a_subscribe, b_publish, b_subscribe})
        ASSERT_TRUE(endpoint->Start());
    ASSERT_TRUE(a->BindPublishSession(std::make_shared<room::ParticipantSession>(
        1301, room::ParticipantSessionRole::Publish, a_publish)));
    ASSERT_TRUE(a->BindSubscribeSession(std::make_shared<room::ParticipantSession>(
        1302, room::ParticipantSessionRole::Subscribe, a_subscribe)));
    // The binding order must not determine which endpoint a room operation uses.
    ASSERT_TRUE(b->BindSubscribeSession(std::make_shared<room::ParticipantSession>(
        1304, room::ParticipantSessionRole::Subscribe, b_subscribe)));
    ASSERT_TRUE(b->BindPublishSession(std::make_shared<room::ParticipantSession>(
        1303, room::ParticipantSessionRole::Publish, b_publish)));
    ASSERT_TRUE(conference.Join(a));
    ASSERT_TRUE(conference.Join(b));
    for (const auto& id : {"a:camera", "a:mic", "b:camera"})
    {
        media::TrackPublicationInfo info;
        info.sid = id;
        const bool microphone = info.sid == "a:mic";
        const bool from_a = info.sid.front() == 'a';
        info.type = microphone ? media::MediaType::Audio : media::MediaType::Video;
        ASSERT_TRUE(conference.PublishTrack(from_a ? "a" : "b",
            std::make_shared<media::TrackPublication>(info), microphone ? 22 : (from_a ? 11 : 33),
            microphone ? 111 : (from_a ? 102 : 103), microphone ? "mic" : "camera"));
    }
    auto to_a = std::make_shared<CaptureTransport>();
    auto to_b = std::make_shared<CaptureTransport>();
    Configure(a_subscribe, "b:camera", to_a, false, 777, 96);
    Configure(b_subscribe, "a:camera", to_b, false, 778, 97);
    Configure(b_subscribe, "a:mic", to_b, true, 779, 109);
    ASSERT_TRUE(conference.SubscribeTrack("a", "b:camera"));
    ASSERT_TRUE(conference.SubscribeTrack("b", "a:camera"));
    ASSERT_TRUE(conference.SubscribeTrack("b", "a:mic"));
    EXPECT_EQ(a_publish->SubscriptionCount(), 0U);
    EXPECT_EQ(b_publish->SubscriptionCount(), 0U);
    EXPECT_EQ(a_subscribe->PublishedTrackCount(), 0U);
    EXPECT_EQ(b_subscribe->PublishedTrackCount(), 0U);

    Input(a_publish, Packet(11, 102));
    Input(a_publish, Packet(22, 111));
    Input(b_publish, Packet(33, 103));
    Drain(media_affinity::MakeStreamKey(a_subscribe->Id(), 777));
    Drain(media_affinity::MakeStreamKey(b_subscribe->Id(), 778));
    Drain(media_affinity::MakeStreamKey(b_subscribe->Id(), 779));
    ASSERT_EQ(to_a->Count(), 1U);
    ASSERT_EQ(to_b->Count(), 2U);
    EXPECT_EQ(media_affinity::ReadUint32BE(to_a->Last().data() + 8), 777U);
    EXPECT_EQ(to_a->Last()[1] & 127, 96);

    ASSERT_TRUE(conference.UnsubscribeTrack("a", "b:camera"));
    EXPECT_EQ(a_subscribe->SubscriptionCount(), 0U);
    EXPECT_EQ(b_subscribe->SubscriptionCount(), 2U);
    EXPECT_EQ(a_publish->PublishedTrackCount(), 2U);
    Input(a_publish, Packet(11, 102, 2));
    Input(a_publish, Packet(22, 111, 2));
    Input(b_publish, Packet(33, 103, 2));
    Drain(media_affinity::MakeStreamKey(a_subscribe->Id(), 777));
    Drain(media_affinity::MakeStreamKey(b_subscribe->Id(), 778));
    Drain(media_affinity::MakeStreamKey(b_subscribe->Id(), 779));
    EXPECT_EQ(to_a->Count(), 1U);
    EXPECT_EQ(to_b->Count(), 4U);

    ASSERT_TRUE(conference.SubscribeTrack("a", "b:camera"));
    ASSERT_TRUE(conference.UnpublishTrack("a:camera"));
    EXPECT_EQ(a_publish->PublishedTrackCount(), 1U);
    EXPECT_EQ(b_subscribe->SubscriptionCount(), 1U);
    EXPECT_EQ(a_subscribe->SubscriptionCount(), 1U);
    EXPECT_EQ(b_publish->PublishedTrackCount(), 1U);
    EXPECT_FALSE(b->HasSubscribedTrack("a:camera"));
    EXPECT_TRUE(b->HasSubscribedTrack("a:mic"));
    Input(a_publish, Packet(11, 102, 3));
    Input(a_publish, Packet(22, 111, 3));
    Input(b_publish, Packet(33, 103, 3));
    Drain(media_affinity::MakeStreamKey(a_subscribe->Id(), 777));
    Drain(media_affinity::MakeStreamKey(b_subscribe->Id(), 778));
    Drain(media_affinity::MakeStreamKey(b_subscribe->Id(), 779));
    EXPECT_EQ(to_a->Count(), 2U);
    EXPECT_EQ(to_b->Count(), 5U);

    ASSERT_TRUE(conference.Leave("a"));
    EXPECT_FALSE(a_publish->IsRunning());
    EXPECT_FALSE(a_subscribe->IsRunning());
    EXPECT_FALSE(a->HasMediaBinding());
    EXPECT_EQ(b_subscribe->SubscriptionCount(), 0U);
    EXPECT_TRUE(b->GetSubscribedTrackIds().empty());
    EXPECT_TRUE(conference.GetSubscriptionsByTrack("a:mic").empty());
    EXPECT_TRUE(conference.GetSubscriptionsByTrack("b:camera").empty());
    EXPECT_TRUE(b_publish->IsRunning());
    EXPECT_TRUE(b_subscribe->IsRunning());
    EXPECT_EQ(b_publish->PublishedTrackCount(), 1U);
    EXPECT_EQ(b->GetPublishEndpoint(), b_publish);
    EXPECT_EQ(b->GetSubscribeEndpoint(), b_subscribe);
    Input(b_publish, Packet(33, 103, 4));
    Drain(media_affinity::MakeStreamKey(a_subscribe->Id(), 777));
    EXPECT_EQ(to_a->Count(), 2U);
    conference.Close();
    EXPECT_FALSE(b_publish->IsRunning());
    EXPECT_FALSE(b_subscribe->IsRunning());
}

TEST_F(SfuConference, MissingPublishRoleDoesNotFallBackToMetadataOnlyRoom)
{
    room::RoomOptions options;
    options.auto_subscribe = false;
    room::Room conference({"missing-publish", "missing-publish"}, options);
    auto a = std::make_shared<room::Participant>("a", "A");
    auto b = std::make_shared<room::Participant>("b", "B");
    ASSERT_TRUE(conference.Join(a));
    ASSERT_TRUE(conference.Join(b));
    media::TrackPublicationInfo info;
    info.sid = "metadata-camera";
    ASSERT_TRUE(conference.PublishTrack("a", std::make_shared<media::TrackPublication>(info), 11, 102));

    auto subscribe = std::make_shared<media::SfuEndpoint>(1311);
    // Even a matching physical track cannot substitute for the missing role.
    ASSERT_TRUE(subscribe->AddPublishedTrack("camera", Description(0, false, 102)));
    ASSERT_TRUE(subscribe->Start());
    ASSERT_TRUE(a->BindSubscribeSession(std::make_shared<room::ParticipantSession>(
        1311, room::ParticipantSessionRole::Subscribe, subscribe)));
    ASSERT_TRUE(a->HasMediaBinding());
    EXPECT_FALSE(a->GetPublishEndpoint());
    EXPECT_EQ(a->GetSubscribeEndpoint(), subscribe);
    info.sid = "camera";
    EXPECT_FALSE(conference.PublishTrack("a", std::make_shared<media::TrackPublication>(info), 11, 102));
    EXPECT_FALSE(a->GetPublishedTrack("camera"));
    // Both selected endpoints are null, but the source has a media binding.
    EXPECT_FALSE(conference.SubscribeTrack("b", "metadata-camera"));
    EXPECT_FALSE(b->HasSubscribedTrack("metadata-camera"));
    EXPECT_TRUE(conference.GetSubscriptionsByTrack("metadata-camera").empty());
    conference.Close();
    EXPECT_FALSE(subscribe->IsRunning());
}

TEST_F(SfuConference, MissingSubscribeRoleDoesNotFallBackToMetadataOnlyRoom)
{
    room::RoomOptions options;
    options.auto_subscribe = false;
    room::Room conference({"missing-subscribe", "missing-subscribe"}, options);
    auto a = std::make_shared<room::Participant>("a", "A");
    auto b = std::make_shared<room::Participant>("b", "B");
    auto publish = std::make_shared<media::SfuEndpoint>(1312);
    ASSERT_TRUE(publish->Start());
    ASSERT_TRUE(b->BindPublishSession(std::make_shared<room::ParticipantSession>(
        1312, room::ParticipantSessionRole::Publish, publish)));
    ASSERT_TRUE(conference.Join(a));
    ASSERT_TRUE(conference.Join(b));
    media::TrackPublicationInfo info;
    info.sid = "camera";
    ASSERT_TRUE(conference.PublishTrack("a", std::make_shared<media::TrackPublication>(info), 11, 102));
    ASSERT_TRUE(b->HasMediaBinding());
    EXPECT_EQ(b->GetPublishEndpoint(), publish);
    EXPECT_FALSE(b->GetSubscribeEndpoint());
    EXPECT_FALSE(conference.SubscribeTrack("b", "camera"));
    EXPECT_FALSE(b->HasSubscribedTrack("camera"));
    EXPECT_EQ(publish->SubscriptionCount(), 0U);
    EXPECT_TRUE(conference.GetSubscriptionsBySubscriber("b").empty());
    conference.Close();
    EXPECT_FALSE(publish->IsRunning());
}

TEST(SfuRoomCommands, MetadataOnlyRoomStillPublishesAndSubscribesWithoutMediaBindings)
{
    room::RoomOptions options;
    options.auto_subscribe = false;
    room::Room conference({"metadata-only", "metadata-only"}, options);
    auto a = std::make_shared<room::Participant>("a", "A");
    auto b = std::make_shared<room::Participant>("b", "B");
    ASSERT_TRUE(conference.Join(a));
    ASSERT_TRUE(conference.Join(b));
    EXPECT_FALSE(a->HasMediaBinding());
    EXPECT_FALSE(b->HasMediaBinding());
    media::TrackPublicationInfo info;
    info.sid = "camera";
    auto track = std::make_shared<media::TrackPublication>(info);
    ASSERT_TRUE(conference.PublishTrack("a", track, 11, 102));
    ASSERT_TRUE(conference.SubscribeTrack("b", "camera"));
    EXPECT_EQ(conference.ResolveTrackForSubscriber("b", "camera"), track);
    EXPECT_TRUE(b->HasSubscribedTrack("camera"));
    ASSERT_TRUE(conference.UnpublishTrack("camera"));
    EXPECT_FALSE(a->GetPublishedTrack("camera"));
    EXPECT_TRUE(b->GetSubscribedTrackIds().empty());
}

TEST_F(SfuConference, QueuedPacketsDoNotOutliveSubscription)
{
    auto source = std::make_shared<media::SfuEndpoint>(1007);
    auto destination = std::make_shared<media::SfuEndpoint>(1008);
    ASSERT_TRUE(source->AddPublishedTrack("camera", Description(0, false, 102)));
    ASSERT_TRUE(source->Start());
    ASSERT_TRUE(destination->Start());
    auto transport = std::make_shared<CaptureTransport>();
    Configure(destination, "camera", transport, false, 777, 96);
    ASSERT_TRUE(destination->Subscribe("camera", source, "camera"));
    auto entered = std::make_shared<std::promise<void>>();
    auto release = std::make_shared<std::promise<void>>();
    auto waiting = release->get_future().share();
    auto ready = entered->get_future();
    ASSERT_EQ(WorkerService::post_fn(POOL_MEDIA, media_affinity::MakeStreamKey(destination->Id(), 777),
        [entered, waiting] { entered->set_value(); waiting.wait(); }), 0);
    ready.wait();
    Input(source, Packet(11, 102));
    EXPECT_TRUE(destination->Unsubscribe("camera"));
    EXPECT_TRUE(destination->Subscribe("camera", source, "camera"));
    Input(source, Packet(11, 102, 2));
    release->set_value();
    Drain(media_affinity::MakeStreamKey(destination->Id(), 777));
    ASSERT_EQ(transport->Count(), 1U);
    EXPECT_EQ(media_affinity::ReadUint16BE(transport->Last().data() + 2), 2U);
}

class SfuConferenceWithByteLimit : public SfuConference
{
protected:
    static constexpr std::size_t queue_limit_bytes = 64;

    void SetUp() override
    {
        ASSERT_EQ(WorkerService::create_pool(POOL_MEDIA, 1,
            std::make_shared<utils::EndpointJobHandler>(&utils::EndpointManager::Instance()),
            128, ShardedWorkerPool::DropPolicy::DropTail, queue_limit_bytes), 0);
    }

    void TearDown() override { WorkerService::destroy_pool(POOL_MEDIA, true); }
};

TEST_F(SfuConferenceWithByteLimit, SubscriberJobsUseWorkerQueueByteBudget)
{
    auto source = std::make_shared<media::SfuEndpoint>(1009);
    auto destination = std::make_shared<media::SfuEndpoint>(1010);
    ASSERT_TRUE(source->AddPublishedTrack("camera", Description(0, false, 102)));
    ASSERT_TRUE(source->Start());
    ASSERT_TRUE(destination->Start());
    auto transport = std::make_shared<CaptureTransport>();
    Configure(destination, "camera", transport, false, 777, 96);
    ASSERT_TRUE(destination->Subscribe("camera", source, "camera"));

    const auto key = media_affinity::MakeStreamKey(destination->Id(), 777);
    BlockedMediaWorker blocked(key);
    ASSERT_EQ(blocked.posted, 0);
    ASSERT_EQ(blocked.ready.wait_for(std::chrono::seconds(2)), std::future_status::ready);
    const auto pool = WorkerService::get_pool_shared(POOL_MEDIA);
    ASSERT_NE(pool, nullptr);
    const auto before = pool->Status();

    Input(source, Packet(11, 102, 1));
    Input(source, Packet(11, 102, 2));
    const auto queued = pool->Status();
    EXPECT_EQ(queued.queue_bytes, queue_limit_bytes);
    EXPECT_EQ(queued.queue_depth, before.queue_depth + 1);
    EXPECT_EQ(queued.dropped, before.dropped + 1);

    blocked.Release();
    Drain(key);
    EXPECT_EQ(pool->Status().queue_bytes, 0U);
    ASSERT_EQ(transport->Count(), 1U);
    EXPECT_EQ(media_affinity::ReadUint16BE(transport->Last().data() + 2), 1U);
}

TEST_F(SfuConference, BothParticipantsPublishAndSubscribeWithoutCrossEndpointCalls)
{
    auto a = std::make_shared<media::SfuEndpoint>(1011);
    auto b = std::make_shared<media::SfuEndpoint>(1012);
    for (const auto& endpoint : {a, b}) {
        ASSERT_TRUE(endpoint->AddPublishedTrack("camera", Description(0, false, 102)));
        ASSERT_TRUE(endpoint->AddPublishedTrack("mic", Description(1, true, 111)));
        ASSERT_TRUE(endpoint->Start());
    }
    auto to_a = std::make_shared<CaptureTransport>();
    auto to_b = std::make_shared<CaptureTransport>();
    Configure(a, "camera", to_a, false, 777, 96);
    Configure(a, "mic", to_a, true, 778, 109);
    Configure(b, "camera", to_b, false, 779, 97);
    Configure(b, "mic", to_b, true, 780, 110);
    auto a_subscribes = std::async(std::launch::async, [&] {
        return a->Subscribe("camera", b, "camera") && a->Subscribe("mic", b, "mic");
    });
    auto b_subscribes = std::async(std::launch::async, [&] {
        return b->Subscribe("camera", a, "camera") && b->Subscribe("mic", a, "mic");
    });
    ASSERT_TRUE(a_subscribes.get());
    ASSERT_TRUE(b_subscribes.get());
    for (const auto& endpoint : {a, b}) {
        Input(endpoint, Packet(11, 102));
        Input(endpoint, Packet(22, 111));
    }
    Drain(media_affinity::MakeStreamKey(a->Id(), 777));
    Drain(media_affinity::MakeStreamKey(a->Id(), 778));
    Drain(media_affinity::MakeStreamKey(b->Id(), 779));
    Drain(media_affinity::MakeStreamKey(b->Id(), 780));
    EXPECT_EQ(to_a->Count(), 2U);
    EXPECT_EQ(to_b->Count(), 2U);
    a->Stop();
    EXPECT_EQ(a->SubscriptionCount(), 0U);
    EXPECT_EQ(b->SubscriptionCount(), 0U);
    EXPECT_EQ(b->PublishedTrackCount(), 2U);
    EXPECT_TRUE(b->IsRunning());
}

TEST_F(SfuConference, RebuildsDownstreamMidAndTwccInsteadOfCopyingUpstreamIds)
{
    auto source = std::make_shared<media::SfuEndpoint>(1009);
    auto destination = std::make_shared<media::SfuEndpoint>(1010);
    ASSERT_TRUE(source->AddPublishedTrack("camera", Description(0, false, 102), "v", 1));
    ASSERT_TRUE(source->Start());
    ASSERT_TRUE(destination->Start());
    auto transport = std::make_shared<CaptureTransport>();
    rtsp::RtpSenderTrackConfig config;
    config.local_ssrc = 777;
    config.payload_type = 96;
    config.mid = "dst";
    config.mid_extension_id = 3;
    config.transport_cc_extension_id = 5;
    config.transport_sequence_allocator = std::make_shared<media::TransportSequenceAllocator>();
    ASSERT_TRUE(destination->ConfigureSubscription("camera", config, transport, CodecId::H264));
    ASSERT_TRUE(destination->Subscribe("camera", source, "camera"));
    Input(source, Packet(11, 102, 1, "v"));
    Drain(media_affinity::MakeStreamKey(destination->Id(), 777));
    ASSERT_EQ(transport->Count(), 1U);
    const auto packet = transport->Last();
    ASSERT_GE(packet.size(), 27U);
    EXPECT_EQ(packet[16], 0x32); // MID ID 3, length 3.
    EXPECT_EQ(std::string(packet.begin() + 17, packet.begin() + 20), "dst");
    EXPECT_EQ(packet[20], 0x51); // TWCC ID 5, length 2.
    EXPECT_EQ(packet[24], 0x65); // Original payload preserved.
    Input(source, Packet(12, 102, 2, "v")); // A second encoding is not mixed into the selected one.
    Drain(media_affinity::MakeStreamKey(destination->Id(), 777));
    EXPECT_EQ(transport->Count(), 1U);
}

TEST(SfuSdpBinding, TypedWebRtcCodecsCreateRtpParametersAndMidBinding)
{
    sdp::SdpMedia media;
    media.media = "audio";
    media.mid = "a";
    media.codecs.push_back({111, "opus", 48000, 2, "minptime=10", {}});
    media.headerExtensions.push_back({1, "urn:ietf:params:rtp-hdrext:sdes:mid"});
    ::TrackInfo info;
    ASSERT_TRUE(media::BuildRtpTrackInfo(media, 2, info));
    EXPECT_EQ(info.codec_id, CodecId::OPUS);
    EXPECT_EQ(info.payload_type, 111);
    EXPECT_EQ(info.channels, 2);
    EXPECT_EQ(info.fmtp, "minptime=10");
    auto endpoint = std::make_shared<media::SfuEndpoint>(1006);
    ASSERT_TRUE(endpoint->AddPublishedTrack("mic", media, 2));
    ASSERT_TRUE(endpoint->Start());
    size_t frames = 0;
    endpoint->AddEncodedFrameCallback([&](const auto&) { ++frames; });
    Input(endpoint, Packet(22, 111, 1, "a"));
    EXPECT_EQ(frames, 1U);
}

TEST(SfuRoomCommands, SubscribeUsesTrackIdAndCloseDoesNotCreateAnotherRoom)
{
    auto manager = std::make_shared<room::RoomManager>();
    auto conference = manager->GetOrCreateRoom("conference", "test");
    auto a = std::make_shared<room::Participant>("a", "A");
    auto b = std::make_shared<room::Participant>("b", "B");
    ASSERT_TRUE(conference->Join(a));
    ASSERT_TRUE(conference->Join(b));
    media::TrackPublicationInfo info;
    info.sid = "camera";
    ASSERT_TRUE(conference->PublishTrack("a", std::make_shared<media::TrackPublication>(info), 11, 96));
    ASSERT_TRUE(conference->UnsubscribeTrack("b", "camera"));
    room::RoomCommandHandler handler(manager);
    room::RoomCommand command{};
    command.type = room::RoomCommandType::Subscribe;
    command.room_id = "conference";
    command.participant_id = "b";
    command.track_id = "camera";
    handler.Handle(command);
    EXPECT_TRUE(b->HasSubscribedTrack("camera"));
    command.type = room::RoomCommandType::Close;
    handler.Handle(command);
    handler.Handle(command);
    EXPECT_EQ(manager->FindRoom("conference"), conference);
    EXPECT_TRUE(conference->IsClosed());
    EXPECT_TRUE(b->GetSubscribedTrackIds().empty());
}
}
