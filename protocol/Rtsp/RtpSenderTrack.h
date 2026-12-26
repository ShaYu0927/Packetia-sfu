#ifndef _RTP_SENDER_TRACKER_H_
#define _RTP_SENDER_TRACKER_H_

#include "SharedBuffer.h"
#include "PoolAllocator.h"

#include <cstdint>
#include <cstddef>
#include <vector>
#include <deque>
#include <unordered_map>
#include <functional>
#include <memory>
#include <string>
#include "IMediaTransport.h"
#include "Rtp.h"
#include "TransportSequenceAllocator.h"
#include "NetworkStats.h"
#include "Rtp/RtpRetransmissionCache.h"
#include "Rtp/RtpForwardingState.h"
#include "Rtp/RtpSenderFeedback.h"

namespace rtsp
{
struct RtpSenderTrackConfig
{
    /*
     * SSRC used by this sender track when sending RTP packets to the downstream peer.
     *
     * In an SFU/forwarding scenario, this SSRC is usually generated locally for
     * each subscriber and does not have to be the same as the upstream RTP SSRC.
     */
    uint32_t local_ssrc = 0;

    /*
     * Whether to rewrite the RTP payload type.
     *
     * false:
     *   Keep the payload type from the upstream RTP packet.
     *
     * true:
     *   Rewrite the payload type field in the RTP header to `payload_type`.
     */
    bool rewrite_payload_type = false;

    /*
     * RTP payload type used when `rewrite_payload_type` is enabled.
     *
     * Common dynamic payload types are in the range 96~127, for example H264/H265.
     */
    uint8_t payload_type = 96;

    /*
     * RTP timestamp clock rate.
     *
     * Common values:
     *   Video      : 90000
     *   Opus       : 48000
     *   PCMA/PCMU  : 8000
     *
     * For RTP packet forwarding, this field is mainly used later for RTCP Sender
     * Report, A/V synchronization, bitrate calculation, and statistics.
     */
    int sample_rate = 90000;

    /*
     * Number of RTP packets kept in the retransmission cache.
     *
     * This cache is used to handle downstream RTCP NACK feedback. When the
     * downstream peer reports lost sequence numbers, RtpSenderTrack can find
     * the corresponding RTP packets from this cache and retransmit them.
     *
     * Suggested values:
     *   0     : Disable RTP cache and NACK retransmission.
     *   512   : Default value, suitable for the first implementation.
     *   1024+ : Useful for high bitrate or weak network scenarios.
     */
    size_t rtp_cache_size = 512;

    /*
     * Minimum interval between two retransmissions of the same RTP packet.
     */
    uint64_t min_retransmit_interval_ms = 30;

    /*
     * Maximum retransmission attempts per cached RTP packet.
     */
    uint32_t max_retransmit_count = 3;

    // Deferred NACK requests contain sequence numbers only. The effective
    // queue limit is also bounded by rtp_cache_size; zero disables the queue.
    size_t max_pending_nacks = 512;
    size_t retransmit_batch_size = 64;

    /*
     * SDP 协商得到的 Transport-CC RTP Header Extension ID。
     * 0 表示禁用；当前写入器支持 RFC 8285 one-byte ID 1~14。
     */
    uint8_t transport_cc_extension_id = 0;

    // Rebuild extensions for a different RTP session. Drop upstream extension
    // IDs, write the downstream MID, then let PrepareTransportCc append TWCC.
    bool rewrite_header_extensions = false;
    uint8_t mid_extension_id = 0;
    std::string mid;

    /*
     * 当前下行 Transport 共享的 TWCC 分配器。音频、视频和 RTX Track
     * 必须注入同一个实例，不能每个 Track 单独创建。
     * Transport 提供 SendSideController 时自动使用它的 allocator；
     * 本字段仅作为自定义 Transport 未提供控制器时的依赖注入入口。
     */
    std::shared_ptr<media::TransportSequenceAllocator> transport_sequence_allocator;

    // Maximum age since the original send was accepted. 0 disables expiry;
    // tune together with the receiver's recovery budget, not the cache size.
    uint64_t max_retransmit_age_ms = 500;

