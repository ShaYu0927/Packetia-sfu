#include "RtspServer.h"
#include "RtspSession.h"
#include "logger.h"


RtspServer::RtspServer(EventLoop* event_loop, service::auth::RtspAuthOptions auth)
    : TcpServer(event_loop), auth_options_(std::move(auth))
{
    auth_options_.Validate();
    if (auth_options_.enabled)
        credentials_ = std::make_shared<service::auth::StaticRtspCredentialProvider>(auth_options_);
}

RtspServer::~RtspServer()
{
    Stop();
}

bool RtspServer::Start(std::string ip, uint16_t port)
{
    const bool started = TcpServer::Start(ip, port);
    LOG_EVENT(started ? BaseLogger::INFO : BaseLogger::ERR,
        started ? "rtsp_server_started" : "rtsp_server_start_failed", "RTSP listener",
        {{"listen_ip", ip}, {"listen_port", started ? GetPort() : port}, {"digest_auth", auth_options_.enabled}});
    return started;
}

TcpConnection::Ptr RtspServer:: OnConnect(SOCKET sockfd)
{
    auto conn = RtspConnection::Create(shared_from_this(),
                                       acceptor_->GetTaskScheduler().get(),
                                       sockfd);

    auto rtsp_conn = std::dynamic_pointer_cast<RtspConnection>(conn);
    if (!rtsp_conn)
    {
        LOG_EVENT(BaseLogger::ERR, "rtsp_connection_rejected", "Could not initialize RTSP connection",
            {{"fd", sockfd}});
        return conn;
    }

    std::shared_ptr<service::auth::RtspDigestAuthenticator> digest;
    if (auth_options_.enabled)
        digest = std::make_shared<service::auth::RtspDigestAuthenticator>(credentials_, auth_options_.realm,
            auth_options_.nonce_ttl_seconds, auth_options_.allow_legacy_digest);
    auto session = std::make_shared<rtsp::RtspSession>(rtsp_conn, std::move(digest));
    sessions_[sockfd] = session;
    std::weak_ptr<rtsp::RtspSession> weak_session = session;
    conn->SetReadCallback(
        [weak_session](TcpConnection::Ptr conn, BufferReader& buffer) -> bool
        {
            auto session = weak_session.lock();
            if (!session)
            {
                LOG_EVENT(BaseLogger::ERR, "rtsp_connection_rejected", "RTSP session expired",
                    {{"fd", conn->GetSocket()}});
                return false;
            }
            return session->OnRead(conn, buffer);
        });

    LOG_EVENT(BaseLogger::INFO, "rtsp_connection_opened", "RTSP signaling connected", {{"fd", sockfd}});
    return conn;
}

void RtspServer::RemoveConnection(SOCKET sockfd)
{
    auto it = sessions_.find(sockfd);
    if (it != sessions_.end())
    {
        it->second->OnClosed(0);
        sessions_.erase(it);
    }
    TcpServer::RemoveConnection(sockfd);
}
