#include "rtmp_publisher.h"

#include <cmath>
#include <cstring>
#include <limits>
#include <string_view>
#include <utility>

namespace protocol::rtmp {
namespace {

enum AmfType : uint8_t { Number = 0, Boolean = 1, String = 2, Object = 3,
    Null = 5, Undefined = 6, EcmaArray = 8, ObjectEnd = 9, StrictArray = 10, Date = 11, LongString = 12 };

constexpr double kConnectTransaction = 1;
constexpr double kCreateStreamTransaction = 2;

void PutShortString(std::vector<uint8_t>& out, std::string_view value)
{
    out.push_back(static_cast<uint8_t>(value.size() >> 8));
    out.push_back(static_cast<uint8_t>(value.size()));
    out.insert(out.end(), value.begin(), value.end());
}

void PutString(std::vector<uint8_t>& out, std::string_view value)
{
    out.push_back(String);
    PutShortString(out, value);
}

void PutNumber(std::vector<uint8_t>& out, double value)
{
    static_assert(sizeof(double) == sizeof(uint64_t) && std::numeric_limits<double>::is_iec559);
    uint64_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    out.push_back(Number);
    for (int shift = 56; shift >= 0; shift -= 8) out.push_back(static_cast<uint8_t>(bits >> shift));
}

std::vector<uint8_t> CommandPrefix(std::string_view name, double transaction)
{
    std::vector<uint8_t> out;
    PutString(out, name);
    PutNumber(out, transaction);
    return out;
}

std::vector<uint8_t> ConnectCommand(const RtmpPublishTarget& target)
{
    auto out = CommandPrefix("connect", kConnectTransaction);
    out.push_back(Object);
    PutShortString(out, "app");
    PutString(out, target.app);
    PutShortString(out, "type");
    PutString(out, "nonprivate");
    PutShortString(out, "flashVer");
    PutString(out, "FMLE/3.0 (compatible; Packetia)");
    PutShortString(out, "tcUrl");
    PutString(out, target.tc_url);
    PutShortString(out, "objectEncoding");
    PutNumber(out, 0);
    out.insert(out.end(), {0, 0, ObjectEnd});
    return out;
}

struct Status {
    std::string_view code;
    std::string_view level;
};

class AmfReader {
public:
    AmfReader(const uint8_t* data, size_t size) : data_(data), size_(size) {}

    bool ReadString(std::string_view& value)
    {
        return size_ && data_[0] == String && Skip(1) && ReadStringBytes(2, value);
    }

    bool ReadNumber(double& value)
    {
        uint64_t bits;
        if (!size_ || data_[0] != Number || !Skip(1) || !ReadUnsigned(8, bits)) return false;
        std::memcpy(&value, &bits, sizeof(value));
        return std::isfinite(value);
    }

    bool ReadResults(Status& status, double& stream_id)
    {
        while (size_) {
            if (data_[0] == Number) {
                if (!ReadNumber(stream_id)) return false;
            } else if (!SkipValue(0, &status)) return false;
        }
        return true;
    }

private:
    bool Skip(size_t count)
    {
        if (count > size_) return false;
        data_ += count;
        size_ -= count;
        return true;
    }

    bool ReadUnsigned(size_t bytes, uint64_t& value)
    {
        if (bytes > size_) return false;
        value = 0;
        for (size_t i = 0; i < bytes; ++i) value = (value << 8) | data_[i];
        return Skip(bytes);
    }

    bool ReadStringBytes(size_t size_bytes, std::string_view& value)
    {
        uint64_t length;
        if (!ReadUnsigned(size_bytes, length) || length > size_) return false;
        value = {reinterpret_cast<const char*>(data_), static_cast<size_t>(length)};
        return Skip(static_cast<size_t>(length));
    }

    bool ReadObject(unsigned depth, Status* status)
    {
        while (size_ >= 3) {
            if (!data_[0] && !data_[1] && data_[2] == ObjectEnd) return Skip(3);
            std::string_view key;
            if (!ReadStringBytes(2, key)) return false;
            if (status && (key == "code" || key == "level")) {
                if (!ReadString(key == "code" ? status->code : status->level)) return false;
            } else if (!SkipValue(depth + 1)) return false;
        }
        return false;
    }