    // RTX is disabled until the peer and sender support it.
    bool rtx_enabled = false;
    uint32_t rtx_ssrc = 0;
    uint8_t rtx_payload_type = 0;
    uint16_t initial_rtx_sequence = 0;
    bool sample_video_frames = false; // 记录普通 H.264 下行包用于帧带宽采样。
};

/**
 * @brief 管理一条下行 RTP 发送轨道，负责改写包头、维护重传缓存和记录发送反馈。
 * @details 配置中的 SSRC、负载类型和扩展 ID 属于下行会话。同一连接上的发送轨道共用 TWCC 序号分配器。
 *          轨道状态、回调设置和统计读取由同一个串行执行上下文管理。端点执行相关工作任务时持有运行时锁。
 */
class RtpSenderTrack : public std::enable_shared_from_this<RtpSenderTrack>
{
public:
    using Ptr = std::shared_ptr<RtpSenderTrack>;
    // 返回本端单调时间，单位为毫秒。
    using Clock = std::function<uint64_t()>;
    // 向上游请求关键帧。
    using KeyFrameRequestCallback = std::function<void()>;
    // 发送完成后报告 TWCC 序号、RTP 包标识、发送时间和包大小。
    using PacketSentCallback = std::function<void(int64_t extended_transport_sequence,
                                                  uint16_t wire_transport_sequence,
                                                  uint32_t ssrc,
                                                  uint16_t rtp_sequence,
                                                  uint64_t send_time_ms,
                                                  uint32_t size_bytes)>;
    // Enqueue tasks for later execution on this sender's serialized context.
    // Return false when posting fails. Destroying an unexecuted task permits
    // the next feedback or Tick to retry scheduling it.
    using RetransmitScheduler = std::function<bool(std::function<void()>)>;
    struct NackQueueStats
    {
        size_t pending = 0;
        uint64_t overflow_drops = 0;
        uint64_t post_failures = 0;
    };

public:
    /**
     * @brief 初始化下行发送轨道，并在传输提供控制器时登记轨道的 RTP 时钟。
     * @param config `const RtpSenderTrackConfig&` 下行 SSRC、RTP 改写规则、重传及采样配置。
     * @param transport `std::shared_ptr<IMediaTransport>` 下行媒体传输，轨道保存弱引用。
     * @param clock `Clock` 毫秒单调时钟，空回调时使用 `std::chrono::steady_clock`。
     */
    RtpSenderTrack(const RtpSenderTrackConfig& config, std::shared_ptr<IMediaTransport> transport,
                   Clock clock = {});

    /** @brief 从发送侧控制器注销本轨道的 SSRC。 */
    ~RtpSenderTrack();
    // 轨道拥有独立的转发状态和重传缓存，禁止复制。
    RtpSenderTrack(const RtpSenderTrack&) = delete;
    RtpSenderTrack& operator=(const RtpSenderTrack&) = delete;

public:
    /**
     * @brief 接收上游 RTP 包，改写为下行 RTP 包并提交给传输层。
     * @param data `const uint8_t*` 上游 RTP 包数据。
     * @param len `size_t` 包长度，单位为字节。
     * @param trace_recovery_start `bool` 标记用于 QoS 诊断的恢复关键帧首包。
     * @return `bool`，传输层接受包时返回 `true`，同时更新重传缓存和轨道计数。
     */
    bool InputRtpPacket(const uint8_t* data, size_t len, bool trace_recovery_start = false);

    /**
     * @brief 处理订阅端的 NACK，按配置同步尝试重传或将序号加入有界队列。
     * @param lost_seqs `const std::vector<uint16_t>&` 订阅端报告缺失的下行 RTP 序号。
     */
    void OnRtcpNack(const std::vector<uint16_t>& lost_seqs);

    /**
     * @brief 设置重传任务调度器，并清理此前等待重传的 NACK。
     * @details 建立共享所有权后，在轨道的串行执行上下文中设置。
     * @param scheduler `RetransmitScheduler` 将任务投递到该上下文的回调，传空时同步处理 NACK。
     */
    void SetRetransmitScheduler(RetransmitScheduler scheduler);

