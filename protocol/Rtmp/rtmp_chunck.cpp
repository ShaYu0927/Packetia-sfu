#include "rtmp_chunck.h"

#include <algorithm>
#include <utility>

namespace protocol::rtmp {
namespace {

constexpr uint32_t kMaxMessageLength = 0xffffff;
constexpr uint32_t kMaxChunkStreamId = 65599;
constexpr std::size_t kMaxBufferedBytes = 32 * 1024 * 1024;
constexpr std::size_t kMaxInboundChunkStreams = 256;

uint32_t ReadBe(const uint8_t* data, unsigned bytes)
{
    uint32_t value = 0;
    for (unsigned i = 0; i < bytes; ++i) value = (value << 8) | data[i];
    return value;
}

uint32_t ReadLe32(const uint8_t* data)
{
    return data[0] | (uint32_t{data[1]} << 8) | (uint32_t{data[2]} << 16) | (uint32_t{data[3]} << 24);
}

void WriteBe(std::vector<uint8_t>& output, uint32_t value, unsigned bytes)
{
    for (unsigned i = bytes; i > 0; --i) output.push_back(static_cast<uint8_t>(value >> ((i - 1) * 8)));
}

void WriteBasicHeader(std::vector<uint8_t>& output, uint8_t format, uint32_t id)
{
    const auto flags = static_cast<uint8_t>(format << 6);
    if (id < 64) {
        output.push_back(static_cast<uint8_t>(flags | id));
    } else {
        const uint32_t offset = id - 64;
        output.push_back(static_cast<uint8_t>(flags | (offset >= 256 ? 1 : 0)));
        output.push_back(static_cast<uint8_t>(offset));
        if (offset >= 256) output.push_back(static_cast<uint8_t>(offset >> 8));
    }
}

} // namespace

bool RtmpChunkCodec::Feed(const uint8_t* data, std::size_t size,
                          std::vector<RtmpMessage>& messages)
{
    if ((!data && size) || size > kMaxBufferedBytes - pending_.size()) return false;
    if (size) pending_.insert(pending_.end(), data, data + size);
    std::size_t offset = 0;
    while (offset < pending_.size()) {
        std::size_t consumed = 0;
        if (!ParseOne(pending_.data() + offset, pending_.size() - offset, consumed, messages)) return false;
        if (!consumed) break;
        offset += consumed;
    }
    pending_.erase(pending_.begin(), pending_.begin() + offset);
    return true;
}

bool RtmpChunkCodec::Encode(const RtmpMessage& message, std::vector<uint8_t>& output)
{
    const auto id = message.chunk_stream_id;
    if (id < 2 || id > kMaxChunkStreamId || message.payload.size() > kMaxMessageLength) return false;
    const bool extended = message.timestamp >= kMaxMessageLength;
    WriteBasicHeader(output, 0, id);
    WriteBe(output, extended ? kMaxMessageLength : message.timestamp, 3);
    WriteBe(output, static_cast<uint32_t>(message.payload.size()), 3);
    output.push_back(static_cast<uint8_t>(message.type));
    for (unsigned shift = 0; shift < 32; shift += 8)
        output.push_back(static_cast<uint8_t>(message.message_stream_id >> shift));
    if (extended) WriteBe(output, message.timestamp, 4);

    for (std::size_t offset = 0; offset < message.payload.size();) {
        if (offset) {
            WriteBasicHeader(output, 3, id);
            if (extended) WriteBe(output, message.timestamp, 4);
        }
        const auto count = std::min<std::size_t>(outbound_chunk_size_, message.payload.size() - offset);
        output.insert(output.end(), message.payload.begin() + offset,
                      message.payload.begin() + offset + count);
        offset += count;
    }
    return true;
}

void RtmpChunkCodec::SetInboundChunkSize(uint32_t size)
{
    if (size && !(size & 0x80000000U)) inbound_chunk_size_ = size;
}

void RtmpChunkCodec::SetOutboundChunkSize(uint32_t size)
{
    if (size && !(size & 0x80000000U)) outbound_chunk_size_ = size;
}

void RtmpChunkCodec::Reset()
{
    pending_.clear();
    inbound_streams_.clear();
    partial_bytes_ = 0;
    inbound_chunk_size_ = outbound_chunk_size_ = static_cast<uint32_t>(kDefaultChunkSize);
}

bool RtmpChunkCodec::ParseOne(const uint8_t* data, std::size_t size, std::size_t& consumed,
                              std::vector<RtmpMessage>& messages)
{
    const auto format = data[0] >> 6;
    uint32_t id = data[0] & 63;
    std::size_t offset = 1;
    if (id < 2) {
        const bool wide = id == 1;
        if (size < (wide ? 3U : 2U)) return true;
        id = 64U + data[offset++];
        if (wide) id += 256U * data[offset++];
    }

    const auto found = inbound_streams_.find(id);
    const auto* previous = found == inbound_streams_.end() ? nullptr : &found->second;
    const bool continuation = previous && previous->bytes_read < previous->header.message_length;
    if ((!previous && format != 0) || (continuation && format != 3)) return false;
    if (!previous && inbound_streams_.size() >= kMaxInboundChunkStreams) return false;

    auto header = previous ? previous->header : ChunkHeader{};
    uint32_t delta = previous ? previous->timestamp_delta : 0;
    constexpr std::size_t header_sizes[] = {11, 7, 3, 0};
    if (size - offset < header_sizes[format]) return true;
    if (format != 3) {
        header.format = static_cast<uint8_t>(format);
        header.chunk_stream_id = id;
        delta = ReadBe(data + offset, 3);
        header.has_extended_timestamp = delta == kMaxMessageLength;
        if (format <= 1) {
            header.message_length = ReadBe(data + offset + 3, 3);
            header.message_type = static_cast<MessageType>(data[offset + 6]);
        }
        if (format == 0) header.message_stream_id = ReadLe32(data + offset + 7);
        offset += header_sizes[format];
    }
    if (header.has_extended_timestamp) {
        if (size - offset < 4) return true;
        if (format != 3) delta = ReadBe(data + offset, 4);
        offset += 4;
    }
    if (!continuation) header.timestamp = format == 0 ? delta : previous->header.timestamp + delta;

    const auto bytes_read = continuation ? previous->bytes_read : 0U;
    const auto count = std::min(inbound_chunk_size_, header.message_length - bytes_read);
    if (size - offset < count) return true;
    if (count > kMaxBufferedBytes - partial_bytes_) return false;

    auto& stream = inbound_streams_[id];
    stream.header = header;
    stream.timestamp_delta = delta;
    stream.bytes_read = bytes_read + count;
    stream.payload.insert(stream.payload.end(), data + offset, data + offset + count);
    partial_bytes_ += count;
    consumed = offset + count;
    if (stream.bytes_read == header.message_length) {
        partial_bytes_ -= stream.payload.size();
        RtmpMessage message{id, header.timestamp, header.message_stream_id, header.message_type, {}};
        message.payload.swap(stream.payload);
        if (!ApplyControl(message)) return false;
        messages.push_back(std::move(message));
    }
    return true;
}

bool RtmpChunkCodec::ApplyControl(const RtmpMessage& message)
{
    if (message.type != MessageType::kSetChunkSize && message.type != MessageType::kAbort) return true;
    if (message.payload.size() != 4) return false;
    const auto value = ReadBe(message.payload.data(), 4);
    if (message.type == MessageType::kSetChunkSize) {
        if (!value || (value & 0x80000000U)) return false;
        SetInboundChunkSize(value);
    } else {
        const auto found = inbound_streams_.find(value);
        if (found != inbound_streams_.end()) {
            auto& stream = found->second;
            partial_bytes_ -= stream.payload.size();
            std::vector<uint8_t>().swap(stream.payload);
            stream.bytes_read = stream.header.message_length;
        }
    }
    return true;
}

} // namespace protocol::rtmp
