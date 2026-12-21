#pragma once
#include "AppConfig.h"
#include "AdmissionValidator.h"
#include "WebRtcServiceStats.h"
#include "SdpMode.h"
#include "RoomOwner.h"
#include "BoundedChannel.h"
#include "EventBus.h"
#include "LogRecord.h"
#include <memory>
#include <optional>
#include <unordered_map>

class TaskScheduler;
namespace network { class UdpServer; }
namespace network::transport { class UdpDatagramTransport; }
namespace media { class IEncodedFramePublisher; }
namespace service { class RoomRecordingManager; }
namespace protocol::webrtc { class WebRtcUdpMux; struct WebRtcSessionOptions; }
namespace room { class Room; }
namespace server { struct WebRtcSessionContext; }

namespace server::signaling
{
/* 在房间所属调度线程上处理信令，响应通过 Emit 投递 */
class RoomSignalHandler
{
public:
    using Emit = std::function<bool(const std::string&, Json, bool close)>;

    /* 初始化房间信令处理器 */
    RoomSignalHandler(std::shared_ptr<TaskScheduler> owner, config::AppConfig config,
                      std::shared_ptr<media::IEncodedFramePublisher> publisher,
                      std::shared_ptr<const service::auth::AuthService> auth, WebRtcServiceStats& stats,
                      std::shared_ptr<RoomCapacity> capacity = {},
                      std::shared_ptr<service::RoomRecordingManager> room_recording = {});

    /* 停止服务并释放信令资源 */
    ~RoomSignalHandler();

    /* 启动信令处理和媒体传输 */
    bool Start();

    /* 绑定共享 UDP 入口和 WebRTC 分流器 */
    void AttachNetwork(std::shared_ptr<network::UdpServer> udp,
                       std::shared_ptr<protocol::webrtc::WebRtcUdpMux> mux, uint16_t port, int address_family,
                       std::shared_ptr<utils::ChannelBudget> budget);

    /* 停止处理并回收房间和媒体会话 */
    void Stop();

    /* 设置异步信令响应出口 */
    void SetEmitter(Emit emit) { emit_ = std::move(emit); }

    /* 处理信令请求并清理失败请求创建的资源 */
    Json Handle(const std::string& connection, const SignalRequest& request, const ParticipantInit* init = nullptr);

    /* 挂起断线成员，保留可恢复的媒体会话 */
    void OnSignalingClosed(const std::string& connection);

    /* 推进超时处理、媒体恢复和房间通知 */
    void Tick();

    /* 执行控制面下发的房间命令 */
    Json ControlRoom(const std::string& room, const std::string& assignment, const Json& command);

    /* 列出待上报的房间分配回收记录 */
    std::vector<RoomRelease> ReleasedRooms() const;

    /* 为已有发布会话发起服务端 SDP offer */
    bool Renegotiate(uint64_t session, const std::vector<sdp::SdpMedia>& medias, std::string& error);

    /* 返回信令层持有的成员数 */
    std::size_t ParticipantCount() const { return memberships_.size(); }

    /* 统计等待恢复信令连接的成员 */
    std::size_t ReconnectingCount() const;

    /* 检查连接是否绑定房间成员 */
    bool HasMember(const std::string& connection) const { return memberships_.count(connection) != 0; }

    /* 回收被撤销准入的成员和媒体资源 */
    void RejectNewAdmission(const std::string& connection) { RemoveSession(connection); }

private:
    using Session = server::WebRtcSessionContext;
    struct MediaSessions
    {
        std::shared_ptr<Session> publish;
        std::shared_ptr<Session> subscribe;

        /* 按发布或订阅方向取得会话槽位 */
        std::shared_ptr<Session>& Role(bool subscriber) { return subscriber ? subscribe : publish; }

        /* 按发布或订阅方向取得会话槽位 */
        const std::shared_ptr<Session>& Role(bool subscriber) const { return subscriber ? subscribe : publish; }

        /* 检查发布和订阅槽位是否都为空 */
        bool Empty() const { return !publish && !subscribe; }
    };
    struct Membership;
    struct Subscription;
    struct RoomObservation;
    using DatagramTasks = utils::BoundedChannel<std::function<void()>>;

    /* 按消息类型分派房间信令 */
    Json DispatchMessage(const std::string&, const SignalRequest&, const ParticipantInit*);

    /* 校验当前成员对请求动作的权限 */
    std::optional<Json> AuthorizeMessage(const std::string&, const SignalRequest&) const;

    /* 按连接和媒体方向查找会话 */
    std::shared_ptr<Session> FindSession(const std::string&, bool subscriber) const;