    /**
     * @brief 读取延迟重传队列的统计快照。
     * @return `NackQueueStats`，包括当前待处理数、累计溢出丢弃数和投递失败次数。
     */
    NackQueueStats GetNackQueueStats() const;

    /**
     * @brief 保存订阅端 RR 报告中的接收统计，并根据 LSR 和 DLSR 计算 RTT。
     * @param reporter_ssrc `uint32_t` 发送 RR 的接收端 SSRC。
     * @param media_ssrc `uint32_t` RR 统计对应的媒体 SSRC。
     * @param fraction_lost `uint8_t` 本报告区间的丢包比例，单位为 1/256。
     * @param cumulative_lost `int32_t` 累计丢包数，使用有符号值。
     * @param highest_seq `uint32_t` 接收端已收到的最高扩展 RTP 序号。
     * @param jitter `uint32_t` 包到达间隔的统计抖动，单位为 RTP 时钟刻度。
     * @param lsr `uint32_t` 接收端最近收到的 SR 的紧凑 NTP 时间戳。
     * @param dlsr `uint32_t` 从收到该 SR 到发出 RR 的间隔，单位为 1/65536 秒。
     */
    void OnRtcpReceiverReport(uint32_t reporter_ssrc,
                              uint32_t media_ssrc,
                              uint8_t fraction_lost,
                              int32_t cumulative_lost,
                              uint32_t highest_seq,
                              uint32_t jitter,
                              uint32_t lsr,
                              uint32_t dlsr);

    /** @brief 处理 PLI，通过限频检查后向上游请求关键帧。 */
    void OnRtcpPli();

    /** @brief 处理 FIR，复用 PLI 的关键帧请求和限频逻辑。 */
    void OnRtcpFir();

    /**
     * @brief 推进轨道定时任务，清理旧路径的 NACK 并尝试投递重传任务。
     * @param now_ms `uint64_t` 本端单调时间，单位为毫秒。
     */
    void Tick(uint64_t now_ms);

    /**
     * @brief 设置向上游请求关键帧的回调。
     * @param cb `KeyFrameRequestCallback` 收到 PLI 或 FIR 且通过限频时调用，传空可清除。
     */
    void SetKeyFrameRequestCallback(KeyFrameRequestCallback cb);

    /**
     * @brief 设置带 TWCC 序号的数据包发送完成回调。
     * @param cb `PacketSentCallback` 接收扩展和线上的 TWCC 序号、SSRC、RTP 序号、发送时间及包大小。
     */
    void SetPacketSentCallback(PacketSentCallback cb);

    /**
     * @brief 清理旧重传任务和缓存，并开启新的 RTP 转发分段。
     * @details 恢复后的首个媒体包接续最后提交给传输层的下行序号，包含探测 Padding 占用的序号。
     */
    void BeginDiscontinuity(bool source_changed = false);

    /**
     * @brief 构造并提交携带 TWCC 序号的纯 RTP Padding 包。
     * @param padding_bytes `size_t` RTP Padding 长度，范围为 1 到 255 字节，含末字节的长度标记。
     * @param probe_cluster_id `int` 探测轮次编号，负值表示普通 Padding。
     * @param probe_interval_ms `double` 探测包间隔，单位为毫秒，正值配合探测轮次使用。
     * @return `bool`，传输层接受该包时返回 `true`。
     */
    bool SendPadding(size_t padding_bytes, int probe_cluster_id = -1, double probe_interval_ms = 0);

    /** @return `uint32_t`，本轨道发送 RTP 时使用的下行 SSRC。 */
    uint32_t GetSsrc() const { return _config.local_ssrc; }

    /** @return `uint64_t`，传输层已接受的原始 RTP 包和 Padding 包总数。 */
    uint64_t GetPacketCount() const { return _packet_count; }

    /** @return `uint64_t`，原始 RTP 包扣除包头和扩展后的累计字节数。 */
    uint64_t GetOctetCount() const { return _octet_count; }

    /** @return `uint64_t`，本轨道处理过的 RR 报告块总数。 */
    uint64_t GetReceiverReportCount() const { return _feedback.rr_count; }

    /** @return `uint8_t`，最近一份 RR 的区间丢包比例，单位为 1/256。 */
    uint8_t GetLastRrFractionLost() const { return _feedback.fraction_lost; }

