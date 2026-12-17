#pragma once

#include "NetworkStats.h"
#include "ProbeController.h"

namespace media
{
// Read-only observations. Missing or expired measurements remain unknown.
struct ControllerDiagnostics
{
    NetworkControlUpdate control;
    bool feedback_valid = false;
    bool bwe_estimate_valid = false;
    const char* feedback_source = "none";
    std::optional<uint64_t> feedback_time_ms;
    std::optional<uint64_t> twcc_time_ms;
    std::optional<double> loss_rate, rtt_ms, jitter_ms, delay_trend_ms, delay_slope;
    std::optional<uint32_t> receive_bitrate_bps;
    std::optional<BandwidthUsage> usage;
};

struct FrameBandwidthSample
{
    uint32_t ssrc;
    uint32_t rtp_timestamp;
    uint64_t size_bytes;
    int64_t first_send_us;
    int64_t last_receive_us;
    int64_t min_one_way_delay_us;
    int64_t duration_us;
    uint64_t sampled_at_ms;
    int64_t last_send_us;
    int64_t first_receive_us;
    unsigned packet_count;
    std::optional<uint64_t> recovery_started_ms;
    bool recovery_keyframe;
};

struct TransportDiagnostics
{
    uint64_t at_time_ms = 0;
    uint64_t path_epoch = 0;
    bool network_available = false;
    uint64_t sent_packets_total = 0, sent_rtp_bytes_total = 0, sent_probe_bytes_total = 0;
    uint64_t twcc_reports_total = 0, rr_reports_total = 0;
    uint64_t matched_feedback_packets_total = 0, received_feedback_packets_total = 0;
    uint64_t unmatched_twcc_packets_total = 0;
    uint64_t corrected_probe_packets_total = 0;
    uint64_t confirmed_media_received_packets_total = 0;
    uint64_t confirmed_media_lost_packets_total = 0;
    ControllerDiagnostics controller;
    std::optional<ProbePlan> active_probe;
    std::optional<ProbeResult> last_probe_result;
    std::optional<double> frame_bandwidth_bps; // 最近一次有效单帧带宽样本，单位为 bit/s。
    std::optional<FrameBandwidthSample> frame_bandwidth_sample;
};
}