    /* 从当前连接的媒体会话中匹配 session_id */
    std::shared_ptr<Session> SelectSession(const std::string&, const SignalRequest&, Json& error) const;

    /* 按 negotiation_id 处理 answer 或 rollback */
    Json HandleNegotiationReply(const std::string& connection, Session&, const SignalRequest&);

    /* 处理发布、订阅、重协商和 ICE 重启的 offer */
    Json HandleMediaOffer(const std::string&, const SignalRequest&);

    /* 校验版本、重发已提交的 Answer，或提交一轮新的协商 */
    Json ApplyMediaOffer(const std::string&, Session&, const SignalRequest&, const std::string& offer);

    packetia::logging::LogFields SdpLogFields(const std::string& connection, const char* operation,
        packetia::logging::LogFields fields, const Session* session = nullptr) const;

    /* 按会话方向停止发布或订阅 */
    Json HandleMediaStop(const std::string&, const SignalRequest&);

    /* 更新发布轨道或下行音频的静音状态 */
    Json HandleAudioControl(const std::string&, const SignalRequest&);
    Json HandleRecording(const std::string&, const SignalRequest&);
    Json StartRoomRecording(const room::Room& room, const Json& body);

    /* 校验订阅轨道与 MID，并准备下行媒体参数 */
    Json HandleSubscribe(const std::string&, const SignalRequest&, const std::string&);

    /* 查找同房间源轨道的协商参数 */
    std::optional<sdp::SdpMedia> FindPublishedMedia(const std::string&, const std::string&) const;

    /* 创建发布或订阅会话并生成 SDP answer */
    Json CreateSession(const std::string&, const std::string&,
        const std::vector<Subscription>& = {}, bool sdp_revisioned = false);

    /* 注册 ICE 分流并绑定选路和重启回调 */
    std::shared_ptr<network::transport::UdpDatagramTransport> RegisterIceTransport(
        const std::shared_ptr<Session>& session, protocol::webrtc::WebRtcSessionOptions& options);

    /* 创建媒体端点并设置 SDP 提交回调 */
    void PrepareMediaEndpoint(Session& session, const Membership* member,
        const std::vector<Subscription>& subscriptions, protocol::webrtc::WebRtcSessionOptions& options);

    /* 将协商出的发布轨道绑定到媒体流 */
    static std::optional<std::string> BindPublishedStream(Session& session, const sdp::SdpSession& answer);

    /* 重协商提交后同步媒体注册表和房间轨道 */
    std::optional<std::string> SyncRenegotiatedPublication(const std::string& connection, Session& session);

    /* 接通 RTP 和 RTCP，启动并注册媒体资源 */
    static std::optional<std::string> StartMediaSession(Session& session);

    /* 将发布或订阅会话绑定到房间成员 */
    static std::optional<std::string> BindRoomMedia(Session& session, const Membership& member,
        const sdp::SdpSession& answer, const std::vector<Subscription>& subscriptions);

    /* 将新发布的轨道登记到房间 */
    static std::optional<std::string> PublishRoomTracks(Session& session, const Membership& member,
        const sdp::SdpSession& answer);

    /* 按协商参数配置下行发送器并建立订阅 */
    static std::optional<std::string> SubscribeRoomTracks(Session& session, const Membership& member,
        const sdp::SdpSession& answer, const std::vector<Subscription>& subscriptions);

    /* 建立房间成员身份和信令绑定 */
    Json JoinRoom(const std::string&, const ParticipantInit&);

    /* 校验恢复凭据并关联原有成员和会话 */
    Json ResumeRoom(const std::string&, const std::string&, const std::string&, const std::string&,
                    const service::auth::AuthContext&);

    /* 生成房间的已发布轨道快照 */
    Json ListTracks(const std::string&) const;

    /* 处理当前连接发起的成员管理请求 */
    Json HandleParticipant(const std::string&, const SignalRequest&);

    /* 执行成员查询、属性更新和移除命令 */
    Json ApplyParticipantCommand(std::shared_ptr<room::Room>, const std::string& actor, const SignalRequest&);

    /* 生成带版本和游标的房间成员列表 */
    Json ListParticipants(const std::shared_ptr<room::Room>&, const SignalRequest&) const;

    /* 退役房间分配并保留待上报记录 */
    void RetireAssignment(const std::string& room, const std::string& assignment);

    /* 订阅房间轨道和成员版本变更 */
    void ObserveRoom(const std::shared_ptr<room::Room>&);

    /* 向有权限的成员推送最新轨道快照 */
    void NotifyTrackChanges();
    
