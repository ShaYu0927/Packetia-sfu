#pragma once

#include "bwe/PacketGroupObserver.h"

#include <map>
#include <optional>

namespace media
{
/** @brief 描述一次下行视频恢复探测的请求，包含路径标识和带宽需求。 */
struct ProbeRequest
{
    uint64_t now_ms = 0;                         ///< 发起请求时的本地单调时钟，单位为 ms。
    uint64_t path_epoch = 0;                     ///< 当前网络路径的代次，用于识别旧路径上的请求。
    uint64_t active_bitrate_bps = 0;             ///< 当前正在转发的媒体总码率，单位为 bit/s。
    uint32_t candidate_bitrate_bps = 0;          ///< 待恢复视频轨道的码率需求，单位为 bit/s。
    std::optional<uint64_t> required_budget_bps; ///< 恢复视频并维持在发媒体所需的最低连接码率，单位为 bit/s。
};

/** @brief 汇总探测请求、连接码率约束和带宽估计，供探测控制器制定计划。 */
struct ProbeContext
{
    ProbeRequest request;                               ///< 本轮探测请求。
    BitrateConstraints constraints;                     ///< 连接的最小、起始和最大码率约束。
    uint32_t target_bitrate_bps = 0;                    ///< 当前拥塞控制器给出的目标码率，单位为 bit/s。
    uint32_t rtt_ms = 0;                                ///< 当前连接的往返时延估计，单位为 ms。
    std::optional<BweResult> bandwidth_estimate;        ///< 最近一次带宽估计，包含带宽使用状态和丢包率。
    std::optional<uint64_t> bandwidth_estimate_time_ms; ///< 产生该估计的 TWCC 反馈的本地接收时间，单位为 ms。
    uint32_t pre_drop_bitrate_bps = 0;                  ///< 跌前码率估计，单位为 bit/s，0 表示无可用估计。
};

/**
 * @brief 描述一轮下行带宽探测的发送速率、时长、字节额度和轮次标识。
 */
struct ProbePlan
{
    uint32_t bitrate_bps = 0;         ///< 额外 RTP Padding 的发送速率，单位为 bit/s。
    uint32_t duration_ms = 0;         ///< 本轮计划投递 Padding 的时长，单位为毫秒。
    uint64_t max_bytes = 0;           ///< 本轮 Padding 的最大投递额度，按记账字节计算。
    int cluster_id = -1;              ///< 启动时分配的轮次 ID，在同一传输连接内唯一。
    uint64_t generation = 0;         ///< 探测代次，用于识别控制器重置前的旧计划。
    uint32_t pacing_bitrate_bps = 0; ///< 探测期间的总发送速率，包含在发媒体和 Padding。
    bool recovery_check = false;     ///< 为 true 时，本轮是用于判断链路是否回暖的小探测。
    bool recovery_followup = false;  ///< 为 true 时，上一轮已测得可用带宽，本轮继续探测恢复预算。
};

enum class ProbeDecisionReason
{
    Unspecified,             // 默认值，尚未给出具体决策原因。
    Planned,                 // 通过启动条件检查，或已生成探测计划。
    InProgress,              // 当前连接已有一轮探测在进行。
    CoolingDown,             // 上轮探测的冷却期尚未结束，或当前时间早于上轮结束时间。
    Congested,               // 最近的带宽估计显示过载、丢包率无效，或丢包率超过阈值。
    NoDemand,                // 候选轨道的码率需求为零。
    NoHeadroom,              // 当前媒体码率已达到本轮允许的总码率，无法加入 Padding。
    RecoveryExceedsMaximum,  // 恢复轨道所需的连接预算超过配置的最大码率。
    TooSmall,                // 本轮允许发送的 Padding 字节数低于有效探测所需的最小值。
    NetworkUnavailable,      // 当前连接的网络不可用。
    StalePath,               // 请求中的路径代次与当前连接的路径代次不一致。
};

const char* ToString(ProbeDecisionReason reason);

struct ProbeDecision
{
    bool handled = false;                                           // 为 false 时由调用方使用兼容探测策略。
    std::optional<ProbePlan> plan;                                  // 本轮要执行的探测计划。handled 为 true 且无计划时，本次跳过探测。
    ProbeDecisionReason reason = ProbeDecisionReason::Unspecified;  // 生成计划或跳过探测的原因。
};

enum class ProbeEventType
{
    Started,   // 开始执行探测计划。
    Finished,  // 探测执行期结束，控制器根据已收到及后续的 TWCC 反馈结算。
    Aborted,   // 执行提前中止，例如轨道已恢复或连接路径已变化。
};

struct ProbeEvent
{
    ProbeEventType type = ProbeEventType::Started;  // 探测执行的事件类型。
    ProbePlan plan;                                 // 事件所属的探测计划，包含轮次编号和探测代次。
    uint64_t path_epoch = 0;                        // 探测启动时的连接路径代次。
    uint64_t at_time_ms = 0;                        // 事件发生时的本地单调时间，单位为毫秒。
    uint64_t accounted_bytes = 0;                   // 已接受入队的 Padding 记账字节数，包含预留的头部和加密开销。
};

enum class ProbeOutcome
{
    Succeeded,     // 反馈满足判定条件，得到本轮带宽估计。
    Inconclusive,  // 实际发送速率过低，无法用本轮结果估计带宽。
    Congested,     // 丢包、到达跨度或当前带宽估计触发本轮的拥塞判定。
    TimedOut,      // 到达探测和反馈等待的总期限，仍未得出结果。
    Aborted,       // 执行被取消，或检测到本地时间倒退。
};

enum class ProbeResultReason
{
    Unspecified,                 // 默认值，未附带具体判定原因。
    BandwidthOveruse,            // 带宽估计器报告过载。
    BandwidthLoss,               // 带宽估计器给出的丢包率为非有限值。
    FeedbackLoss,                // 本轮匹配到的媒体和 Padding 反馈合计丢包超限。
    PaddingLoss,                 // 本轮 Padding 反馈的丢包超限。
    PaddingArrivalSpan,          // Padding 的接收跨度比发送跨度长，差值超过阈值。
    MediaAndPaddingArrivalSpan,  // 合计媒体和 Padding 后，接收跨度比发送跨度长，差值超过阈值。
    LowSendRate,                 // 本轮 Padding 的实际发送速率低于计划速率的最低比例。
};

// 返回供 QoS 日志使用的原因字符串，未指定原因时返回 nullptr。
const char* ToString(ProbeResultReason reason);

// 记录触发本轮结论的观测数据。可选字段由对应的判定分支填写。
struct ProbeResultEvidence
{
    ProbeResultReason reason = ProbeResultReason::Unspecified;  // 触发本轮结论的具体原因。
    std::optional<size_t> packets;                              // 该次判定纳入统计的反馈包数。
    std::optional<size_t> lost;                                 // 上述包中被反馈报缺的包数。
    std::optional<uint64_t> send_span_ms;                       // 该次判定所用包的首尾发送时间差，单位为毫秒。
    std::optional<uint64_t> receive_span_ms;                    // 该次判定所用包的首尾接收时间差，单位为毫秒。
    std::optional<double> bandwidth_loss_rate;                  // 判定时带宽估计器给出的有限丢包率，0.05 表示 5%。
};

struct ProbeResult
{
    int cluster_id = -1;                                // 本轮探测的编号，-1 表示未分配。
    uint64_t generation = 0;                            // 本轮所属的探测代次，用于识别过期结果。
    ProbeOutcome outcome = ProbeOutcome::Inconclusive;  // 本轮探测的最终结论。
    uint32_t capacity_bps = 0;                          // 成功时测得的带宽估计，单位为 bit/s。
    uint64_t at_time_ms = 0;                            // 得出结论时的本地单调时间，单位为毫秒。
    ProbeResultEvidence evidence{};                     // 得出该结论所用的原因和观测数据。
};

// Transport-owned; called under the SendSideController mutex, without I/O or callbacks.
class IProbeController
{
public:
    virtual ~IProbeController() = default;
    virtual ProbeDecision OnProcessInterval(const ProbeContext& context) = 0;
    virtual void OnFeedback(const TransportFeedback& feedback,
                            const PacketGroupObservation& groups, const BweResult& estimate) = 0;
    virtual void OnProbeEvent(const ProbeEvent& event) = 0;
    virtual void Reset() = 0;
    virtual void OnTime(uint64_t) {}
    virtual std::optional<ProbeResult> TakeResult() { return std::nullopt; }
};

/** @brief 为下行连接制定 Padding 探测计划，管理探测冷却，并根据 TWCC 反馈评估带宽。 */
class ProbeController final : public IProbeController
{
public:
    /** @brief 使用默认配置创建探测控制器。 */
    ProbeController() = default;

