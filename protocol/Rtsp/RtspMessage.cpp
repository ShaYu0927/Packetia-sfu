#include "RtspMessage.h"
#include <charconv>
#include <string>
#include "EndpointBase.h"
#include "SfuEndpoint.h"
#include "Sdp.h"
#include "RtspUtil.h"
#include "TimeUtil.h"
#include "StringUtil.h"
#include "logger.h"


bool RtspRequest::ParseRequest(const char* p, size_t total, RtspRequestInfo& out)
{
    out = RtspRequestInfo{};
    std::string msg(p, total);
    auto hdrEnd = msg.find("\r\n\r\n");

    if (hdrEnd == std::string::npos) return false;

    std::string header = msg.substr(0, hdrEnd);
    out.body = msg.substr(hdrEnd + 4);

    size_t pos = 0;
    auto nextLine = [&](std::string& line)->bool{
        if (pos > header.size()) return false;
        size_t eol = header.find("\r\n", pos);
        if (eol == std::string::npos) {
            line = header.substr(pos);
            pos = header.size() + 1;
            return true;
        }
        line = header.substr(pos, eol - pos);
        pos = eol + 2;
        return true;
    };

    std::string line;
    if (!nextLine(line)) return false;
    {
        size_t a = line.find(' ');
        if (a == std::string::npos) return false;
        size_t b = line.find(' ', a + 1);
        if (b == std::string::npos) return false;

        out.method  = line.substr(0, a);
        out.url     = line.substr(a + 1, b - (a + 1));
        out.version = line.substr(b + 1);
        utils::Trim(out.method); utils::Trim(out.url); utils::Trim(out.version);
        if (out.method.empty() || out.url.empty()) return false;
    }

    while (pos <= header.size())
    {
        if (!nextLine(line)) break;
        if (line.empty()) break;

        std::string k, v;
        if (!utils::SplitOnce(line, ':', k, v))
        {
            continue;
        }

        utils::Trim(k); utils::Trim(v);
        k = utils::ToLower(k);
        // 重复头不能被后值覆盖，尤其是 Authorization 和 Session。
        if (k.empty() || !out.headers.emplace(k, v).second) return false;
        if (k == "cseq") 
        {
            const auto parsed = std::from_chars(v.data(), v.data() + v.size(), out.cseq);
            if (parsed.ec != std::errc{} || parsed.ptr != v.data() + v.size() || out.cseq < 0) return false;
        }
    }

    

    return true;
}

int RtspRequest::GetContentLength()
{
    auto iter = header_line_param_.find("Content-Length");
    if (iter != header_line_param_.end())
    {
        return std::stoi(iter->second.first);
    }
    return 0;
}

int RtspRequest::SetContentLength(int length)
{
    content_length_ = std::to_string(length);
    header_line_param_["Content-Length"] = std::make_pair(content_length_, false);
    return 0;
}

std::string RtspRequest::GetRtspUSuffix() const
{
    auto iter = request_line_param_.find("url_suffix");
    if (iter != request_line_param_.end())
    {
        return iter->second.first;
    }
    return "";
}

int RtspRequest::BuildOptionsRes(const RtspRequestInfo& req,
                                 std::shared_ptr<char> data,
                                 int size)
{
    if (!data || size <= 0)
    {
        return -1;
    }

    memset(data.get(), 0, size);

    LOG_DEBUG("Building RTSP OPTIONS response with cseq=" + std::to_string(req.cseq));

    int ret = snprintf(data.get(), size,
        "RTSP/1.0 200 OK\r\n"
        "CSeq: %d\r\n"
        "Public: OPTIONS, DESCRIBE, SETUP, TEARDOWN, PLAY\r\n"
        "Server: MyRtspServer\r\n"
        "\r\n",
        req.cseq);

    if (ret < 0 || ret >= size)
    {
        return -1;
    }

    return ret;
}