    bool SkipValue(unsigned depth, Status* status = nullptr)
    {
        if (!size_ || depth >= 16) return false;
        const auto type = data_[0];
        Skip(1);
        std::string_view unused;
        uint64_t count;
        switch (type) {
            case Number: return Skip(8);
            case Boolean: return Skip(1);
            case String: return ReadStringBytes(2, unused);
            case LongString: return ReadStringBytes(4, unused);
            case Object: return ReadObject(depth, status);
            case EcmaArray: return Skip(4) && ReadObject(depth, status);
            case StrictArray:
                if (!ReadUnsigned(4, count) || count > size_) return false;
                for (uint64_t i = 0; i < count; ++i) if (!SkipValue(depth + 1)) return false;
                return true;
            case Date: return Skip(10);
            case Null:
            case Undefined: return true;
            default: return false;
        }
    }

    const uint8_t* data_;
    size_t size_;
};

bool ValidShortString(const std::string& value)
{
    return !value.empty() && value.size() <= std::numeric_limits<uint16_t>::max();
}

} // namespace

RtmpPublisher::RtmpPublisher(RtmpPublishTarget target) : target_(std::move(target)) {}

void RtmpPublisher::OnReady(RtmpSession& session)
{
    if (state_ != State::Handshake || !ValidShortString(target_.app) ||
        !ValidShortString(target_.stream) || !ValidShortString(target_.tc_url)) {
        Fail(session, "invalid RTMP publish target or session");
        return;
    }
    session_ = session.weak_from_this();
    state_ = State::Connecting;
    SendCommand(session, 0, ConnectCommand(target_));
}

void RtmpPublisher::OnMessage(RtmpSession& session, const RtmpMessage& message)
{
    const auto& payload = message.payload;
    size_t offset = 0;
    if (message.type == MessageType::kCommandAmf3 && !payload.empty() && payload[0] == 0) {
        offset = 1;
    } else if (message.type != MessageType::kCommandAmf0) {
        return;
    }
    if (payload.size() <= offset) return;

    AmfReader reader(payload.data() + offset, payload.size() - offset);
    std::string_view command;
    if (!reader.ReadString(command) || (command != "_result" && command != "_error" && command != "onStatus")) return;
    double transaction;
    double stream_id = 0;
    Status status;
    if (!reader.ReadNumber(transaction) || !reader.ReadResults(status, stream_id))
    {
        Fail(session, "malformed RTMP publish response");
        return;
    }

    if (state_ == State::Connecting && transaction == kConnectTransaction)
    {
        if (command != "_result" || status.code != "NetConnection.Connect.Success") {
            Fail(session, "RTMP connect rejected");
            return;
        }
        state_ = State::CreatingStream;
        auto out = CommandPrefix("createStream", kCreateStreamTransaction);
        out.push_back(Null);
        SendCommand(session, 0, std::move(out));
    } else if (state_ == State::CreatingStream && transaction == kCreateStreamTransaction) {
        if (command != "_result" || stream_id < 1 || stream_id > std::numeric_limits<uint32_t>::max() ||
            std::floor(stream_id) != stream_id) {
            Fail(session, "RTMP createStream rejected");
            return;
        }
        stream_id_ = static_cast<uint32_t>(stream_id);
        state_ = State::Publishing;
        auto out = CommandPrefix("publish", 0);
        out.push_back(Null);
        PutString(out, target_.stream);
        PutString(out, "live");
        SendCommand(session, stream_id_, std::move(out));
    } else if ((state_ == State::Publishing || state_ == State::Live) &&
               (message.message_stream_id == stream_id_ || message.message_stream_id == 0)) {
        if (command == "onStatus" && status.code == "NetStream.Publish.Start") state_ = State::Live;
        else if ((command == "_error" && transaction == 0) || status.level == "error" ||
                 status.code == "NetStream.Unpublish.Success")
            Fail(session, "RTMP publish rejected or ended by server");
    }
}

bool RtmpPublisher::SendVideo(uint32_t timestamp_ms, std::vector<uint8_t> payload)
{
    if (state_ != State::Live || payload.empty()) return false;
    if (const auto session = session_.lock()) {
        if (session->Send({6, timestamp_ms, stream_id_, MessageType::kVideo, std::move(payload)})) return true;
        Fail(*session, "RTMP video send failed");
    }
    return false;
}

void RtmpPublisher::SendCommand(RtmpSession& session, uint32_t stream_id, std::vector<uint8_t> payload)
{
    if (!session.Send({3, 0, stream_id, MessageType::kCommandAmf0, std::move(payload)}))
        Fail(session, "RTMP command send failed");
}

void RtmpPublisher::OnClosed(RtmpSession&, int)
{
    if (state_ != State::Failed) state_ = State::Closed;
}

void RtmpPublisher::Fail(RtmpSession& session, const char* error)
{
    error_ = error;
    state_ = State::Failed;
    session.Close();
}

} // namespace protocol::rtmp
