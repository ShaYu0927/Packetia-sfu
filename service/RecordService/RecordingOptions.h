#ifndef PACKETIA_SERVICE_RECORDSERVICE_RECORDINGOPTIONS_H_
#define PACKETIA_SERVICE_RECORDSERVICE_RECORDINGOPTIONS_H_

#include <cstddef>
#include <cstdint>
#include <string>

namespace service {
/** @brief 配置录制文件的输出目录、分段和帧重排规则，以及录制 Worker 的资源上限。 */
struct RecordingOptions
{
    std::string directory = "recordings";             ///< 录制文件输出目录。相对路径以进程工作目录为基准。
    size_t max_queue_frames = 1024;                   ///< 全局已接收的帧数上限，包含排队和正在处理的帧。
    size_t max_queue_bytes = 64 * 1024 * 1024;        ///< 全局排队及正在处理的帧占用的内存上限，单位为字节。
    size_t max_streams = 16;                          ///< 录制调度器同时跟踪的媒体流数量上限。
    size_t max_pending_bytes = 64 * 1024 * 1024;      ///< 各录制实例合计可缓存的待写入帧字节数，用于等待轨道就绪和帧重排。
    uint64_t discovery_ms = 1000;                     ///< 从首帧到达起等待收集轨道信息的时长，单位为毫秒。
    uint64_t idle_timeout_ms = 3000;                  ///< 一路流无新帧后自动结束当前录制实例的等待时长，单位为毫秒。
    uint64_t segment_ms = 60000;                      ///< 分段目标时长，单位为毫秒。达到时长后在下一个视频关键帧切段，纯音频按音频帧切段。0 表示关闭定时切段。
    uint64_t reorder_ms = 100;                        ///< 跨轨道帧重排窗口，单位为毫秒。迟到帧的排序位置早于已处理位置时会被丢弃。
    size_t worker_count = 2;                          ///< 专用录制 Worker 的线程数。
    size_t max_stream_queue_frames = 512;             ///< 单路流已接收的帧数上限，包含排队和正在处理的帧。
    size_t max_stream_queue_bytes = 16 * 1024 * 1024; ///< 单路流排队及正在处理的帧占用的内存上限，单位为字节。
};
}

#endif // PACKETIA_SERVICE_RECORDSERVICE_RECORDINGOPTIONS_H_