int RtspRequest::BuildDescribeRes(std::shared_ptr<char> data, int size, const std::string &sdp)
{
    std::ostringstream oss;
    oss << "RTSP/1.0 200 OK\r\n";
    oss << "CSeq: " << this->GetCSeq() << "\r\n";
    oss << "Content-Type: application/sdp\r\n";
    oss << "Content-Length: " << sdp.size() << "\r\n";
    oss << "\r\n";

     std::string res = oss.str() + sdp;

    if (res.size() > static_cast<size_t>(size)) 
    {
        return -1;
    }

    std::memcpy(data.get(), res.data(), res.size());
    return static_cast<int>(res.size());
}

int RtspRequest::BuildNotFoundRes(std::shared_ptr<char> data, int size)
{
    memset((void*)data.get(), 0, size);
	snprintf((char*)data.get(), size,
			"RTSP/1.0 404 Stream Not Found\r\n"
			"CSeq: %s\r\n"
			"\r\n",
			this->GetCSeq().c_str());

	return (int)strlen(data.get());
}

int RtspRequest::BuildServerErrorRes(std::shared_ptr<char> data, int size, const std::string &error_message)
{
    std::ostringstream oss;
    oss << "RTSP/1.0 500 Internal Server Error\r\n";
    oss << "CSeq: " << this->GetCSeq() << "\r\n";  
    oss << "Content-Length: " << error_message.length() << "\r\n";
    oss << "Content-Type: text/plain\r\n";
    oss << "\r\n";
    oss << error_message;

    std::string res_str = oss.str();
    if (res_str.length() > static_cast<size_t>(size)) 
    {
        return -1;
    }

    memcpy(data.get(), res_str.c_str(), res_str.length());
    return static_cast<int>(res_str.length());
}

int RtspRequest::BuildSetupMulticastRes(std::shared_ptr<char> data, int size, const char *multicast_ip, uint16_t port, uint32_t session_id)
{
    return 0;
}

int RtspRequest::BuildANNOUNCERes(const RtspRequestInfo& req,std::shared_ptr<char> data, int size)
{
    if (!data || size <= 0) return 0;
    memset(data.get(), 0, size);
    int written = snprintf(data.get(), size,
       "RTSP/1.0 200 OK\r\n"
        "CSeq: %s\r\n"
        "\r\n",
        std::to_string(req.cseq).c_str()
    );

    if (written < 0 || written >= size) 
    {
        LOG_ERROR("Failed to build RTSP ANNOUNCE response or buffer too small");
        return 0;
    }

    return written;
}

int RtspRequest::BuildRecordRes(const RtspRequestInfo& req,std::shared_ptr<char> data, int size)
{
    if (!data || size <= 0)
        return 0;

    memset(data.get(), 0, size);
    std::string cseq = std::to_string(req.cseq);
    std::string session = req.GetHeader("session");
    std::string timestamp = std::to_string(Timestamp::NowMs());

    int ret = snprintf(
        data.get(), size,
        "RTSP/1.0 200 OK\r\n"
        "CSeq: %s\r\n"
        "Session: %s\r\n"
        "Range: npt=0.000-\r\n"
        "Date: %s\r\n"
        "\r\n",
        cseq.c_str(),
        session.c_str(),
        timestamp.c_str()
    );

    if (ret < 0)
        return 0;

    return ret;
}

std::string RtspRequest::BuildSetupRes(const std::string& cseq, const std::string& session_id, int rtp_channel, int rtcp_channel, const std::string& mode)
{
    std::ostringstream oss;

    oss << "RTSP/1.0 200 OK\r\n";
    oss << "CSeq: " << cseq << "\r\n";
    oss << "Session: " << session_id << ";timeout=60\r\n";
    oss << "Transport: RTP/AVP/TCP;unicast;interleaved="
        << rtp_channel << "-" << rtcp_channel << "\r\n";
    oss << "\r\n";

    return oss.str();
}

