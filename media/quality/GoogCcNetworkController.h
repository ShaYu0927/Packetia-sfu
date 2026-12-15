#ifndef PACKETIA_MEDIA_QUALITY_GOOG_CC_NETWORK_CONTROLLER_H_
#define PACKETIA_MEDIA_QUALITY_GOOG_CC_NETWORK_CONTROLLER_H_

#include "NetworkController.h"
#include "NetworkControllerInterface.h"
#include "TransportBweController.h"
#include "TransportDiagnostics.h"
#include <optional>

namespace media
{

/**
 * @brief 管理下行连接的拥塞控制，根据网络反馈和探测结果更新目标码率与 Pacer 发送速率。
 *
 * TransportBweController combines grouped WebRTC trendline detection, legacy
 * per-packet fallback, receive-rate estimation and RemoteBitrateController.
 * NetworkController generates policy and pacing suggestions. Grouping and
 * probing can be injected independently. This is not the complete libwebrtc GCC;
 * RTCP parsing and packet transmission remain outside this class.
 */
class GoogCcNetworkController final : public INetworkController
{
public:
    /**
     * @brief 初始化连接的带宽估计器、探测器和发送控制策略。
     * @param config const NetworkControllerConfig&，包含初始网络状态、码率约束、反馈超时和可选算法工厂。
     * @throws std::invalid_argument 反馈超时配置为 0 时抛出。
     */
    explicit GoogCcNetworkController(const NetworkControllerConfig& config = {});

    /**
     * @brief 更新连接的网络可用状态，在网络断开时清理反馈和探测状态。
     * @param msg const NetworkAvailability&，包含当前网络是否可用。
     * @return NetworkControlUpdate，当前控制输出。断开时返回清理后的空更新。
     */
    NetworkControlUpdate OnNetworkAvailability(const NetworkAvailability& msg) override;

    /**
     * @brief 应用新路径的码率约束，重置旧路径的估计并递增探测代次。
     * @param msg const NetworkRouteChange&，包含路径变更时的新码率约束。
     * @return NetworkControlUpdate，等待新路径反馈时的空更新。
     */
    NetworkControlUpdate OnNetworkRouteChange(const NetworkRouteChange& msg) override;

    /**
     * @brief 处理反馈过期和探测计时，并记录本次定时推进产生的探测结果。
     * @param msg const ProcessInterval&，包含本次处理的单调时钟时间，单位为毫秒。
     * @return NetworkControlUpdate，当前控制输出的快照。
     */
    NetworkControlUpdate OnProcessInterval(const ProcessInterval& msg) override;

    /**
     * @brief 更新 RTT 样本，并在已有网络反馈时重新计算发送策略。
     * @param msg const RoundTripTimeUpdate&，包含 RTT 样本及其采样时间，单位均为毫秒。
     * @return NetworkControlUpdate，更新后的控制输出。网络不可用或尚无网络反馈时返回空更新。
     */
    NetworkControlUpdate OnRoundTripTimeUpdate(const RoundTripTimeUpdate& msg) override;

    /**
     * @brief 根据已匹配的 TWCC 包反馈和确认丢包更新带宽估计，并应用可用的探测结果。
     * @param msg const TransportPacketsFeedbackMessage&，包含包反馈、可选的确认丢包统计和探测包补报。
     * @return NetworkControlUpdate，包含目标码率和 Pacer 配置的控制输出。缺少可用输入时返回空更新。
     */
    NetworkControlUpdate OnTransportPacketsFeedback(const TransportPacketsFeedbackMessage& msg) override;

    /**
     * @brief 根据接收端汇总反馈更新发送策略，并将当前估计切换到汇总反馈路径。
     * @param feedback const WeakNetFeedback&，包含丢包率、RTT、抖动等弱网指标。
     * @return NetworkControlUpdate，更新后的控制输出。网络不可用时返回空更新。
     */
    NetworkControlUpdate OnReceiverFeedback(const WeakNetFeedback& feedback) override;