    /** @brief 按指定上限创建探测控制器，总码率包含媒体和 Padding，单位为 bit/s。 */
    explicit ProbeController(uint32_t max_total_probe_bps)
        : max_total_probe_bps_(max_total_probe_bps) {}

    /** @brief 处理探测超时，检查启动条件，并在允许时生成本轮探测计划。 */
    ProbeDecision OnProcessInterval(const ProbeContext& context) override;

    /**
     * @brief 将本批 TWCC 反馈归入当前探测轮次，检查是否需要提前结束或结算带宽。
     * @param feedback const TransportFeedback&，包含已匹配发送历史的包反馈和本地接收时间。
     * @param groups const PacketGroupObservation&，探测接口传入的包分组观测，此实现暂无读取。
     * @param estimate const BweResult&，当前带宽估计，用于判断是否过载、丢包率是否有效。
     */
    void OnFeedback(const TransportFeedback& feedback,
                    const PacketGroupObservation& groups, const BweResult& estimate) override;

    /** @brief 处理探测的启动、执行结束和取消事件，更新当前轮次的状态。 */
    void OnProbeEvent(const ProbeEvent& event) override;

    /** @brief 清理当前轮次、待取结果和上轮结束时间，恢复默认计时参数。 */
    void Reset() override;

    /** @brief 检查本地时钟是否倒退，或本轮是否已超过探测和反馈的总期限。 */
    void OnTime(uint64_t now_ms) override;