bool RtspRequest::ParseRequestLine(const char *begin, const char *end)
{
    LOG_INFO("Parsing RTSP request line: [" + std::string(begin, end) + "]");
    std::string request_line(begin, end);
    char method[16] = {0};
    char uri[256] = {0};
    char version[16] = {0};

    if (sscanf(request_line.c_str(), "%15s %255s %15s", method, uri, version) != 3)
        return false;

    method_ = GetMethodString(method);
    if (method_ == Method::NONE)
        return false;
    method_str_ = method;


    if (strncmp(version, "RTSP/1.0", 8) == 0)
        version_ = Version::RTSP_1_0;
    else if (strncmp(version, "RTSP/2.0", 8) == 0)
        version_ = Version::RTSP_2_0;
    else
        return false;

    std::string uri_str;
    if (strncmp(uri, "rtsp://", 7) == 0)
        uri_str = uri + 7;
    else
        uri_str = uri;

    LOG_INFO("URI without schema: [" + uri_str + "]");

    if(method_ == Method::SETUP)
    {
        size_t pos = uri_str.rfind('/');
        trackId = (pos != std::string::npos) ? uri_str.substr(pos + 1) : "";
        LOG_INFO("Extracted trackId: [" + trackId + "]");
    }

    if (uri_str.find(" ") != std::string::npos ||
        uri_str.find("\r") != std::string::npos ||
        uri_str.find("\n") != std::string::npos ||
        uri_str.find("\t") != std::string::npos ||
        uri_str.find('\0') != std::string::npos)
    {
        LOG_ERROR("Invalid characters found in URI: [" + uri_str + "]");
        return false;
    }

    uint16_t port = 0;
    char ip[64] = {0};
    char suffix[64] = {0};
    bool parse_ok = false;

    if (sscanf(uri_str.c_str(), "%63[^:]:%hu/%63s", ip, &port, suffix) == 3) 
    {
        LOG_INFO("Parsed uri with port and suffix: ip=[" + std::string(ip) + "], port=[" + std::to_string(port) + "], suffix=[" + std::string(suffix) + "]");
        parse_ok = true;
    } 
    else if (sscanf(uri_str.c_str(), "%63[^:]:%hu", ip, &port) == 2) 
    {
        LOG_INFO("Parsed uri with port only: ip=[" + std::string(ip) + "], port=[" + std::to_string(port) + "]");
        suffix[0] = '\0';
        parse_ok = true;
    } 
    else if (sscanf(uri_str.c_str(), "%63[^/]/%63s", ip, suffix) == 2) 
    {
        port = 554;
        LOG_INFO("Parsed uri without port: ip=[" + std::string(ip) + "], suffix=[" + std::string(suffix) + "]");
        parse_ok = true;
    } 
    else if (sscanf(uri_str.c_str(), "%63s", ip) == 1) 
    {
        port = 554;
        suffix[0] = '\0';
        LOG_INFO("Parsed uri with only ip: ip=[" + std::string(ip) + "]");
        parse_ok = true;
    }

    if (!parse_ok) 
    {
        LOG_ERROR("Failed to parse ip/port/suffix from uri: [" + uri_str + "]");
        return false;
    }

    request_line_param_.emplace("url", std::make_pair(uri_str, 0));
    request_line_param_.emplace("url_ip", std::make_pair(std::string(ip), 0));
    request_line_param_.emplace("url_port", std::make_pair("", static_cast<uint32_t>(port)));
    request_line_param_.emplace("url_suffix", std::make_pair(std::string(suffix), 0));
    request_line_param_.emplace("version", std::make_pair(std::string(version), 0));
    request_line_param_.emplace("method", std::make_pair(std::string(method), 0));

    state_ = kParseHeadersLine;
    LOG_INFO("RTSP request line parsed successfully.");
    return true;
}

