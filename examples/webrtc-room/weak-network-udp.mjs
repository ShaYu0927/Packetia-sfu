import {createSocket} from 'node:dgram';
import {once} from 'node:events';

const loopback = '127.0.0.1';
const ipv4UdpHeaderBytes = 28;

export const impairments = {
  'random-loss': {seed: 42, probability: 0.03},
  'burst-loss': {period: 100, length: 3},
  jitter: {seed: 42, maxDelayMs: 60},
};

// The SRTP header remains visible. Match a repeat by SSRC, timestamp and
// sequence number so an original dropped here gets a clean retry path.
export function videoImpairment(ssrc, config) {
  const seen = new Set();
  const missing = new Set();
  const stats = {originals: 0, injected_drops: 0, repeats: 0, retried_drops: 0,
    delayed: 0, max_delay_ms: 0};
  let seed = config.seed;
  function random() {
    seed = (Math.imul(seed, 1664525) + 1013904223) >>> 0;
    return seed / 2 ** 32;
  }
  function processPacket(packet, active) {
    if (packet.length < 12 || (packet[0] & 0xe0) !== 0x80 ||
        (packet[1] >= 192 && packet[1] <= 223) || packet.readUInt32BE(8) !== ssrc) return 0;
    const key = packet.readUIntBE(2, 6);
    if (seen.has(key)) {
      ++stats.repeats;
      if (missing.delete(key)) ++stats.retried_drops;
      return 0;
    }
    if (!active) return 0;
    seen.add(key);
    const index = stats.originals++;
    if ((config.probability && random() < config.probability) ||
        (config.period && index % config.period < config.length)) {
      ++stats.injected_drops;
      missing.add(key);
      return null;
    }
    if (!config.maxDelayMs) return 0;
    const delay = random() * config.maxDelayMs;
    ++stats.delayed;
    stats.max_delay_ms = Math.max(stats.max_delay_ms, delay);
    return delay;
  }
  return {stats, processPacket};
}

// Forward one subscriber's ICE, DTLS, SRTP and SRTCP through a loopback socket.
// Only SFU -> subscriber traffic uses the bottleneck. The feedback path is direct
// through the proxy, without a queue or rate limit.
export async function openDownlinkProxy(sfuPort, maxQueueMs) {
  const socket = createSocket('udp4');
  const counts = {received_packets: 0, sent_packets: 0, sent_bytes: 0,
    dropped_packets: 0, dropped_bytes: 0, reverse_packets: 0, max_queue_ms: 0};
  const queue = [];
  let impairment, active = false;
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
    const delay = impairment ? impairment.processPacket(packet, active) : 0;
    if (delay === null) return;
    // Independent delivery times allow reordering without delaying audio.
    if (impairment && (delay || queue.length)) {
      const readyAt = now + delay;
      const index = queue.findIndex(entry => entry.readyAt > readyAt);
      queue.splice(index < 0 ? queue.length : index, 0, {packet, bytes, readyAt});
      if (index === 0 || !timer) drain();
      return;
    }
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
    setProfile(bps, intervalMs, config, videoSsrc) {
      active = Boolean(config);
      if (active) impairment = videoImpairment(videoSsrc, config);
      rate = bps;
      deliveryIntervalMs = intervalMs;
      deliveryEpoch = performance.now();
      counts.max_queue_ms = 0;
    },
    snapshot() {
      if (error) throw error;
      return {...counts, queued_packets: queue.length,
        video_impairment: impairment ? {...impairment.stats} : undefined};
    },
    close() {
      clearTimeout(timer);
      socket.close();
    },
  };
}
