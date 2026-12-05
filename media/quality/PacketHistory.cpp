#include "PacketHistory.h"
#include <algorithm>

namespace media
{

PacketHistory::PacketHistory(size_t max_packets)
    : max_packets_(max_packets == 0 ? 1 : max_packets)
{
}

void PacketHistory::AddPacket(const PacketSendInfo& packet)
{
    if (packet.transport_sequence < 0)
    {
        return;
    }

    const int64_t key = packet.transport_sequence;
    const auto [it, inserted] = packets_.try_emplace(key, Entry{packet});
    if (inserted)
        order_.push_back(key);
    else
        it->second.packet = packet;
    latest_sequence_ = std::max(latest_sequence_, key);

    while (order_.size() > max_packets_)
    {
        const int64_t old_key = order_.front();
        order_.pop_front();
        packets_.erase(old_key);
    }
}

bool PacketHistory::GetPacket(int64_t transport_sequence, PacketSendInfo& packet) const
{
    auto it = packets_.find(transport_sequence);
    if (it == packets_.end())
    {
        return false;
    }

    packet = it->second.packet;
    return true;
}

bool PacketHistory::GetPacketByWireSequence(uint16_t sequence, PacketSendInfo& packet) const
{
    if (latest_sequence_ < 0) return false;
    int32_t delta = static_cast<int32_t>(sequence) -
                    static_cast<int32_t>(static_cast<uint16_t>(latest_sequence_));
    if (delta > 32767) delta -= 65536;
    if (delta < -32768) delta += 65536;
    return GetPacket(latest_sequence_ + delta, packet);
}

bool PacketHistory::MarkReportedMissing(int64_t transport_sequence)
{
    const auto it = packets_.find(transport_sequence);
    if (it == packets_.end() || it->second.reported_missing) return false;
    it->second.reported_missing = true;
    return true;
}

bool PacketHistory::WasReportedMissing(int64_t transport_sequence) const
{
    const auto it = packets_.find(transport_sequence);
    return it != packets_.end() && it->second.reported_missing;
}

void PacketHistory::RemovePacket(int64_t transport_sequence)
{
    packets_.erase(transport_sequence);
}

void PacketHistory::Clear()
{
    latest_sequence_ = -1;
    order_.clear();
    packets_.clear();
}

void PacketHistory::RemoveExpired(uint64_t now_ms, uint64_t max_age_ms)
{
    for (auto it = packets_.begin(); it != packets_.end();)
    {
        const auto sent_at = it->second.packet.send_time_ms;
        if (now_ms >= sent_at && now_ms - sent_at >= max_age_ms)
            it = packets_.erase(it);
        else
            ++it;
    }
    while (!order_.empty() && !packets_.count(order_.front())) order_.pop_front();
}

}