bool RtspRequest::ParseHeaderLines(const char *begin, const char *end)
{
    std::string line(begin, end);

#if RTP_DEBUG
            LOG_INFO("Parsing RTSP header line: [" + line + "]");
#endif
    

    if (line.empty()) 
    {
        LOG_INFO("Empty header line encountered");
        return false;
    }

    if (line.find("CSeq:") == 0) 
    {
        if (!ParseCseq(line)) {
            LOG_ERROR("CSeq parsing failed");
            return false;
        }
        return true;
    }

    if (method_ == Method::DESCRIBE && line.find("Accept:") == 0) 
    {
        ParseAccept(line);
        return true;
    }

    if (method_ == Method::SETUP && line.find("Transport:") == 0) 
    {
        LOG_INFO("Parsing SETUP Transport header: " + line);
        if (!ParseTransport(line)) {
            LOG_ERROR("Failed to parse Transport header");
            return false;
        }
        return true;
    }

    if ((method_ == Method::PLAY || method_ == Method::TEARDOWN || method_ == Method::SETUP) && line.find("Session:") == 0) 
    {
        if (!ParseSessionId(line)) {
            LOG_ERROR("Failed to parse Session header");
            return false;
        }
        return true;
    }

    if (line.find("Authorization:") == 0) 
    {
        // 认证统一由 RtspSession 的请求入口处理。
        return true;
    }

    if (line.find("Content-Length:") == 0) 
    {
        int content_length = 0;
        if (sscanf(line.c_str(), "Content-Length: %d", &content_length) == 1) {
            content_length_ = std::to_string(content_length);
            header_line_param_["Content-Length"] = std::make_pair(content_length_, static_cast<uint32_t>(content_length));
            LOG_INFO("Parsed Content-Length: " + content_length_);
            return true;
        } 
        else 
        {
            LOG_ERROR("Failed to parse Content-Length value");
            return false;
        }
    }

    LOG_INFO("Unhandled or irrelevant header: " + line);
    return true;
}

bool RtspRequest::ParseBodyLine(const char *begin, const char *end)
{
    return true;
}

bool RtspRequest::ParseCseq(const std::string &message)
{
    std::size_t pos = message.find("CSeq:");
    if(pos != std::string::npos)
    {
        uint32_t cseq = 0;
        if (sscanf(message.c_str() + pos, "%*[^:]: %u", &cseq) == 1)
        {
            LOG_INFO("Building RTSP ANNOUNCE response with CSeq:" + std::to_string(cseq));
            header_line_param_["CSeq"] = std::make_pair(std::to_string(cseq), 0);
            LOG_INFO("Building RTSP ANNOUNCE response with CSeq:" + this->GetCSeq());
            return true;
        }
    }
   
    return false;
}

bool RtspRequest::ParseSessionId(const std::string &line)
{
    std::size_t pos = line.find("Session:");
    if (pos != std::string::npos)
    {
        std::string session = line.substr(pos + 8);
        session.erase(0, session.find_first_not_of(" \t\r\n")); // 去
        session.erase(session.find_last_not_of(" \t\r\n") + 1); // 去除尾部空白
        session_id_ = static_cast<MediaChannelId>(std::stoi(session)); 
        header_line_param_["Session"] = std::make_pair(session_id_, 0);
        LOG_INFO("Parsed Session ID: " + std::to_string(session_id_));
        return true;
    }
    return false;
}

bool RtspRequest::ParseAccept(std::string &message)
{
    if(message.find("application/sdp") != std::string::npos)
    {
        header_line_param_.emplace("Accept", std::make_pair("application/sdp", 0));
        return true;
    }
    else if (message.find("application/x-rtsp-tunnelled") != std::string::npos)
    {
        header_line_param_.emplace("Accept", std::make_pair("application/x-rtsp-tunnelled", 0));
        return true;
    }
    return false;
}

