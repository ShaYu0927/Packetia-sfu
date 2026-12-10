#ifndef _RTSPSERVER_H_
#define _RTSPSERVER_H_

#include <memory>
#include "TcpServer.h"
#include "TcpConnection.h"
#include "RtspConnection.h"
#include "RtspSession.h"
#include "RtspDigestAuthenticator.h"



class RtspServer : public TcpServer, public std::enable_shared_from_this<RtspServer>
{
public:
    RtspServer(EventLoop* event_loop, service::auth::RtspAuthOptions auth = {});
    virtual ~RtspServer();
    bool Start(std::string ip, uint16_t port) override;
protected:
    TcpConnection::Ptr OnConnect(SOCKET sockfd) override;
    void RemoveConnection(SOCKET sockfd) override;
    std::unordered_map<int, std::shared_ptr<rtsp::RtspSession>> sessions_;
private:
    const service::auth::RtspAuthOptions auth_options_;
    std::shared_ptr<const service::auth::IRtspCredentialProvider> credentials_;
};


#endif