    /**
     * @brief 读取最近的控制输出，并附上指定时间的平滑网络统计。
     * @param at_time_ms uint64_t，查询的单调时钟时间，单位为毫秒。传 0 时使用最近一次反馈时间。
     * @return NetworkControlUpdate，当前控制输出的快照。网络不可用时返回空更新。
     */
    NetworkControlUpdate GetNetworkState(uint64_t at_time_ms) const override;

    /**
     * @brief 根据当前码率、RTT 和视频恢复需求，向探测器申请一轮 Padding 探测。
     * @param request const ProbeRequest&，包含请求时间、路径代次、媒体占用和候选轨道的带宽需求。
     * @return ProbeDecision，包含带有当前探测代次的计划，或本次跳过探测的原因。
     */
    ProbeDecision GetProbeDecision(const ProbeRequest& request);

    /**
     * @brief 处理当前代次的探测事件，并在成功结算且已有带宽估计时更新发送决策。
     * @param event const ProbeEvent&，包含探测计划、启动或结束状态、路径代次和记账字节数。
     * @return NetworkControlUpdate，采用探测结果后的控制输出。事件未产生新决策时返回空更新。
     */
    NetworkControlUpdate OnProbeEvent(const ProbeEvent& event);

    /**
     * @brief 查询最近一次结算的探测结果。
     * @return std::optional<ProbeResult>，包含成功、拥塞、超时等结论。尚无结果时返回 std::nullopt。
     */
    std::optional<ProbeResult> LastProbeResult() const { return last_probe_result_; }

    /** @brief 查询当前代次内成功结算且当前 TWCC 仍显示链路正常的探测结果。 */
    std::optional<ProbeResult> RecoveryProbeResult() const;

    /**
     * @brief 读取反馈有效期、带宽估计和拥塞状态等诊断信息。
     * @param now_ms uint64_t，查询的单调时钟时间，单位为毫秒。
     * @return ControllerDiagnostics，当前连接的诊断快照。
     */
    ControllerDiagnostics GetDiagnostics(uint64_t now_ms) const;

    /**
     * @brief 读取当前探测代次，用于识别重置前的探测计划和事件。
     * @return uint64_t，当前探测代次。
     */
    uint64_t ProbeGeneration() const { return probe_generation_; }

private:
    /** @brief 构造用于表示本次无控制动作的空更新。 */
    NetworkControlUpdate EmptyUpdate() const;

    /**
     * @brief 检查常规反馈与 TWCC 的时效，重置过期反馈对应的估计和探测状态。
     * @param now_ms uint64_t，当前单调时钟时间，单位为毫秒。
     */
    void ExpireFeedback(uint64_t now_ms);

    /** @brief 清理反馈、统计、带宽估计和控制输出，并递增探测代次。 */
    void ResetFeedback();

    // 网络不可用时不推进估计，恢复后等待新路径反馈。
    bool network_available_ = true;
    BitrateConstraints bitrate_;
    uint64_t feedback_timeout_ms_;
    std::optional<uint64_t> last_feedback_time_ms_;
    std::optional<uint64_t> last_twcc_time_ms_;

    // 最近一次 RR/弱网汇总反馈；TWCC 和 RTT 更新会补充这份状态。
    WeakNetFeedback latest_feedback_;
    bool has_feedback_ = false;

    // 最近一次有效输出，供状态查询和周期处理使用。
    NetworkControlUpdate latest_update_;

    // 当前项目已有的包级时延带宽估计器，未来可替换为 DelayBasedBwe。
    TransportBweController delay_bwe_;
    std::optional<BweResult> latest_bwe_;

    // 当前项目已有的控制策略层，未来承接 loss based 与 pushback 融合。
    NetworkController policy_;
    NetworkStatsCollector stats_;
    std::unique_ptr<IProbeController> probe_controller_;
    uint64_t probe_generation_ = 1;
    std::optional<ProbeResult> last_probe_result_;
};

}

#endif /* PACKETIA_MEDIA_QUALITY_GOOG_CC_NETWORK_CONTROLLER_H_ */