bool RtspRequest::ParseTransport(const std::string &header) {
    std::istringstream iss(header);
    std::string line;
    while (std::getline(iss, line)) 
    {
        // 移除行尾 \r
        if (!line.empty() && line.back() == '\r') 
        {
            line.pop_back();
        }

        if (line.find("Transport:") != std::string::npos) 
        {
            LOG_INFO("Parsing Transport line: " + line);

            // 判断 TCP
            if (line.find("interleaved=") != std::string::npos) 
            {
                // RTP over TCP
                size_t pos = line.find("interleaved=");
                std::string channels = line.substr(pos + strlen("interleaved="));
                auto dash = channels.find('-');
                if (dash != std::string::npos) 
                {
                    uint16_t rtp_channel = static_cast<uint16_t>(std::stoi(channels.substr(0, dash)));
                    uint16_t rtcp_channel = static_cast<uint16_t>(std::stoi(channels.substr(dash + 1)));

                    this->rtp_channel_ = rtp_channel;
                    this->rtcp_channel_ = rtcp_channel;
                    this->transport_mode_ = RTP_OVER_TCP;

                    LOG_INFO("Parsed interleaved channels: " + std::to_string(rtp_channel) + "-" + std::to_string(rtcp_channel));
                    return true;
                }
            }
            // 判断 UDP
            else if (line.find("client_port=") != std::string::npos) 
            {
                size_t port_pos = line.find("client_port=");
                std::string ports = line.substr(port_pos + strlen("client_port="));
                auto dash = ports.find('-');
                if (dash != std::string::npos) 
                {
                    uint16_t rtp_port = static_cast<uint16_t>(std::stoi(ports.substr(0, dash)));
                    uint16_t rtcp_port = static_cast<uint16_t>(std::stoi(ports.substr(dash + 1)));

                    this->rtp_port_ = rtp_port;
                    this->rtcp_port_ = rtcp_port;
                    this->transport_mode_ = RTP_OVER_UDP;

                    LOG_INFO("Parsed client ports: " + std::to_string(rtp_port) + "-" + std::to_string(rtcp_port));
                    return true;
                }
            }
            // 判断 Multicast
            else if (line.find("multicast") != std::string::npos) {
                this->transport_mode_ = RTP_OVER_MULTICAST;
                LOG_INFO("Parsed transport mode: Multicast");
                return true;
            }

            // 未识别
            LOG_ERROR("Transport line found but not parsed: " + line);
            return false;
        }
    }

    return false;
}

bool RtspRequest::ParseMediaChannel(std::string &message)
{
    channel_id_ = channel_0;

	auto iter = request_line_param_.find("url");
	if(iter != request_line_param_.end()) 
    {
		std::size_t pos = iter->second.first.find("track1");
		if (pos != std::string::npos) {
			channel_id_ = channel_1;
		}       
	}

	return true;
}

std::string RtspRequest::HandleCmdOptions(RtspRequestInfo& req)
{
    std::shared_ptr<char> res(new char[2048], std::default_delete<char[]>());
    int size = BuildOptionsRes(req,res, 1024);
    return res.get();
}

std::string RtspRequest::HandleCmdDescribe(RtspRequestInfo& req)
{
    std::string message;
    if (req.cseq < 0) return message;
    if (req.GetHeader("Content-Type") != "application/sdp") return message;
    if (req.body.empty()) return message;

    // std::string streamName = ParseStreamName(req.url);

    std::shared_ptr<char> res(new char[4096], std::default_delete<char[]>());
    int MessageSize = BuildANNOUNCERes(req,res, 4096);
    return res.get();
}

std::string RtspRequest::HandleCmdANNOUNCE(RtspRequestInfo& req)
{
    std::string err, suffix;

    std::string contentType = req.GetHeader("Content-Type");
    if (req.body.empty())
    {
        LOG_INFO("ANNOUNCE SDP body:", req.body.c_str());
    }

    suffix = rtsp::RtspUtil::GetSuffixFromSetupUrl(req.url);

    /* handle sdp */
    auto result = sdp::Sdp::Parse(req.body);
    if (!result.ok)
    {
        LOG_ERROR("Parse SDP failed, line=%zu, msg=%s",
                  result.line, result.message.c_str());
        return "";
    }

    if (media_session && media_session->GetRtspSuffix() != suffix)
        return BuildStatusResponse(req.cseq, "455 Method Not Valid in This State");
    auto session = media_session ? media_session : RtspMediaSession::CreateNew(suffix);
    if (!session->ApplySdp(result.session, &err))
    {
        LOG_ERROR("ApplySdp failed:", err.c_str());
        return BuildStatusResponse(req.cseq, "400 Bad Request");
    }
    // 先验证完整描述，再争用发布名；失败对象未注册，自动回滚。
    if (!session->Register())
        return BuildStatusResponse(req.cseq, "455 Method Not Valid in This State");
    media_session = std::move(session);

    std::shared_ptr<char> res(new char[2048], std::default_delete<char[]>());
    int size = BuildANNOUNCERes(req,res,1024);
    return res.get();
}