    /* 通知订阅状态变化 */
    void NotifySubscriptionStates(const std::string& connection, Session& session);

    /* 通知成员刷新已经过期的成员列表 */
    void NotifyParticipantChanges();

    /* 监听媒体注册表的轨道和流状态变化 */
    void ObserveMediaRegistry();

    /* 将媒体注册表中的暂停和移除状态同步到房间 */
    void ReconcileMediaTracks();

    /* 移除成员并回收空房间的分配 */
    void LeaveRoom(const std::string&);

    /* 回收连接下的媒体会话和成员身份 */
    void RemoveSession(const std::string&);

    /* 按媒体方向关闭传输并解除轨道绑定 */
    void RemoveMediaSession(const std::string&, std::optional<bool> subscriber = std::nullopt);

    // 房间所属的执行器，串行处理信令、会话和房间状态。
    const std::shared_ptr<TaskScheduler> scheduler_;
    // 构造时保存的应用配置副本，提供端口、容量和超时参数。
    const config::AppConfig config_;
    // 注入媒体端点的编码帧发布接口，供录制等组件接收帧。
    const std::shared_ptr<media::IEncodedFramePublisher> publisher_;
    // 验证入房凭证并检查房间操作权限。
    const std::shared_ptr<const service::auth::AuthService> auth_;
    // WebRTC 服务的统计引用，用于记录媒体关闭和超时等事件。
    WebRtcServiceStats& stats_;
    // 服务级容量对象，分别统计参会者和媒体会话的占用。
    const std::shared_ptr<RoomCapacity> capacity_;
    const std::shared_ptr<service::RoomRecordingManager> room_recording_;
    // 向指定信令连接异步投递 JSON 消息的回调。
    Emit emit_;

    // WebRTC 数据报的 UDP 收发入口。
    std::shared_ptr<network::UdpServer> udp_;
    // 根据 ICE ufrag 或已绑定的对端地址将数据报分流到会话。
    std::shared_ptr<protocol::webrtc::WebRtcUdpMux> mux_;
    // 共享 UDP 模式下，将入站数据报投递到房间执行器的有界通道。
    std::shared_ptr<DatagramTasks> datagrams_;
    // UDP 入口实际绑定的本地端口，0 表示尚未设置。
    uint16_t udp_port_ = 0;
    // 共享 UDP 入口的地址族，使用 AF_INET 或 AF_INET6。
    int network_family_ = 0;
    // 为 true 时由该处理器创建并关闭 UDP 入口与分流器。
    bool owns_network_ = true;

    // 按信令连接 ID 保存发布和订阅两类媒体会话。
    std::unordered_map<std::string, MediaSessions> sessions_;
    // 按信令连接 ID 保存参会关系、权限和断线恢复状态。
    std::unordered_map<std::string, std::unique_ptr<Membership>> memberships_;
    // 从参与者 ID 查找其绑定的信令连接 ID，重连时换绑。
    std::unordered_map<std::string, std::string> participant_connections_;
    // 按房间 ID 保存当前执行器管理的房间对象。
    std::unordered_map<std::string, std::shared_ptr<room::Room>> rooms_;
    // 按房间 ID 保存轨道和成员事件的订阅句柄及版本号。
    std::unordered_map<std::string, std::unique_ptr<RoomObservation>> room_observations_;

    struct Assignment
    {
        std::string id;       // 控制面分配 ID。
        int64_t expires = 0;  // 根据入房凭证计算的退役记录最短保留期限，单位为 Unix 秒。
    };
    struct RetiredAssignment
    {
        std::string room;       // 此次退役分配所属的房间 ID。
        int64_t expires = 0;    // 回收记录的保留截止时间，单位为 Unix 秒。
        bool reported = false;  // 控制面是否已确认回收记录。
    };
    // 按房间 ID 保存当前有效的控制面分配。
    std::unordered_map<std::string, Assignment> assignments_;
    // 按分配 ID 保存退役记录，供控制面确认并拦截过期凭证。
    std::unordered_map<std::string, RetiredAssignment> retired_assignments_;
    // 表示信令处理器已启动，由 Start() 和 Stop() 更新。
    bool started_ = false;

    // 媒体注册表回调跨线程置位，房间执行器负责检查并同步轨道状态。
    std::shared_ptr<std::atomic<bool>> core_tracks_dirty_ = std::make_shared<std::atomic<bool>>(false);
    // 内核媒体轨道状态变更的订阅句柄，停止时注销。
    media::EventBus::Subscription core_track_changed_;
    // 内核媒体流注销的订阅句柄，停止时注销。
    media::EventBus::Subscription core_stream_removed_;
};
}
