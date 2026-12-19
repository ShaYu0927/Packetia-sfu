#include "RtspConnection.h"
#include "logger.h"


RtspConnection::RtspConnection(std::shared_ptr<RtspServer> rtsp_server, TaskScheduler *task_scheduler, SOCKET sockfd)
    : TcpConnection(task_scheduler, sockfd)
    , rtsp_server_(rtsp_server)
    ,task_scheduler_(task_scheduler)
{
    active_ = true;
}

std::shared_ptr<RtspConnection> RtspConnection::Create(std::shared_ptr<RtspServer> rtsp_server, TaskScheduler *task_scheduler, SOCKET sockfd)
{
    auto conn = std::shared_ptr<RtspConnection>(new RtspConnection(rtsp_server, task_scheduler, sockfd));
    return conn;
}

RtspConnection::~RtspConnection()
{
}


void RtspConnection::SendRtspMessage(std::shared_ptr<char>, uint32_t size)
{
    LOG_EVENT(BaseLogger::DEBUG, "rtsp_message_inspected", "RTSP message metadata",
        {{"fd", GetSocket()}, {"message_bytes", size}});
}

bool RtspConnection::onRead(BufferReader &buffer)
{
    return true;
}

