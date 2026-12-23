#include "DownlinkBandwidthAllocator.h"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <unordered_set>

namespace media
{
namespace
{
constexpr uint64_t kProbeResumeDelayMs = 300;
constexpr uint64_t kRecoveryProbeMaxAgeMs = 1000;
}

/**
 * @brief 使用指定的预算比例、恢复余量和等待时间初始化下行带宽分配器。
 * @param config Config，包含可用预算比例、恢复余量、暂停和恢复等待时间及反馈有效期。
 * @throws std::invalid_argument 可用比例超出 1% 至 100%、恢复余量超过 100% 或反馈有效期为 0 时抛出。
 */
DownlinkBandwidthAllocator::DownlinkBandwidthAllocator(Config config) : config_(config)
{
    if (!config.usable_percent || config.usable_percent > 100 ||
        config.resume_margin_percent > 100 || !config.feedback_timeout_ms)
        throw std::invalid_argument("invalid downlink allocation config");
}

/**
 * @brief 计算一条暂停视频恢复时需要预留的码率，包含配置的恢复余量。
 * @param required_bps uint32_t，视频轨道的实际码率需求，单位为 bit/s。
 * @return uint64_t，加入恢复余量后的试分配码率，单位为 bit/s。
 */
uint64_t DownlinkBandwidthAllocator::ResumeCostBps(uint32_t required_bps) const
{
    return static_cast<uint64_t>(required_bps) * (100 + config_.resume_margin_percent) / 100;
}

/**
 * @brief 反推维持在发媒体并恢复一条暂停视频所需的最低连接目标码率。
 * @param active_bps uint64_t，当前在发媒体的码率之和，单位为 bit/s。
 * @param candidate_bps uint32_t，候选视频的实际码率需求，单位为 bit/s。
 * @return std::optional<uint64_t>，向上取整后的连接目标码率。候选码率未知或计算溢出时返回 std::nullopt。
 */
std::optional<uint64_t> DownlinkBandwidthAllocator::RequiredBudgetToResume(uint64_t active_bps, uint32_t candidate_bps) const
{
    if (!candidate_bps) return std::nullopt;
    const uint64_t resume_cost = ResumeCostBps(candidate_bps);
    constexpr uint64_t maximum = std::numeric_limits<uint64_t>::max();
    if (active_bps > maximum - resume_cost) return std::nullopt;

    const uint64_t required_usable_bps = active_bps + resume_cost;
    // 将商和余数分开计算，避免直接乘以 100 溢出，并向上取整到足够的连接目标码率。
    const uint64_t whole        = required_usable_bps / config_.usable_percent;
    const uint64_t remainder    = required_usable_bps % config_.usable_percent;
    const uint64_t fraction     = (remainder * 100 + config_.usable_percent - 1) / config_.usable_percent;
    if (whole > (maximum - fraction) / 100) return std::nullopt;
    return whole * 100 + fraction;
}

/**
 * @brief 按准备、试分配、提交的顺序计算每条下行轨道的转发许可。
 * @param budget const DownlinkBandwidthBudget&，当前连接的带宽估计及其路径代次和采样时间。
 * @param demands const std::vector<DownlinkDemand>&，本轮参与分配的轨道需求。
 * @param now_ms uint64_t，当前单调时钟时间，单位为毫秒。
 * @return std::vector<DownlinkAllocation>，按输入轨道顺序返回转发许可、已分配码率和码率变化量。
 */
std::vector<DownlinkAllocation> DownlinkBandwidthAllocator::Allocate(
    const DownlinkBandwidthBudget& budget, const std::vector<DownlinkDemand>& demands, uint64_t now_ms)
{
    const bool path_changed = epoch_ != budget.path_epoch;
    epoch_ = budget.path_epoch;
    const bool budget_valid = IsBudgetValid(budget, now_ms);
    // 路径切换或反馈过期时，丢弃基于旧预算开始的暂停或恢复计时。
    const bool reset_pending = path_changed || !budget_valid;

    auto plans = Prepare(demands, reset_pending);

    const uint64_t usable_bps = static_cast<uint64_t>(budget.target_bps) * config_.usable_percent / 100;
    std::vector<AllocationPlan*> videos;
    if (budget_valid)
    {
        videos = ProvisionalAllocate(plans, usable_bps);
    }

    const bool recent_probe = budget_valid && budget.recovery_probe &&
        now_ms >= budget.recovery_probe->completed_at_ms &&
        now_ms - budget.recovery_probe->completed_at_ms <= kRecoveryProbeMaxAgeMs &&
        now_ms - budget.measured_at_ms <= kProbeResumeDelayMs;
    return Commit(plans, videos, usable_bps, budget_valid, now_ms,
        recent_probe ? budget.recovery_probe : std::nullopt);
}

/**
 * @brief 检查当前网络和带宽估计是否允许推进视频暂停或恢复。
 * @param budget const DownlinkBandwidthBudget&，连接的可用状态和带时间戳的目标码率。
 * @param now_ms uint64_t，当前单调时钟时间，单位为毫秒。
 * @return bool，网络可用且目标码率有效、非零并处于反馈有效期内时返回 true。
 */
bool DownlinkBandwidthAllocator::IsBudgetValid(const DownlinkBandwidthBudget& budget, uint64_t now_ms) const
{
    if (!budget.network_available)
        return false;

    if (!budget.estimate_valid || budget.target_bps == 0)
        return false;

    // 先检查时间顺序，避免无符号减法下溢。
    if (now_ms < budget.measured_at_ms)
        return false;

    const uint64_t budget_age_ms = now_ms - budget.measured_at_ms;
    return budget_age_ms <= config_.feedback_timeout_ms;
}

/**
 * @brief 为本轮需求建立临时计划，清理已移除轨道的分配状态。
 * @param demands const std::vector<DownlinkDemand>&，本轮参与分配的轨道需求。
 * @param reset_pending bool，是否清除已开始的暂停或恢复计时。
 * @return std::vector<AllocationPlan>，引用输入需求和轨道状态的临时计划。
 */
std::vector<DownlinkBandwidthAllocator::AllocationPlan> DownlinkBandwidthAllocator::Prepare(
    const std::vector<DownlinkDemand>& demands, bool reset_pending)
{
    std::unordered_set<std::string> present;
    present.reserve(demands.size());
    std::vector<AllocationPlan> plans;
    plans.reserve(demands.size());
    for (const auto& demand : demands)
    {
        present.insert(demand.id);
        auto& slot = slots_[demand.id];
        if (reset_pending || !demand.eligible) slot.pending = false;
        plans.push_back({&demand, &slot, slot.allowed});
        plans.back().committed_layer = demand.current_layer;
    }
    for (auto it = slots_.begin(); it != slots_.end();)
        if (!present.count(it->first)) it = slots_.erase(it); else ++it;
    return plans;
}

/**
 * @brief 先预留音频码率，再按优先级为视频试分配剩余预算。
 * @param plans std::vector<AllocationPlan>&，在其中记录各轨道本轮期望的转发状态和预留码率。
 * @param usable_bps uint64_t，按可用比例折算后的连接预算，单位为 bit/s。
 * @return std::vector<AllocationPlan*>，指向 plans 中参与试分配的视频，按分配顺序排列。
 */
std::vector<DownlinkBandwidthAllocator::AllocationPlan*> DownlinkBandwidthAllocator::ProvisionalAllocate(
    std::vector<AllocationPlan>& plans, uint64_t usable_bps) const
{
    uint64_t remaining = usable_bps;
    std::vector<AllocationPlan*> videos;
    videos.reserve(plans.size());
    for (auto& plan : plans)
    {
        const auto& demand = *plan.demand;
        if (!demand.eligible) continue;
        if (demand.audio)
        {
            // 优先分配的轨道先占用预算，剩余预算扣至零为止。
            plan.wanted = true;
            plan.reserved_bps = demand.required_bps;
            remaining -= std::min(remaining, plan.reserved_bps);
        }
        else videos.push_back(&plan);
    }
    // 优先级相同时先保留已放行的视频，再按订阅 ID 排序以稳定分配顺序。
    std::sort(videos.begin(), videos.end(), [](const auto* a, const auto* b) {
        if (a->demand->priority != b->demand->priority) return a->demand->priority > b->demand->priority;
        if (a->slot->allowed != b->slot->allowed) return a->slot->allowed;
        return a->demand->id < b->demand->id;
    });
    for (auto* plan : videos)
    {
        // 从最高层开始试配，升层和暂停后恢复都需预留余量。
        const auto& demand = *plan->demand;
        plan->wanted = false;
        for (size_t count = std::max<size_t>(1, demand.layer_bps.size()); count > 0; --count)
        {
            const auto layer = count - 1;
            const auto rate = demand.Rate(layer);
            const bool increasing = !plan->slot->allowed || layer > demand.current_layer;
            const uint64_t cost = increasing ? ResumeCostBps(rate) : rate;
            if (!cost || cost > remaining) continue;
            plan->wanted = true;
            plan->target_layer = layer;
            plan->reserved_bps = cost;
            remaining -= cost;
            break;
        }
    }
    return videos;
}

/**
 * @brief 按暂停和恢复等待时间提交转发许可，并核对可用于恢复视频的剩余预算。
 * @param plans std::vector<AllocationPlan>&，包含每条轨道的试分配结果及持久状态引用。
 * @param videos const std::vector<AllocationPlan*>&，按试分配顺序排列的视频计划。
 * @param usable_bps uint64_t，按可用比例折算后的连接预算，单位为 bit/s。
 * @param valid bool，当前预算有效时允许推进视频的暂停和恢复状态。
 * @param now_ms uint64_t，当前单调时钟时间，单位为毫秒。
 * @param recovery_probe const std::optional<DownlinkRecoveryProbe>&，可用于缩短恢复等待的近期探测结果。
 * @return std::vector<DownlinkAllocation>，按输入顺序返回各轨道的提交结果。
 */
std::vector<DownlinkAllocation> DownlinkBandwidthAllocator::Commit(
    std::vector<AllocationPlan>& plans, const std::vector<AllocationPlan*>& videos,
    uint64_t usable_bps, bool valid, uint64_t now_ms,
    const std::optional<DownlinkRecoveryProbe>& recovery_probe)
{
    for (auto& plan : plans)
    {
        const auto& demand = *plan.demand;
        auto& slot = *plan.slot;
        if (!demand.eligible) continue;
        if (demand.audio)
        {
            slot.allowed = true;
            slot.pending = false;
            continue;
        }
        if (!valid) continue; // 反馈失效期间保留已提交的视频转发状态。
        if (plan.wanted == slot.allowed && (!plan.wanted || plan.target_layer == demand.current_layer))
        {
            slot.pending = false;
            continue;
        }
        const auto target = plan.wanted ? std::optional<size_t>(plan.target_layer) : std::nullopt;
        // 期望状态首次变化或时钟回退时，重新开始暂停或恢复计时。
        if (!slot.pending || target != slot.pending_layer || now_ms < slot.since_ms)
        {
            slot.pending = true;
            slot.pending_layer = target;
            slot.since_ms = now_ms;
        }
        const bool increasing = plan.wanted && (!slot.allowed || plan.target_layer > demand.current_layer);
        const auto delay = increasing ? config_.resume_delay_ms : config_.pause_delay_ms;
        if (now_ms - slot.since_ms >= delay)
        {
            if (increasing) plan.resume_ready = true;
            else
            {
                slot.allowed = plan.wanted;
                if (slot.allowed) plan.committed_layer = plan.target_layer;
                slot.pending = false;
            }
        }
    }

    // 试分配可能已经用到计划暂停的视频预算。提交时先扣除仍在转发的轨道占用，再尝试恢复。
    uint64_t available = usable_bps;
    uint64_t probed_available = recovery_probe ?
        uint64_t{recovery_probe->capacity_bps} * config_.usable_percent / 100 : 0;
    for (const auto& plan : plans)
    {
        if (plan.demand->eligible && plan.slot->allowed)
        {
            const auto rate = plan.demand->Rate(plan.committed_layer);
            available -= std::min<uint64_t>(available, rate);
            probed_available -= std::min<uint64_t>(probed_available, rate);
        }
    }
    for (auto* plan : videos)
    {
        if (!plan->wanted || !plan->slot->pending) continue;
        // 已在转发的低层已扣过一次，升层只扣新增预算。
        const uint64_t current = plan->slot->allowed ? plan->demand->required_bps : 0;
        const auto extra = plan->reserved_bps - std::min(current, plan->reserved_bps);
        if (extra > available) continue;
        // 快速恢复同时受当前分配预算和实测探测带宽约束。
        const bool probe_resume_ready = recovery_probe && !plan->slot->allowed &&
            plan->reserved_bps <= probed_available &&
            now_ms - std::max(plan->slot->since_ms, recovery_probe->completed_at_ms) >= kProbeResumeDelayMs;
        if (!plan->resume_ready && !probe_resume_ready) continue;

        available -= extra;
        probed_available -= std::min(probed_available, extra);
        plan->committed_layer = plan->target_layer;
        plan->resumed_after_probe = !plan->resume_ready;
        plan->slot->allowed = true;
        plan->slot->pending = false;
    }

    std::vector<DownlinkAllocation> result;
    result.reserve(plans.size());
    for (auto& plan : plans)
    {
        auto& slot = *plan.slot;
        // 恢复余量参与放行判断，提交给调用方的码率按实际需求计算。
        const uint32_t requested = plan.demand->eligible && slot.allowed ? plan.demand->Rate(plan.committed_layer) : 0;
        const int64_t delta = static_cast<int64_t>(requested) - slot.bandwidth_requested_bps;
        slot.bandwidth_requested_bps = requested;
        result.push_back({plan.demand->id, slot.allowed, requested, delta, plan.resumed_after_probe, plan.committed_layer});
    }
    return result;
}

/** @brief 初始化源轨道码率的指数滑动平均滤波器。 */
SourceBitrateEstimator::SourceBitrateEstimator()
{
    // 时间常数设为 1750 ms，按 500 ms 采样时新样本的权重约为 25%。
    smoothing_.SetTimeConstantMs(1750);
}

/**
 * @brief 累计源轨道的包字节数，每满 500 ms 计算并发布一次平滑码率。
 * @param bytes size_t，本次观测到的包大小，单位为字节。
 * @param now_ms uint64_t，本次观测的单调时钟时间，单位为毫秒。
 */
void SourceBitrateEstimator::Observe(size_t bytes, uint64_t now_ms)
{
    // 首次观测、时钟回退或当前窗口超过 3 秒时，从当前包重新开始采样。
    if (!started_ || now_ms < start_ms_ || now_ms - start_ms_ > 3000)
    {
        started_ = true;
        start_ms_ = now_ms;
        bytes_ = 0;
        smoothing_.Reset();
    }
    bytes_ += std::min<uint64_t>(bytes, UINT32_MAX);
    const auto elapsed = now_ms - start_ms_;
    if (elapsed < 500) return;
    const uint32_t sample = static_cast<uint32_t>(std::min<uint64_t>(bytes_ * 8000 / elapsed, UINT32_MAX));
    smoothing_.AddSample(sample, now_ms);
    bitrate_.store(static_cast<uint32_t>(*smoothing_.GetValue(now_ms)), std::memory_order_relaxed);
    sampled_ms_.store(now_ms);
    start_ms_ = now_ms;
    bytes_ = 0;
}
}
