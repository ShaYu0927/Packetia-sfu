#include "SipServer.h"

#include "logger.h"

#include <utility>

SipServer::SipServer(EventLoop* event_loop, sip::ApplicationHandler application_handler,
                     sip::InviteHandler invite_handler)
    : TcpServer(event_loop), application_handler_(std::move(application_handler)),
      invite_handler_(std::move(invite_handler))
{
    LOG_INFO("SipServer created with event loop: ", reinterpret_cast<uintptr_t>(event_loop));

}

SipServer::~SipServer() { Stop(); }

TcpConnection::Ptr SipServer::OnConnect(SOCKET sockfd)
{
    LOG_INFO("New SIP connection established, sockfd=", sockfd);
    if (invite_handler_ && (!application_scheduler_ || application_scheduler_->IsStopped()))
        application_scheduler_ = event_loop_->GetTaskScheduler();
    auto conn = std::make_shared<TcpConnection>(acceptor_->GetTaskScheduler().get(), sockfd);
    auto session = std::make_shared<sip::SipSession>(conn, application_handler_, invite_handler_, application_scheduler_);
    sessions_[sockfd] = session;

    std::weak_ptr<sip::SipSession> weak_session = session;
    conn->SetReadCallback([weak_session](TcpConnection::Ptr current, BufferReader& buffer) {
        auto active = weak_session.lock();
        return active && active->OnRead(std::move(current), buffer);
    });
    return conn;
}

void SipServer::RemoveConnection(SOCKET sockfd)
{
    auto it = sessions_.find(sockfd);
    if (it != sessions_.end())
    {
        it->second->OnClosed(0);
        sessions_.erase(it);
    }
    TcpServer::RemoveConnection(sockfd);
}
