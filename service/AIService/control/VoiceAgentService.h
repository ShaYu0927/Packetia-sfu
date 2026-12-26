#pragma once

#include "ServiceBase.h"
#include "AgentExecutor.h"
#include "AgentWorker.h"
#include <cstddef>
#include <memory>
#include <string>
#include <unordered_map>

namespace service::meeting
{
class MeetingModule;
}

namespace service::ai
{

/// @brief 语音 Agent 会话从创建、入房到停止或失败的状态。
enum class AgentSessionState
{
    Prepared,  // 本地记录已创建
    Starting,  // 正在分发、等待入房
    Running,   // Worker 已报告就绪
    Stopping,
    Stopped,
    Failed
};

/// @brief 语音 Agent 会话快照，包含房间、所有者、入房身份及最近的失败信息。
struct AgentSession
{
    std::string session_id;
    std::string room_id;
    std::string owner_id;

    std::string agent_id;        // 机器人业务身份
    std::string participant_id;  // SFU 入房后返回
    std::string error;

    AgentSessionState state = AgentSessionState::Prepared;
};


/// @brief 管理会议房间中的语音 Agent 会话，在 Agent 线程上串行处理请求和 Worker 事件。
class VoiceAgentService final : public ServiceBase
{
public:
    /// @brief 配置会话容量、待处理请求上限、可选的 Worker 和音频入房凭证。
    struct Options
    {
        bool enabled = true;
        std::size_t max_sessions = 128;
        std::size_t max_pending = 128;
        std::shared_ptr<AgentWorker> worker;
        bool offer_audio_token = false;
    };

    /// @brief 按指定容量创建服务，未配置 Worker 时只维护本地会话记录。
    explicit VoiceAgentService(std::shared_ptr<meeting::MeetingModule> meetings,
                               std::size_t max_sessions = 128, std::size_t max_pending = 128);
    /// @brief 使用指定配置创建服务，可注入本地或远程 Worker。
    VoiceAgentService(std::shared_ptr<meeting::MeetingModule> meetings, Options options);
    ~VoiceAgentService() override;
    ServiceType Type() const override { return ServiceType::VoiceAgent; }

    /// @brief 为房主创建会话，返回 Prepared 或 Starting 快照，不等待入房完成。
    AgentSession CreateSession(const std::string& room, const std::string& owner);
    /// @brief 查询所有者的会话快照，会话不存在或不属于该账号时均返回 404。
    AgentSession GetSession(const std::string& session, const std::string& owner) const;
    AgentSession GetSessionByRoom(const std::string& room, const std::string& owner) const;
    /// @brief 请求停止会话，等待 Worker 确认时返回 Stopping，无需等待时返回 Stopped。
    AgentSession StopSession(const std::string& session, const std::string& owner);

protected:
    /// @brief 检查会议模块和会话容量配置。
    bool OnInit() override;
    /// @brief 确认会议模块正在运行，启动可选的 Worker 和 Agent 执行线程。
    bool OnStart() override;
    /// @brief 先停止执行线程并清理会话，再停止 Worker。
    void OnStop() override;
    /// @brief 完成服务关闭，资源已由 OnStop 清理。
    void OnShutdown() override;

private:
    /// @brief 检查服务运行状态，未运行时抛出 503 错误。
    void RequireReady() const;
    const AgentSession* FindRoomSession(const std::string& room) const;
    /// @brief 在 Agent 线程校验会话归属并返回会话表中的可修改引用。
    AgentSession& RequireSession(const std::string& session, const std::string& owner);
    /// @brief 校验房主身份和容量，每个房间只允许一个会话，重试成功提交后替换旧失败记录。
    AgentSession CreateSessionOnAgent(const std::string& room, const std::string& owner);
    /// @brief 在执行线程退出前请求停止所有活跃会话并清空会话表。
    void ReleaseAllSessions();
    /// @brief 对正在入房或运行的会话请求 Worker 停止，其余情况直接标记为 Stopped。
    void ReleaseSession(AgentSession& session);
    /// @brief 根据 Worker 事件更新或移除会话，忽略停止期间迟到的入房通知。
    void OnWorkerEvent(const std::string& session_id, AgentWorkerEvent event);

    const std::shared_ptr<meeting::MeetingModule> meetings_;
    const Options options_;
    // 会话表只允许 Agent 线程访问；公共接口通过 executor_ 投递并返回快照。
    std::unordered_map<std::string, AgentSession> sessions_;
    AgentExecutor executor_;
};
}
