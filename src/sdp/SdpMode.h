#ifndef _SDP_CFG_H_
#define _SDP_CFG_H_

/**
 * @file SdpMode.h
 * @brief SDP 文本解析、WebRTC 协商和序列化共用的数据结构。
 *
 * 一份 SDP 对应一个 SdpSession，每个 m= 行开启一个 SdpMedia。
 * 第一个 m= 之前的属性属于会话，之后的属性属于当前媒体段。
 */

#include <cstdint>
#include <string>
#include <vector>

namespace sdp 
{

/// @brief 单行解析结果。以 a=mid:1 为例，type 为 'a'，value 为 "mid:1"。
struct SdpLine
{
    char type = '\0';
    std::string value;
    std::string raw;  ///< 保留原行，便于结合 line_no 定位解析错误。
    int line_no = 0;
};

/// @brief a= 属性按首个冒号拆分。rtcp-mux 这类无参数属性的 value 为空。
struct SdpAttribute
{
    std::string key;
    std::string value;
};

/// @brief c= 连接信息，依次对应网络类型、地址类型和地址，如 IN IP4 0.0.0.0。
struct SdpConnection
{
    std::string net_type;
    std::string addr_type;
    std::string address;
};

/// @brief a=rtpmap 将当前媒体段的载荷类型（PT）映射到编码名、RTP 时钟频率和可选声道数。
struct SdpRtpMap
{
    int payloadType = -1;
    std::string encodingName;
    int clockRate = 0;  ///< 单位为 Hz，例如 H264/90000 中的 90000。
    int channels = 0;   ///< 0 表示 rtpmap 省略了声道数。
};

/// @brief a=fmtp 中指定 PT 的编码参数。params 保留 PT 之后的参数串。
struct SdpFmtp
{
    int payloadType = -1;
    std::string params;
};

/// @brief Generic 保留通用 SDP 字段，WebRtc 进一步解析编解码器、传输参数和媒体方向。
enum class SdpProfile { Generic, WebRtc };

/// @brief a=rtcp-fb 的反馈能力。例如 nack pli 的 type 为 nack，parameter 为 pli。
struct RtcpFeedback
{
    std::string type;
    std::string parameter;

    /// @brief 构造空的 RTCP 反馈描述。
    RtcpFeedback() = default;

    /// @brief 用反馈类型及可选参数描述一项反馈能力。
    RtcpFeedback(const std::string& type_, const std::string& parameter_ = "")
        : type(type_), parameter(parameter_)
    {
    }
};

/// @brief 由信令指定的描述类型，SDP 正文中没有对应字段。
enum class SdpType
{
    Offer,
    Answer,
    Pranswer,  ///< 临时应答。
    Rollback   ///< 回滚尚未完成的协商。
};

/// @brief ICE 连接检查使用的凭据、候选地址和能力声明。
struct IceParameters
{
    std::string ufrag;
    std::string pwd;
    bool iceLite = false;
    std::vector<std::string> options;
    std::vector<std::string> candidates;  ///< 每项保存 a=candidate: 后的完整内容。
    bool endOfCandidates = false;         ///< 当前描述是否声明候选收集结束，与连通性检查结果无关。
};

/// @brief a=setup 指定 DTLS 握手角色，独立于媒体的收发方向。
enum class DtlsSetup
{
    Unspecified,
    ActPass,   ///< 允许应答方选择握手角色。
    Active,    ///< 主动发起握手。
    Passive,   ///< 等待对端发起握手。
    HoldConn
};

/// @brief a=fingerprint 中的哈希算法和证书指纹，用于核对 DTLS 握手收到的证书。
struct DtlsFingerprint
{
    std::string algorithm;
    std::string value;
};

/// @brief 一条 DTLS 传输的角色和证书指纹，可声明多种哈希算法。
struct DtlsParameters
{
    DtlsSetup setup = DtlsSetup::Unspecified;
    std::vector<DtlsFingerprint> fingerprints;
};

/// @brief a=group:BUNDLE 按声明顺序列出共用传输的媒体段 MID。
struct BundleParameters
{
    std::vector<std::string> mids;
};

/// @brief 以当前 SDP 的生成方为视角。例如远端的 SendOnly 对应本地的 RecvOnly。
enum class MediaDirection
{
    SendRecv,
    SendOnly,
    RecvOnly,
    Inactive
};

/// @brief WebRTC 按 PT 汇总的编码配置，合并 rtpmap、fmtp 和该 PT 专属的 RTCP 反馈。
struct RtpCodecParameters
{
    int payloadType = -1;
    std::string encodingName;
    int clockRate = 0;
    int channels = 0;
    std::string fmtp;
    std::vector<RtcpFeedback> rtcpFeedback;
};

/// @brief a=extmap 将 RTP 包头扩展的数字 ID 映射到 URI，收发时按协商结果识别扩展。
struct RtpHeaderExtensionParameters
{
    int id = 0;
    std::string uri;
    MediaDirection direction = MediaDirection::SendRecv;
    std::string attributes;
};

/// @brief 同一同步源的多条 a=ssrc 属性归入一项，例如 cname 和 msid。
struct RtpSsrcParameters
{
    uint32_t ssrc = 0;
    std::vector<sdp::SdpAttribute> attributes;
};

/// @brief a=ssrc-group 中相关联的源。SSRC 顺序取决于分组语义，例如 FID 中主源在前。
struct RtpSsrcGroup
{
    std::string semantics;
    std::vector<uint32_t> ssrcs;
};

/// @brief a=rid 声明一条 RTP 编码流及其限制。同一媒体段的多个 RID 可以使用相同的 PT。
/// 可选上限未赋值时，表示该 RID 没有声明对应限制。
struct RidDescription
{
    std::string id;            ///< 编码流标识，例如 q、f，具体画质由编码配置决定。
    MediaDirection direction;  ///< 对应 RID 的 send 或 recv，按 SDP 生成方的视角解释。