    /** @return `int32_t`，最近一份 RR 的累计丢包数。 */
    int32_t GetLastRrCumulativeLost() const { return _feedback.cumulative_lost; }

    /** @return `uint32_t`，最近一份 RR 中的最高扩展 RTP 序号。 */
    uint32_t GetLastRrHighestSeq() const { return _feedback.highest_seq; }

    /** @return `uint32_t`，最近一份 RR 的到达间隔抖动，单位为 RTP 时钟刻度。 */
    uint32_t GetLastRrJitter() const { return _feedback.jitter; }

    /** @return `uint32_t`，根据最近一份 RR 计算的 RTT，单位为毫秒。 */
    uint32_t GetRttMs() const { return _feedback.rtt_ms; }


private:
    /** @brief 队列有待处理的 NACK 时投递一个重传任务，避免重复投递。 */
    void ScheduleRetransmissions();

    /** @brief 路径版本变化时清除旧路径的 NACK，并使此前投递的任务失效。 */
    void DiscardOldPathNacks();

    /** @brief 处理一批待重传的 NACK，随后将剩余工作交还调度器。 */
    void DrainRetransmissions();

    /**
     * @brief 按下行 RTP 序号查找缓存、检查重传条件并尝试重新发送。
     * @param lost_seqs `const std::vector<uint16_t>&` 待重传的下行 RTP 序号。
     */
    void RetransmitNow(const std::vector<uint16_t>& lost_seqs);

    /**
     * @brief 解析 RTP 包头并检查版本、头部长度、扩展及 Padding 长度。
     * @param data `const uint8_t*` 原始 RTP 包数据。
     * @param len `size_t` 包长度，单位为字节。
     * @param[out] header `RtpHeader&` 解析得到的 RTP 包头。
     * @return `bool`，通过校验时返回 `true`。
     */
    bool ParseRtpHeader(const uint8_t* data, size_t len, RtpHeader& header);

    /**
     * @brief 将下行 SSRC、序号、时间戳和负载类型写入包头，保留 marker 位。
     * @param[in,out] packet `common::ByteVector&` 要改写的 RTP 包缓冲区。
     * @param in_header `const RtpHeader&` 上游包头，提供原负载类型。
     * @param out_seq `uint16_t&` 已映射的下行 RTP 序号。
     * @param out_timestamp `uint32_t&` 已映射的下行 RTP 时间戳，单位为 RTP 时钟刻度。
     * @return `bool`，包头改写成功时返回 `true`。
     */
    bool RewriteRtpPacket(common::ByteVector& packet, const RtpHeader& in_header, uint16_t& out_seq, uint32_t& out_timestamp);

    /**
     * @brief 移除上游 RTP 头扩展，并按下行协商结果写入 MID。
     * @param[in,out] packet `common::ByteVector&` 要重建头扩展的 RTP 包缓冲区。
     * @return `bool`，头扩展处理成功时返回 `true`。
     */
    bool RewriteHeaderExtensions(common::ByteVector& packet);

    /**
     * @brief 使用 RFC 8285 单字节头格式插入或更新 TWCC 扩展元素。
     * @param[in,out] packet `common::ByteVector&` 要写入 TWCC 扩展的 RTP 包缓冲区。
     * @param transport_sequence `uint16_t` 写入包头的 16 位 TWCC 序号。
     * @return `bool`，扩展写入成功时返回 `true`。
     */
    bool WriteTransportCcExtension(common::ByteVector& packet,
                                   uint16_t transport_sequence) const;

    /**
     * @brief 从连接的分配器获取 TWCC 序号并写入 RTP 头扩展。
     * @param[in,out] packet `common::ByteVector&` 待发送的 RTP 包缓冲区。
     * @param[out] sequence `media::TransportSequenceNumber&` 分配到的扩展序号和 16 位线上序号。
     * @return `bool`，写入成功或 TWCC 未启用时返回 `true`。未启用时扩展序号为 `-1`。
     */
    bool PrepareTransportCc(common::ByteVector& packet,
                            media::TransportSequenceNumber& sequence) const;

