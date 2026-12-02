import {createSocket} from 'node:dgram';
import {once} from 'node:events';

const loopback = '127.0.0.1';
const ipv4UdpHeaderBytes = 28;

// Forward one subscriber's ICE, DTLS, SRTP and SRTCP through a loopback socket.
// Only SFU -> subscriber traffic uses the bottleneck. The feedback path is direct
// through the proxy, without a queue or rate limit.
export async function openDownlinkProxy(sfuPort, maxQueueMs) {
  const socket = createSocket('udp4');
  const counts = {received_packets: 0, sent_packets: 0, sent_bytes: 0,
    dropped_packets: 0, dropped_bytes: 0, reverse_packets: 0, max_queue_ms: 0};
  const queue = [];
  let viewer, rate = 0, deliveryIntervalMs = 0, deliveryEpoch = 0, timer, error;

  function send(packet, port, address) {
    socket.send(packet, port, address, failure => {if (failure) error = failure;});
  }

  function drain() {
    clearTimeout(timer);
    timer = undefined;
    const now = performance.now();
    while (queue.length && queue[0].readyAt <= now) {
      const {packet, bytes} = queue.shift();
      send(packet, viewer.port, viewer.address);
      ++counts.sent_packets;
      counts.sent_bytes += bytes;
    }
    if (queue.length) timer = setTimeout(drain, Math.ceil(queue[0].readyAt - now));
  }

  socket.on('error', failure => {error = failure;});
  socket.on('message', (packet, source) => {
    if (source.address !== loopback || source.port !== sfuPort) {
      viewer ??= source;
      if (source.port !== viewer.port || source.address !== viewer.address) return;
      ++counts.reverse_packets;
      send(packet, sfuPort, loopback);
      return;
    }
    if (!viewer) return;
    ++counts.received_packets;
    const now = performance.now();
    const bytes = packet.length + ipv4UdpHeaderBytes;
    const previous = queue.at(-1);
    const startsAt = Math.max(now, previous?.linkReadyAt ?? now);
    const waitMs = startsAt - now;
    if (waitMs > maxQueueMs) {
      ++counts.dropped_packets;
      counts.dropped_bytes += bytes;
      return;
    }
    counts.max_queue_ms = Math.max(counts.max_queue_ms, waitMs);
    const linkReadyAt = startsAt + (rate ? bytes * 8000 / rate : 0);
    const deliveryAt = deliveryIntervalMs
      ? deliveryEpoch + Math.ceil((linkReadyAt - deliveryEpoch) / deliveryIntervalMs) * deliveryIntervalMs
      : linkReadyAt;
    queue.push({packet, bytes, linkReadyAt, readyAt: Math.max(deliveryAt, previous?.readyAt ?? now)});
    if (!timer) drain();
  });

  socket.bind(0, loopback);
  await once(socket, 'listening');
  return {
    port: socket.address().port,
    setProfile(bps, intervalMs) {
      rate = bps;
      deliveryIntervalMs = intervalMs;
      deliveryEpoch = performance.now();
      counts.max_queue_ms = 0;
    },
    snapshot() {
      if (error) throw error;
      return {...counts, queued_packets: queue.length};
    },
    close() {
      clearTimeout(timer);
      socket.close();
    },
  };
}