    /** @brief 取出并清除已结算的探测结果，无结果时返回 std::nullopt。 */
    std::optional<ProbeResult> TakeResult() override;

private:
    static constexpr uint32_t kBaseProbeDurationMs = 200;
    static constexpr uint32_t kBaseCooldownMs = 3000;

    struct ProbeReceipt
    {
        PacketFeedback packet;
        uint64_t first_reported_ms;
    };

    struct Cluster
    {
        ProbePlan plan;
        uint64_t started_ms = 0;
        std::optional<uint64_t> finished_ms;
        uint64_t accounted_bytes = 0;
        uint32_t feedback_wait_ms = 1000;
        std::optional<uint64_t> next_loss_confirmation_ms;
        std::map<int64_t, ProbeReceipt> packets;
    };

    /** @brief 检查活跃探测、冷却、恢复需求、连接码率上限和近期拥塞状态。 */
    ProbeDecisionReason CheckStartConditions(const ProbeContext& context, bool recovery_followup) const;

    /** @brief 查询按上一轮启动时间计算的冷却期是否仍在生效。 */
    bool InCooldown(uint64_t now_ms) const;

    /** @brief 判断冷却期间是否满足提前发起恢复探测的条件。 */
    bool CanStartRecoveryProbe(const ProbeContext& context) const;

    /** @brief 判断上一轮成功结果能否为仍暂停的轨道触发下一轮探测。 */
    bool CanContinueRecovery(const ProbeContext& context) const;

    /** @brief 根据恢复预算、当前媒体码率和码率上限计算 Padding 速率、时长和字节预算。 */
    ProbeDecision BuildPlan(const ProbeContext& context, bool recovery_check, bool recovery_followup) const;

    /** @brief 根据本轮反馈判断是否提前结束探测，或在反馈充足时计算带宽。 */
    void Evaluate(uint64_t now_ms);

    /** @brief 保存本轮结论和判定依据，清理活动轮次并设置下一轮的冷却时间。 */
    void Complete(ProbeOutcome outcome, uint64_t now_ms, uint32_t capacity_bps = 0,
                  ProbeResultEvidence evidence = {});
    const uint32_t max_total_probe_bps_ = 0;
    std::optional<Cluster> cluster_;
    std::optional<ProbeResult> result_;
    std::optional<uint64_t> cooldown_started_ms_;
    uint32_t cooldown_ms_ = kBaseCooldownMs;
    uint32_t probe_duration_ms_ = kBaseProbeDurationMs;
    uint32_t feedback_wait_ms_ = 1000;

    struct SuccessfulProbe
    {
        uint64_t completed_ms;
        uint32_t capacity_bps;
    };
    std::optional<SuccessfulProbe> last_successful_probe_;
    uint32_t recovery_followups_ = 0;
    bool last_probe_congested_ = false;
    bool early_probe_started_ = false;
    std::optional<uint64_t> recovery_signal_ms_;
    std::optional<double> previous_delay_trend_ms_;
};
}