    std::vector<int> payload_types;  ///< 允许的 PT 列表，留空表示 RID 未额外限制载荷类型。
    std::optional<uint32_t> max_width;
    std::optional<uint32_t> max_height;
    std::optional<uint32_t> max_fps;
    std::optional<uint32_t> max_kbps;  ///< 模型内码率上限，单位为 kbit/s。
};

/// @brief a=simulcast 列表中的一个 RID 引用，例如 ~q 表示 q 层初始暂停。
struct SimulcastLayer
{
    std::string rid;
    bool paused = false;
};

/// @brief 按声明顺序分别保存收发层。例如 send q;f 对应 send_layers 中的 q、f。
/// 当前每层只保存一个 RID，无法表达逗号分隔的同层备选编码。
struct SimulcastDescription
{
    std::vector<SimulcastLayer> send_layers;
    std::vector<SimulcastLayer> recv_layers;
};

/**
 * @brief 一个 m= 媒体段及其所属的 c= 和 a= 行。
 *
 * 通用解析保留 rtpmaps 和 fmtps。WebRTC 解析将它们合并到 codecs，
 * 并从 attributes 中移除已有专用字段的属性。序列化时应修改对应的结构化字段。
 * 目前 rid 和 simulcast 仍保存在 attributes 中，尚未映射到上面的分层结构。
 */
struct SdpMedia
{
    std::string media;                              
    int port = 0;
    std::string proto;                              
    std::vector<std::string> fmts;                  
    std::vector<SdpAttribute> attributes;
    SdpConnection conn;                             

    std::vector<SdpRtpMap> rtpmaps;
    std::vector<SdpFmtp> fmtps;

    /// @brief 只查当前媒体段的 attributes，返回首个匹配值。缺失和无参数属性均返回空串。
    std::string GetAttribute(const std::string& key) const;
    /// @brief 判断 attributes 中是否存在该键。已解析到专用字段的属性应直接读取对应成员。
    bool HasAttribute(const std::string& key) const;

    int portCount = 1;  ///< m= 端口后的可选数量，例如 5004/2 表示两个端口。

    std::string mid;  ///< a=mid 在会话内标识媒体段，供 BUNDLE 分组和 RTP 分流使用。
    MediaDirection direction = MediaDirection::SendRecv;
    bool rtcpMux = false;    ///< RTP 和 RTCP 共用端口。
    bool rtcpRsize = false;  ///< 允许发送精简格式的 RTCP 包。
    bool bundleOnly = false; ///< 只允许通过 BUNDLE 传输，此时不能仅凭端口为 0 判定拒绝。

    // WebRTC 解析已合入会话级默认值。之后修改会话参数不会自动更新这里的副本。
    IceParameters ice;
    DtlsParameters dtls;

    std::vector<RtpCodecParameters> codecs;
    std::vector<RtpHeaderExtensionParameters> headerExtensions;
    std::vector<RtcpFeedback> rtcpFeedback;  ///< a=rtcp-fb:* 对该媒体段全部 PT 生效。
    std::vector<RtpSsrcParameters> ssrcs;
    std::vector<RtpSsrcGroup> ssrcGroups;
    std::vector<std::string> msids;
};

/// @brief o= 描述会话发起者。sess_id 标识会话，sess_version 用于判断描述是否更新。
struct SdpOrigin
{
    std::string username;
    std::string sess_id;
    std::string sess_version;
    std::string net_type;
    std::string addr_type;
    std::string unicast_address;
};


/// @brief 一份完整的 SDP，medias 按 m= 出现顺序保存，协商时依此对应 Offer 和 Answer。
struct SdpSession
{
    int version = 0;  ///< v= 协议版本，通常为 0，独立于 o= 中的会话版本。
    SdpOrigin origin;                // o=
    std::string session_name;          // s=
    std::string connection;            ///< 会话级 c= 原文值，序列化时优先使用地址非空的 conn。
    std::string timing;                // t=
    SdpConnection conn;

    std::vector<SdpAttribute> attributes;
    std::vector<SdpMedia> medias;

    SdpProfile profile = SdpProfile::Generic;
    SdpType type = SdpType::Offer;
    IceParameters ice;
    DtlsParameters dtls;
    BundleParameters bundle;
};



/// @brief 通用 SDP 单行解析接口，各字段解析器共享会话和当前媒体段的上下文。
class ISdpFieldParser
{
public:
    /// @brief 允许通过解析器接口释放具体实现。
    virtual ~ISdpFieldParser() = default;
    /// @brief 首个 m= 之前 current_media 为空。解析 m= 时更新该指针，后续字段写入对应媒体段。
    /// 解析失败时返回 false，并通过 err 说明原因。
    virtual bool Parse(const SdpLine& line,
                       SdpSession& session,
                       SdpMedia*& current_media,
                       std::string& err) = 0;
};


}


#endif /* _SDP_CFG_H_ */
