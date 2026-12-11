#ifndef PACKETIA_SERVER_WEBRTC_SESSION_CONTEXT_H_
#define PACKETIA_SERVER_WEBRTC_SESSION_CONTEXT_H_

#include "SfuEndpointTypes.h"
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace room { class ParticipantSession; }
namespace protocol::webrtc { class WebRtcSession; }
namespace media
{
class SfuEndpoint;
class MediaStream;
namespace transport
{
class WebRtcMediaTransport;
class MediaEndpointIngress;
}
}

namespace server
{

// WebRTC resources belong to the room's fixed owner scheduler.
// Room objects receive only the immutable binding, never this context.
struct WebRtcSessionContext
{
    uint64_t id = 0;
    std::string ufrag;
    std::shared_ptr<protocol::webrtc::WebRtcSession> rtc;
    std::shared_ptr<media::transport::WebRtcMediaTransport> transport;
    std::shared_ptr<media::transport::MediaEndpointIngress> ingress;
    std::shared_ptr<media::SfuEndpoint> endpoint;
    // 仅发布端拥有流；订阅端引用源轨道，不注册成新的发布流。
    std::shared_ptr<media::MediaStream> media_stream;
    std::shared_ptr<room::ParticipantSession> room_binding;

    std::string pending_offer_id;           /* pending offer id */
    uint64_t negotiation_deadline_ms = 0;   /* negotiation deadline in milliseconds */
    bool endpoint_registered = false;       /* endpoint registered */
    bool room_managed = false;              /* room managed */
    bool subscriber = false;
    bool capacity_reserved = false;
    bool sdp_revisioned = false;
    uint64_t sdp_revision = 0;              /* 当前生效的 SDP 协商版本 */
    struct CompletedOffer
    {
        std::string request_id;
        uint64_t base_revision;
        bool ice_restart;
        std::string offer;
        std::string answer;
    };
    // 只保留产生当前版本的客户端协商结果，供原请求重发。
    std::optional<CompletedOffer> completed_offer;

    // 仅记录本次媒体创建的房间资源，失败回滚不得移除已有参与者。
    std::vector<std::string> room_tracks;
    std::vector<std::string> room_subscriptions;
    std::unordered_map<std::string, media::endpoint::DownlinkBandwidthState> notified_subscription_states; /* 已通知的下行订阅状态 */
};

} // namespace server

#endif // PACKETIA_SERVER_WEBRTC_SESSION_CONTEXT_H_
