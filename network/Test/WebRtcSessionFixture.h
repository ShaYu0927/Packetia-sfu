#pragma once

#include "WebRtcSession.h"

#include <stdexcept>
#include <utility>

namespace webrtc_test
{
using namespace protocol::webrtc;
using SendResult = network::transport::DatagramSendResult;

inline void Require(bool ok)
{
    if (!ok) throw std::runtime_error("WebRTC test fixture setup failed");
}

class Datagram final : public network::transport::IDatagramTransport
{
public:
    uint64_t Id() const noexcept override { return 10; }
    bool IsWritable() const noexcept override { return writable; }
    SendResult SendDatagram(const network::SocketAddr&, const uint8_t* data, size_t size) override
    {
        last.assign(data, data + size);
        ++sent;
        return writable ? SendResult::Ok : SendResult::Closed;
    }
    void SetDatagramSink(std::weak_ptr<network::transport::IDatagramSink> value) override { sink = value; }
    void Close() override { writable = false; }
    bool writable = true;
    int sent = 0;
    std::vector<uint8_t> last;
    std::weak_ptr<network::transport::IDatagramSink> sink;
};

class Dtls final : public DtlsTransport
{
public:
    DtlsParameters LocalParameters() const override
    {
        DtlsParameters result;
        result.fingerprints.push_back({"sha-256", "LOCAL-FINGERPRINT"});
        return result;
    }
    bool Configure(const DtlsParameters& remote, DtlsSetup role) override
    {
        configuredRemote = remote;
        configuredRole = role;
        return configureOk;
    }
    bool Start(SendCallback callback) override { ++starts; send = std::move(callback); return startOk; }
    bool HandleDatagram(const uint8_t*, size_t) override { connected = handshakeOk; return handshakeOk; }
    bool Tick(uint64_t) override { return tickOk; }
    bool IsConnected() const noexcept override { return connected; }
    bool ExportSrtpKeys(SrtpKeyingMaterial& keys) const override
    {
        keys.profile = 1;
        keys.sendKey.assign(30, 1);
        keys.receiveKey.assign(30, 2);
        return exportOk;
    }
    void Close() noexcept override { connected = false; send = {}; ++closes; }
    bool connected = false, configureOk = true, startOk = true;
    bool handshakeOk = true, tickOk = true, exportOk = true;
    int starts = 0, closes = 0;
    DtlsParameters configuredRemote;
    DtlsSetup configuredRole = DtlsSetup::Unspecified;
    SendCallback send;
};

// Identity transformation is ONLY a test double, never a crypto implementation.
class Srtp final : public SrtpTransport
{
public:
    bool Configure(const SrtpKeyingMaterial& keys) override
    {
        Require(keys.sendKey != keys.receiveKey);
        ++installs;
        return configureOk;
    }
    bool UnprotectRtp(std::vector<uint8_t>&) override { ++decrypts; return authenticate; }
    bool UnprotectRtcp(std::vector<uint8_t>&) override { ++decrypts; return authenticate; }
    bool ProtectRtp(std::vector<uint8_t>& packet) override { packet.push_back(0xaa); return true; }
    bool ProtectRtcp(std::vector<uint8_t>& packet) override { packet.push_back(0xbb); return true; }
    void Close() noexcept override { ++closes; }
    int installs = 0, decrypts = 0, closes = 0;
    bool authenticate = true, configureOk = true;
};

class Sink final : public IMediaPacketSink
{
public:
    MediaPacketIngressResult OnMediaPacket(ReceivedMediaPacket packet) override
    {
        packets.push_back(std::move(packet));
        return MediaPacketIngressResult::Accepted;
    }
    std::vector<ReceivedMediaPacket> packets;
};

inline WebRtcMediaDescription Audio()
{
    WebRtcMediaDescription media;
    media.mid = "audio";
    media.media = "audio";
    media.port = 9;
    media.proto = "UDP/TLS/RTP/SAVPF";
    media.fmts = {"111"};
    media.rtcpMux = true;
    media.codecs.push_back({111, "opus", 48000, 2, "minptime=10", {{"nack", ""}}});
    return media;
}

inline WebRtcSessionDescription Offer()
{
    WebRtcSessionDescription offer;
    offer.origin.sess_id = "1234";
    offer.origin.sess_version = "1";
    offer.ice.ufrag = "remote";
    offer.ice.pwd = std::string(24, 'r');
    offer.dtls.setup = DtlsSetup::ActPass;
    offer.dtls.fingerprints.push_back({"sha-256", "REMOTE-FINGERPRINT"});
    offer.bundle.mids = {"audio"};
    offer.medias.push_back(Audio());
    return offer;
}

inline WebRtcSessionOptions Options()
{
    WebRtcSessionOptions options;
    options.ice.ufrag = "local";
    options.ice.pwd = std::string(24, 'l');
    options.ice.candidates = {"1 1 udp 2130706431 192.0.2.1 5000 typ host"};
    options.ice.endOfCandidates = true;
    options.medias.push_back(Audio());
    return options;
}

struct Fixture
{
    std::shared_ptr<Datagram> udp = std::make_shared<Datagram>();
    std::shared_ptr<WebRtcTransport> transport = std::make_shared<WebRtcTransport>(20, udp);
    std::shared_ptr<Sink> sink = std::make_shared<Sink>();
    Dtls* dtls = nullptr;
    Srtp* srtp = nullptr;
    std::shared_ptr<WebRtcSession> session;
    network::SocketAddr peer = network::SocketAddr::FromIPPort("192.0.2.2", 6000);

    explicit Fixture(WebRtcSessionOptions options = Options())
    {
        auto d = std::make_unique<Dtls>();
        auto s = std::make_unique<Srtp>();
        dtls = d.get(); srtp = s.get();
        session = std::make_shared<WebRtcSession>(transport, std::move(d), std::move(s), sink, std::move(options));
    }
    void Start(WebRtcSessionDescription offer = Offer())
    {
        WebRtcSessionDescription answer;
        if (!session->ApplyRemoteOffer(offer)) throw std::runtime_error(session->LastError());
        if (!session->CreateLocalAnswer(answer)) throw std::runtime_error(session->LastError());
        Require(session->start());
    }
    void Deliver(std::vector<uint8_t> data, const network::SocketAddr& from)
    {
        transport->OnDatagram({10, 1234, from, data.data(), data.size()});
    }
    void Handshake()
    {
        // Model ICE's selected-peer output at the transport boundary. Real
        // authenticated STUN nomination is covered by the ICE integration test.
        Require(transport->SelectPeer(peer));
        std::vector<uint8_t> record(13);
        record[0] = 22; record[1] = 0xfe; record[2] = 0xfd;
        Deliver(record, peer);
    }
};
} // namespace webrtc_test