    /**
     * @brief 提交普通 RTP 或探测包，并在发送完成回调中记录 TWCC 发送历史。
     * @param packet `const common::ByteVector&` 已完成 RTP 头改写的明文包。
     * @param retransmit `bool` 当前包是否是重传包。
     * @param sequence `const media::TransportSequenceNumber&` 当前包的 TWCC 序号信息。
     * @param rtp_sequence `uint16_t` 当前下行 RTP 包的序号。
     * @param probe_cluster_id `int` 探测轮次编号，负值表示普通发送。
     * @param kind `media::MediaKind` 写入发送历史的媒体类别。
     * @param probe_interval_ms `double` 探测包间隔，单位为毫秒。
     * @param frame `std::optional<RtpVideoFrame>` 单帧带宽采样所用的可选帧标记，提供 RTP 时间戳和帧尾信息。
     * @return `bool`，传输层接受该包时返回 `true`。
     */
    bool SendRtpPacket(const common::ByteVector& packet, bool retransmit,
                       const media::TransportSequenceNumber& sequence, uint16_t rtp_sequence,
                       int probe_cluster_id = -1, media::MediaKind kind = media::MediaKind::Unknown,
                       double probe_interval_ms = 0, std::optional<RtpVideoFrame> frame = {});

    /**
     * @brief RTX 包构造接口声明，接收原始 RTP 包和 RTX 序号。
     * @param original_data `const uint8_t*` 原始 RTP 包数据。
     * @param original_size `size_t` 原始 RTP 包长，单位为字节。
     * @param rtx_sequence `uint16_t` RTX 流上的 RTP 序号。
     * @param[out] output `common::ByteVector&` 输出 RTX 包的缓冲区。
     * @return `bool`，构造结果。
     */
    bool BuildRtxPacket(const uint8_t* original_data, size_t original_size,  uint16_t rtx_sequence, common::ByteVector& output) const;

private:
     /*
     * Sender track configuration.
     *
     * It describes the downstream SSRC, payload type rewrite policy,
     * RTP clock rate, retransmission cache size, and the source track info.
     */
    RtpSenderTrackConfig _config;
    Clock _clock;
    uint64_t _last_media_ms = 0;
    uint16_t _next_rtx_sequence;
    RtpRetransmissionCache _retransmission_cache;
    RtpForwardingState _forwarding;
    RetransmitScheduler _retransmit_scheduler;
    std::vector<uint16_t> _pending_nacks;
    // A weak token coalesces notifications without getting stuck if a worker
    // queue evicts an accepted task. Resetting it invalidates old epochs.
    struct RetransmitTask {};
    std::weak_ptr<RetransmitTask> _retransmit_task;
    uint64_t _nack_overflow_drops = 0;
    uint64_t _nack_post_failures = 0;
    uint64_t _nack_path_epoch = 0;

    /*
     * Underlying media transport.
     *
     * The session owns the transport. Keeping a weak reference prevents this
     * track from extending the connection lifetime and avoids dangling raw
     * pointers when the session is closed first.
     */
    std::weak_ptr<IMediaTransport> _transport;
    std::shared_ptr<media::SendSideController> _send_controller;

    /*
     * Number of RTP packets successfully sent by this sender track.
     *
     * This value can be used later for RTCP Sender Report.
     */
    uint64_t _packet_count = 0;

    /*
     * Number of RTP payload bytes or packet bytes sent by this sender track.
     *
     * Note:
     *   For strict RTCP Sender Report, this should usually count RTP payload
     *   octets, not the full RTP packet size.
     */
    uint64_t _octet_count = 0;

    /*
     * Last tick timestamp in milliseconds.
     *
     * Used by periodic tasks such as RTCP Sender Report, pacer driving,
     * statistics update, or congestion control.
     */
    uint64_t _last_tick_ms = 0;

    RtpSenderFeedback _feedback;

    /*
     * Callback used to request an upstream key frame.
     *
     * It is triggered when the downstream peer sends RTCP PLI or FIR.
     * Usually only meaningful for video tracks.
     */
    KeyFrameRequestCallback _keyframe_cb;
    PacketSentCallback      _packet_sent_cb;
};



}


#endif /* _RTP_SENDER_TRACKER_H_ */