std::string RtspRequest::BuildStatusResponse(int cseq, const std::string& status)
{
    return "RTSP/1.0 " + status + "\r\nCSeq: " + std::to_string(cseq) +
           "\r\nContent-Length: 0\r\n\r\n";
}

std::unique_ptr<RtspRequest> RtspRequest::CreateNextPublication() const
{
    auto next = std::make_unique<RtspRequest>();
    // 保留本连接已验证的协商描述，允许 TEARDOWN 后直接 SETUP；不保留活动流注册。
    if (media_session) next->media_session = media_session->CreateNextPublication();
    return next;
}

std::string RtspRequest::HandleCmdSetup(RtspRequestInfo& req, const SetupTransportFactory& factory)
{
    last_setup_endpoint_id_ = 0;
    last_setup_rtp_channel_ = last_setup_rtcp_channel_ = 0;
    last_setup_failure_ = "";
    const auto reject = [&](const char* status, const char* reason) {
        last_setup_failure_ = reason;
        return BuildStatusResponse(req.cseq, status);
    };
    RtspTransport transport;
    if (!rtsp::RtspUtil::ParseTransport(req.GetHeader("transport"), transport) ||
        transport.multicast || transport.rtcp_mux)
        return reject("461 Unsupported Transport", "transport_header");
    const bool tcp = transport.lower_transport == "TCP";
    if ((tcp && (transport.interleaved_rtp < 0 || transport.interleaved_rtcp < 0 ||
                 transport.client_rtp_port >= 0)) ||
        (!tcp && (transport.client_rtp_port <= 0 || transport.client_rtcp_port <= 0 ||
                  transport.interleaved_rtp >= 0 || !factory)))
        return reject("461 Unsupported Transport", "transport_parameters");

    const auto suffix = rtsp::RtspUtil::GetSuffixFromSetupUrl(req.url);
    // 推流只能使用本连接声明的媒体描述，不能接管其他连接的同名流。
    if (!media_session || media_session->GetRtspSuffix() != suffix)
        return reject("404 Not Found", "publication_not_found");
    const auto track = media_session->GetTrackDescription(req.GetControlFromUrl());
    if (!track) return reject("404 Not Found", "track_not_found");
    const int track_id = track->getTrackIndex();
    if (!media_session->Register())
        return reject("455 Method Not Valid in This State", "publication_registration");
    if (media_session->GetMediaStream()->FindEndpointByTrack(track_id) != 0)
        return reject("455 Method Not Valid in This State", "track_already_bound");

    auto endpoint = std::dynamic_pointer_cast<media::SfuEndpoint>(
        utils::EndpointManager::Instance().Find(media_endpoint_id_));
    if (endpoint && setup_media_session_id_ != media_session->GetId())
        return reject("455 Method Not Valid in This State", "endpoint_session_mismatch");
    const bool new_endpoint = !endpoint;
    const auto endpoint_id = endpoint ? endpoint->Id() : utils::EndpointBase::NextEndpointId();
    const auto media_track_id = std::to_string(track_id);
    if (new_endpoint) {
        media::EncodedFrameSource source;
        source.session_id = std::to_string(media_session->GetId());
        source.stream_id = media_session->GetRtspSuffix();
        source.media_stream_id = media_session->GetId();
        endpoint = std::make_shared<media::SfuEndpoint>(
            endpoint_id, track, source, media_session->GetMediaStream()->GetFramePublisher());
        if (!endpoint->Start()) return reject("500 Internal Server Error", "endpoint_start");
    } else if (!endpoint->AddPublishedTrack(media_track_id, track)) {
        return reject("455 Method Not Valid in This State", "endpoint_add_track");
    }
    const auto rollback = [&] {
        endpoint->RemovePublishedTrack(media_track_id, false);
        if (new_endpoint) endpoint->Stop();
    };
    if (factory && !factory(endpoint_id, transport)) {
        rollback();
        return reject("461 Unsupported Transport", "transport_create");
    }
    if (!tcp && (transport.server_rtp_port <= 0 || transport.server_rtp_port > 65535 ||
                 transport.server_rtcp_port <= 0 || transport.server_rtcp_port > 65535 ||
                 transport.server_rtp_port == transport.server_rtcp_port)) {
        rollback();
        return reject("500 Internal Server Error", "invalid_server_ports");
    }
    if (new_endpoint && !utils::EndpointManager::Instance().Add(endpoint)) {
        rollback();
        return reject("500 Internal Server Error", "endpoint_registration");
    }

    const bool bound = media_session->BindTrackEndpoint(track_id, endpoint_id,
        tcp ? transport.interleaved_rtp : -1, tcp ? transport.interleaved_rtcp : -1);
    if (!bound) {
        rollback();
        if (new_endpoint) {
            media_session->UnbindTrackEndpoint(endpoint_id);
            utils::EndpointManager::Instance().Remove(endpoint_id);
        }
        return reject("500 Internal Server Error", "track_bind");
    }

    last_setup_endpoint_id_ = endpoint_id;
    media_endpoint_id_ = endpoint_id;
    setup_media_session_id_ = media_session->GetId();
    const auto session_id = std::to_string(media_session->GetId());
    if (tcp) {
        track->setInterleavedChannel(transport.interleaved_rtp, transport.interleaved_rtcp);
        last_setup_rtp_channel_ = static_cast<uint8_t>(transport.interleaved_rtp);
        last_setup_rtcp_channel_ = static_cast<uint8_t>(transport.interleaved_rtcp);
        return BuildSetupRes(std::to_string(req.cseq), session_id,
                             transport.interleaved_rtp, transport.interleaved_rtcp, "record");
    }
    std::ostringstream response;
    response << "RTSP/1.0 200 OK\r\nCSeq: " << req.cseq
             << "\r\nSession: " << session_id
             << "\r\nTransport: RTP/AVP/UDP;unicast;client_port="
             << transport.client_rtp_port << "-" << transport.client_rtcp_port
             << ";server_port=" << transport.server_rtp_port << "-" << transport.server_rtcp_port
             << ";mode=record\r\nContent-Length: 0\r\n\r\n";
    return response.str();
}

std::string RtspRequest::HandleCmdRecord(RtspRequestInfo& req)
{
    std::string cseq = req.GetHeader("CSeq");
    std::string session_id = req.GetHeader("session");

    session_id = session_id.substr(0, session_id.find(';'));
    if (!media_session || session_id != std::to_string(media_session->GetId()))
        return BuildStatusResponse(req.cseq, "454 Session Not Found");

    if (!media_session->GetMediaStream()->StartPublishing())
        return BuildStatusResponse(req.cseq, "455 Method Not Valid in This State");
    std::shared_ptr<char> res(new char[2048], std::default_delete<char[]>());
    int size = BuildRecordRes(req, res, 1024);
    return res.get();
}

std::string RtspRequest::HandleCmdPlay(RtspRequestInfo& req)
{
    (void)req;
    return {};
}

std::string RtspRequest::HandleCmdPause(RtspRequestInfo& req)
{
    (void)req;
    return {};
}

std::string RtspRequest::HandleCmdTeardown(RtspRequestInfo& req)
{
    (void)req;
    return {};
}
