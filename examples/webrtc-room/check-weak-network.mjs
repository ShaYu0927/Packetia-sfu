import assert from 'node:assert/strict';
import {mkdir, writeFile} from 'node:fs/promises';
import {resolve} from 'node:path';
import {setTimeout as delay} from 'node:timers/promises';
import {fileURLToPath} from 'node:url';
import {chromium} from 'playwright';
import {readDemoSettings} from './demo-config.mjs';
import {readQosLog, selectRoom, summarizeQos, summarizeVideoEvents} from './qos-log.mjs';
import {impairments, openDownlinkProxy} from './weak-network-udp.mjs';
import {agePercentiles, installVideoAgeMeter, summarizeVideoAge} from './video-age.mjs';

const {httpPort, mediaPort, publicIp} = readDemoSettings();
assert.equal(publicIp, '127.0.0.1', 'Start a local demo with a loopback media candidate');
const directory = fileURLToPath(new URL('.', import.meta.url));
const now = new Date();
const artifactDir = resolve(directory, 'artifacts', `weak-network-${now.toISOString().replaceAll(':', '-')}-${process.pid}`);
const room = `weak-network-${now.getTime()}-${process.pid}`;
const maxQueueMs = 150;
const profile = process.env.PACKETIA_WEAK_NETWORK_PROFILE ?? 'video';
const simulcast = process.env.PACKETIA_SIMULCAST === '1';
const measureVideoAge = process.env.PACKETIA_VIDEO_AGE === '1';
const videoAgeEpochMs = now.getTime();
const profiles = ['video', 'audio', ...Object.keys(impairments)];
assert.ok(profiles.includes(profile), 'PACKETIA_WEAK_NETWORK_PROFILE must be one of ' + profiles.join(', '));
const impairment = impairments[profile];
const targetText = process.env.PACKETIA_AUDIO_JITTER_BUFFER_TARGET_MS;
const audioTargetMs = targetText === undefined ? null : Number(targetText);
assert.ok(audioTargetMs === null || (targetText.trim() && Number.isFinite(audioTargetMs) &&
  audioTargetMs >= 0 && audioTargetMs <= 4000), 'Audio buffer target must be 0–4000 ms');
const stages = impairment ? [
  {name: 'baseline', seconds: 6},
  {name: profile, impairment, seconds: 15},
  {name: 'recovery', seconds: 12},
] : profile === 'audio' ? [
  {name: 'audio-baseline', deliveryMs: 0, seconds: 16},
  {name: 'audio-batch-20ms', deliveryMs: 20, seconds: 16},
  {name: 'audio-batch-40ms', deliveryMs: 40, seconds: 16},
  {name: 'audio-recovery', deliveryMs: 0, seconds: 16},
] : [
  {name: 'baseline', bps: 0, seconds: 8},
  {name: 'bottleneck', bps: 120_000, seconds: 12},
  {name: 'partial-recovery', bps: 700_000, seconds: 18},
  {name: 'unlimited-recovery', bps: 0, seconds: 12},
];
const result = {room, profile, simulcast, audio_jitter_buffer_target_ms: audioTargetMs,
  video_age: {enabled: measureVideoAge, epoch_ms: videoAgeEpochMs,
    scope: 'Same-host synthetic canvas draw to browser presentation; not camera-to-screen latency'},
  generated_at: now.toISOString(), max_queue_ms: maxQueueMs, phases: []};
const browserServers = [];
const pageErrors = [];
const executablePath = process.env.PACKETIA_CHROME_EXECUTABLE;
const chromeOptions = {
  ...(executablePath ? {executablePath} : {channel: 'chrome'}),
  args: ['--use-fake-device-for-media-stream=fps=60', '--use-fake-ui-for-media-stream',
    '--autoplay-policy=no-user-gesture-required'],
};

// This init script runs only in the viewer. Replace the SFU's host candidate in
// the local copy of the answer, preserving DTLS/SRTP and all signaling upstream.
function routeViewerThroughProxy({mediaPort, proxyPort}) {
  window.RTCPeerConnection = class extends RTCPeerConnection {
    constructor(options) {
      super({...options, iceServers: []});
      window.weakNetworkReceiver = this;
    }

    setRemoteDescription(description) {
      const lines = description.sdp.split('\r\n');
      let matched = false;
      const rewritten = lines.map(line => {
        if (!line.startsWith('a=candidate:')) return line;
        const fields = line.split(' ');
        if (fields[2]?.toLowerCase() !== 'udp' || fields[4] !== '127.0.0.1' ||
            Number(fields[5]) !== mediaPort || fields[7] !== 'host')
          throw new Error('Unexpected SFU candidate in the local demo');
        matched = true;
        fields[5] = String(proxyPort);
        return fields.join(' ');
      });
      if (!matched) throw new Error('SFU answer has no loopback UDP candidate');
      return super.setRemoteDescription({type: description.type, sdp: rewritten.join('\r\n')});
    }
  };
}

// Chrome's fake camera has long low-motion sections. Keep the offered load
// above the bottleneck with a repeatable motion source and retain fake audio.
function useMotionSource() {
  window.RTCPeerConnection = class extends RTCPeerConnection {
    setRemoteDescription(description) {
      let video = false;
      const sdp = description.sdp.split('\r\n').map(line => {
        if (line.startsWith('m=')) video = line.startsWith('m=video ');
        return video && line.startsWith('a=fmtp:')
          ? `${line};x-google-min-bitrate=380;x-google-start-bitrate=450`
          : line;
      }).join('\r\n');
      return super.setRemoteDescription({type: description.type, sdp});
    }
  };
  const devices = navigator.mediaDevices;
  const getUserMedia = devices.getUserMedia.bind(devices);
  devices.getUserMedia = async constraints => {
    if (!constraints.video) return getUserMedia(constraints);
    const stream = await getUserMedia({audio: constraints.audio});
    const canvas = document.createElement('canvas');
    canvas.width = 640;
    canvas.height = 360;
    const context = canvas.getContext('2d');
    let seed = 1;
    const draw = () => {
      for (let y = 0; y < canvas.height; y += 16) {
        for (let x = 0; x < canvas.width; x += 16) {
          seed = (Math.imul(seed, 1664525) + 1013904223) >>> 0;
          const shade = seed >>> 24;
          context.fillStyle = `rgb(${shade}, ${shade}, ${shade})`;
          context.fillRect(x, y, 16, 16);
        }
      }
      window.packetiaVideoAge?.draw(context);
    };
    draw();
    const track = canvas.captureStream(30).getVideoTracks()[0];
    const timer = setInterval(() => {
      if (track.readyState === 'ended') clearInterval(timer);
      else draw();
    }, 1000 / 30);
    stream.addTrack(track);
    return stream;
  };
}

async function openPage(role, proxyPort) {
  const server = await chromium.launchServer(chromeOptions);
  browserServers.push(server);
  const browser = await chromium.connect(server.wsEndpoint());
  const context = await browser.newContext({permissions: ['camera', 'microphone']});
  if (measureVideoAge && !proxyPort)
    await context.addInitScript(installVideoAgeMeter, {epochMs: videoAgeEpochMs, mode: 'source'});
  if (proxyPort) await context.addInitScript(routeViewerThroughProxy, {mediaPort, proxyPort});
  else await context.addInitScript(useMotionSource);
  const page = await context.newPage();
  page.on('pageerror', error => pageErrors.push(error.message));
  await page.goto(`http://127.0.0.1:${httpPort}`);
  await page.locator('#room').fill(room);
  await page.locator('#role').selectOption(role);
  await page.locator('#join').click();
  await page.waitForFunction(() => document.getElementById('connection').textContent === 'Joined');
  return page;
}

async function sample(publisher, viewer, proxy) {
  const [send, receive] = await Promise.all([
    publisher.evaluate(async () => (await window.demo.stats()).publish),
    viewer.evaluate(async () => {
      const state = (await window.demo.stats()).subscribe;
      const report = await window.weakNetworkReceiver.getStats();
      const transport = [...report.values()].find(stat => stat.type === 'transport' && stat.selectedCandidatePairId);
      const pair = report.get(transport?.selectedCandidatePairId);
      const remote = report.get(pair?.remoteCandidateId);
      const video = [...report.values()].find(stat => stat.type === 'inbound-rtp' && stat.kind === 'video');
      const audio = [...report.values()].find(stat => stat.type === 'inbound-rtp' && stat.kind === 'audio');
      return {state, remote_port: remote?.port, remote_protocol: remote?.protocol,
        frame_age: window.packetiaVideoAge?.snapshot() ?? null,
        video: video ? {ssrc: video.ssrc, width: video.frameWidth, height: video.frameHeight,
          id: video.id, delay_seconds: video.jitterBufferDelay ?? null,
          target_seconds: video.jitterBufferTargetDelay ?? null,
          minimum_seconds: video.jitterBufferMinimumDelay ?? null,
          emitted: video.jitterBufferEmittedCount ?? null,
          nack: video.nackCount, pli: video.pliCount,
          jitter_ms: video.jitter * 1000, retransmitted: video.retransmittedPacketsReceived ?? null,
          rtx_negotiated: /^a=rtpmap:\d+ rtx\/90000/im.test(window.weakNetworkReceiver.remoteDescription.sdp)} : null,
        freeze_count: video?.freezeCount ?? null, freeze_seconds: video?.totalFreezesDuration ?? null,
        audio: audio ? {id: audio.id, ssrc: audio.ssrc, jitter_seconds: audio.jitter ?? null,
          delay_seconds: audio.jitterBufferDelay ?? null, target_seconds: audio.jitterBufferTargetDelay ?? null,
          minimum_seconds: audio.jitterBufferMinimumDelay ?? null, emitted: audio.jitterBufferEmittedCount ?? null,
          concealed: audio.concealedSamples ?? null, received: audio.totalSamplesReceived ?? null,
          inserted: audio.insertedSamplesForDeceleration ?? null, removed: audio.removedSamplesForAcceleration ?? null} : null};
    }),
  ]);
  assert.equal(receive.remote_protocol, 'udp');
  assert.equal(receive.remote_port, proxy.port, 'Subscriber is bypassing the UDP bottleneck');
  return {at_ms: Date.now(), send, receive, proxy: proxy.snapshot()};
}

function summarizeAudio(samples) {
  const first = samples[0].receive.audio;
  const last = samples.at(-1).receive.audio;
  const delta = key => first && last && first.id === last.id && first.ssrc === last.ssrc &&
    Number.isFinite(first[key]) && Number.isFinite(last[key]) && last[key] >= first[key] ? last[key] - first[key] : null;
  const emitted = delta('emitted');
  const delayMs = key => emitted > 0 && delta(key) !== null ? delta(key) * 1000 / emitted : null;
  const jitter = samples.map(sample => sample.receive.audio?.jitter_seconds).filter(Number.isFinite);
  return {jitter_buffer_ms: delayMs('delay_seconds'), jitter_buffer_target_ms: delayMs('target_seconds'),
    jitter_buffer_minimum_ms: delayMs('minimum_seconds'), max_reported_jitter_ms: jitter.length ? 1000 * Math.max(...jitter) : null,
    received_samples: delta('received'), concealed_samples: delta('concealed'),
    inserted_samples: delta('inserted'), removed_samples: delta('removed')};
}

function summarizeVideoProgress(samples, startedAtMs) {
  let firstDecodedAt = null;
  let decodedWindows = 0;
  let quietMs = 0;
  let longestQuietMs = 0;
  for (let index = 1; index < samples.length; ++index) {
    const previous = samples[index - 1];
    const current = samples[index];
    if (current.receive.state.frames > previous.receive.state.frames) {
      firstDecodedAt ??= current.at_ms;
      ++decodedWindows;
      quietMs = 0;
    } else if (firstDecodedAt !== null) {
      quietMs += current.at_ms - previous.at_ms;
      longestQuietMs = Math.max(longestQuietMs, quietMs);
    }
  }
  return {
    first_decoded_frames_ms: firstDecodedAt === null ? null : firstDecodedAt - startedAtMs,
    video_windows_with_decoded_frames: decodedWindows,
    video_longest_no_decode_ms_after_progress: firstDecodedAt === null ? null : longestQuietMs,
    video_trailing_no_decode_ms_after_progress: firstDecodedAt === null ? null : quietMs,
  };
}

function summarizePhase({samples, started_at_ms, ended_at_ms}, records) {
  const first = samples[0];
  const last = samples.at(-1);
  const seconds = (last.at_ms - first.at_ms) / 1000;
  const inPhase = records.filter(record => {
    const timestamp = Date.parse(record.timestamp);
    return timestamp >= started_at_ms && timestamp < ended_at_ms;
  });
  const targets = inPhase.filter(record => record.event === 'qos_sample' && record.data.bwe_estimate_valid)
    .map(record => record.data.target_bitrate_bps).filter(Number.isFinite);
  const states = inPhase.filter(record => record.event === 'qos_track_state');
  const resumed = states.find(record => record.data.to === 'forwarding');
  const videoDelta = key => {
    const a = first.receive.video, b = last.receive.video;
    return a && b && a.ssrc === b.ssrc && Number.isFinite(a[key]) && Number.isFinite(b[key]) &&
      b[key] >= a[key] ? b[key] - a[key] : null;
  };
  const jitter = samples.map(s => s.receive.video?.jitter_ms).filter(Number.isFinite);
  const emitted = videoDelta('emitted');
  const bufferMs = key => emitted > 0 && videoDelta(key) !== null ? videoDelta(key) * 1000 / emitted : null;
  return {
    video_playout: {jitter_buffer_ms: bufferMs('delay_seconds'),
      jitter_buffer_target_ms: bufferMs('target_seconds'), jitter_buffer_minimum_ms: bufferMs('minimum_seconds')},
    video_nacks: videoDelta('nack'), video_plis: videoDelta('pli'),
    video_retransmitted_received: videoDelta('retransmitted'),
    video_rtx_negotiated: last.receive.video?.rtx_negotiated ?? null,
    video_max_jitter_ms: jitter.length ? Math.max(...jitter) : null,
    video_impairment_totals: last.proxy.video_impairment,
    min_bwe_target_bps: targets.length ? Math.min(...targets) : null,
    twcc_samples: inPhase.filter(r => r.event === 'qos_sample' && r.data.feedback_source === 'twcc' &&
      r.data.feedback_valid && r.data.bwe_estimate_valid).length,
    video_fps: (last.receive.state.frames - first.receive.state.frames) / seconds,
    ...summarizeVideoProgress(samples, started_at_ms),
    ...summarizeVideoEvents(inPhase, started_at_ms),
    audio_bytes: last.receive.state.audioBytes - first.receive.state.audioBytes,
    audio_windows_with_packets: samples.slice(1).filter((entry, index) =>
      entry.receive.state.audioBytes > samples[index].receive.state.audioBytes).length,
    audio_playout: summarizeAudio(samples),
    publisher_rtp_payload_bps: (last.send.sentBytes - first.send.sentBytes) * 8 / seconds,
    downlink_ip_bps: (last.proxy.sent_bytes - first.proxy.sent_bytes) * 8 / seconds,
    downlink_dropped_packets: last.proxy.dropped_packets - first.proxy.dropped_packets,
    max_queue_wait_ms: last.proxy.max_queue_ms,
    video_freezes: first.receive.freeze_count === null || last.receive.freeze_count === null ? null :
      last.receive.freeze_count - first.receive.freeze_count,
    final_bwe_target_bps: targets.at(-1) ?? null,
    track_transitions: states.map(record => ({from: record.data.from, to: record.data.to, reason: record.data.reason,
      media_generation: record.data.media_generation ?? null,
      pacer_discarded_packets: record.data.pacer_discarded_packets ?? null,
      elapsed_ms: Date.parse(record.timestamp) - started_at_ms})),
    first_forwarding_ms: resumed ? Date.parse(resumed.timestamp) - started_at_ms : null,
    video_pauses_while_forwarding: states.filter(record =>
      record.data.from === 'forwarding' && record.data.to === 'paused').length,
    probe_targets_bps: inPhase.filter(record => record.event === 'qos_probe_started').map(record => record.data.total_pacing_bps),
    probe_outcomes: inPhase.filter(record => record.event === 'qos_probe_result').map(record => record.data.outcome),
    probe_results: inPhase.filter(record => record.event === 'qos_probe_result').map(record => record.data),
  };
}

await mkdir(artifactDir, {recursive: true});
let proxy;
let viewer;
try {
  proxy = await openDownlinkProxy(mediaPort, maxQueueMs);
  const publisher = await openPage('publisher');
  viewer = await openPage('viewer', proxy.port);
  await publisher.locator('#framerate').selectOption('30');
  await publisher.locator('#max-bitrate').fill('500');
  if (simulcast) await publisher.evaluate(() => {
    const add = RTCPeerConnection.prototype.addTransceiver;
    RTCPeerConnection.prototype.addTransceiver = function(track, options) {
      if (track.kind === 'video' && options?.direction === 'sendonly') {
        options = {...options, sendEncodings: [
          {rid: 'q', maxBitrate: 60000, maxFramerate: 15, scaleResolutionDownBy: 4},
          {rid: 'f', ...options.sendEncodings[0], scaleResolutionDownBy: 1},
        ]};
      }
      return add.call(this, track, options);
    };
  });
  await publisher.evaluate(() => window.demo.publish());
  await viewer.waitForFunction(() => !document.getElementById('watch').disabled);
  await viewer.evaluate(() => window.demo.watch());
  await viewer.waitForFunction(() => Number(document.getElementById('frames').textContent) >= 30);
  if (measureVideoAge) {
    await viewer.evaluate(installVideoAgeMeter, {epochMs: videoAgeEpochMs, mode: 'viewer'});
    await viewer.waitForFunction(() => window.packetiaVideoAge.snapshot().valid_frames >= 3);
  }
  if (audioTargetMs !== null) await viewer.evaluate(targetMs => {
    const receiver = window.weakNetworkReceiver.getReceivers().find(item => item.track.kind === 'audio');
    if (!receiver || !('jitterBufferTarget' in receiver)) throw new Error('Audio jitterBufferTarget is unavailable');
    receiver.jitterBufferTarget = targetMs;
    if (receiver.jitterBufferTarget !== targetMs) throw new Error('Audio buffer target was not accepted');
  }, audioTargetMs);
  for (const {name, bps = 0, deliveryMs = 0, seconds, impairment: config} of stages) {
    const ssrc = result.phases.at(-1)?.samples.at(-1)?.receive.video?.ssrc;
    if (config) assert.ok(Number.isInteger(ssrc), 'No video SSRC for impairment');
    proxy.setProfile(bps, deliveryMs, config, ssrc);
    const phase = {name, impairment: config, capacity_bps: bps || null, delivery_interval_ms: deliveryMs,
      started_at_ms: Date.now(), samples: []};
    result.phases.push(phase);
    console.log(`Measuring ${name} (${bps ? `${bps / 1000} kbps` : 'unlimited'}, ${seconds}s)`);
    phase.samples.push(await sample(publisher, viewer, proxy));
    for (let second = 1; second <= seconds; ++second) {
      await delay(Math.max(0, phase.started_at_ms + second * 1000 - Date.now()));
      phase.samples.push(await sample(publisher, viewer, proxy));
    }
    phase.ended_at_ms = Date.now();
  }

  const trace = process.env.PACKETIA_QOS_TRACE_FILE || resolve(directory, 'artifacts/server-qos.jsonl');
  const records = selectRoom(await readQosLog(trace), room);
  const receiverId = result.phases[0].samples[0].receive.state.sessionId;
  const subscription = records.find(record => record.event === 'qos_session' &&
    record.data.role === 'subscribe' && record.data.transport_id === receiverId);
  assert.ok(subscription, 'No SFU diagnostics for the subscriber');
  const downlink = records.filter(record => record.pid === subscription.pid && record.node_id === subscription.node_id &&
    record.data.transport_id === receiverId);
  await writeFile(resolve(artifactDir, 'server-qos.jsonl'), records.map(record => JSON.stringify(record)).join('\n') + '\n');
  await writeFile(resolve(artifactDir, 'server-summary.json'), JSON.stringify(summarizeQos(records), null, 2));
  const baselineAge = agePercentiles(result.phases[0].samples.map(s => s.receive.frame_age?.displayed_age_ms));
  const catchupThresholdMs = baselineAge.p95_ms === null ? null : baselineAge.p95_ms + 100;
  for (const phase of result.phases) {
    phase.summary = summarizePhase(phase, downlink);
    if (measureVideoAge) phase.summary.video_age = summarizeVideoAge(phase, {thresholdMs: catchupThresholdMs});
  }
  if (measureVideoAge) {
    result.video_age.catchup_definition = 'Source frame drawn after phase start, age <= baseline sampled p95 + 100 ms, new presentations in consecutive ~1 s windows spanning >= 3 s';
    assert.ok(result.phases.every(phase => phase.summary.video_age.displayed_age.count >= 3),
      'Insufficient valid video timecodes; catch-up cannot be assessed');
  }
  assert.deepEqual(pageErrors, []);
  assert.ok(downlink.some(record => record.event === 'qos_sample' && record.data.feedback_source === 'twcc' &&
    record.data.matched_feedback_packets_total > 0 && record.data.bwe_estimate_valid), 'No valid downlink TWCC estimate');
  const [baseline, bottleneck] = result.phases.map(phase => phase.summary);
  assert.ok(baseline.video_fps > 0 && baseline.audio_bytes > 0, 'No baseline audio/video forwarding');
  if (simulcast && profile === 'video') {
    const [normal, limited, partial, recovered] = result.phases;
    const initial = normal.samples.at(-1).receive.video;
    const samples = result.phases.flatMap(phase => phase.samples);
    assert.ok(samples.every(s => s.receive.video?.ssrc === initial.ssrc), 'Downlink SSRC changed');
    const low = limited.samples.find(s => s.receive.video.width < initial.width);
    assert.ok(low, 'No lower resolution decoded under the bottleneck');
    assert.ok([...partial.samples, ...recovered.samples].some(s => s.receive.video.width > low.receive.video.width),
      'No higher resolution decoded after recovery');
    const downgrade = limited.summary.video_layer_switches.find(event => event.from_rid === 'f' && event.to_rid === 'q');
    const upgrade = [...partial.summary.video_layer_switches, ...recovered.summary.video_layer_switches]
      .find(event => event.from_rid === 'q' && event.to_rid === 'f');
    assert.ok(downgrade && upgrade, 'Missing SFU downgrade or upgrade event');
    const attempts = [limited, partial, recovered].flatMap(phase => phase.summary.video_recovery_attempts);
    for (const transition of [downgrade, upgrade]) {
      assert.ok(attempts.some(event => event.sender_ssrc === transition.sender_ssrc &&
        event.media_generation === transition.media_generation && event.selected_rid === transition.to_rid &&
        event.outcome === 'queued' && event.accepted_packets > 0),
      `No recovery keyframe queued for RID ${transition.to_rid}, generation ${transition.media_generation}`);
    }
  }
  if (impairment) {
    const recovery = result.phases[2].summary;
    const stats = recovery.video_impairment_totals;
    assert.ok(stats.originals > 0 && bottleneck.twcc_samples > 0 && recovery.twcc_samples > 0,
      'Missing video or valid TWCC samples during impairment or recovery');
    assert.ok(bottleneck.audio_bytes > 0 && recovery.audio_bytes > 0, 'Downlink audio stopped');
    assert.ok(result.phases.every(p => p.summary.downlink_dropped_packets === 0), 'Unexpected queue overflow');
    if (profile === 'jitter') {
      assert.equal(stats.injected_drops, 0);
      assert.equal(stats.delayed, stats.originals);
      assert.ok(stats.max_delay_ms > 0);
    } else {
      assert.ok(stats.injected_drops > 0, 'No loss injected');
      assert.ok(bottleneck.video_nacks > 0 || recovery.video_nacks > 0, 'No video NACK observed');
      assert.ok(stats.retried_drops > 0, 'No dropped RTP sequence retransmitted by the SFU');
    }
  }
  if (profile === 'video' || impairment) {
    if (!impairment) {
      assert.ok(bottleneck.downlink_dropped_packets > 0 && bottleneck.max_queue_wait_ms > 0, 'Bottleneck was not exercised');
      assert.ok(bottleneck.downlink_ip_bps <= stages[1].bps * 1.05, 'Measured traffic exceeded the bottleneck');
    }
    for (const phase of result.phases.slice(2)) {
      if ((phase.capacity_bps ?? Infinity) <= stages[1].bps) continue;
      const {name, summary, samples} = phase;
      assert.ok(samples.every((sample, i) => !i || sample.receive.state.frames >= samples[i - 1].receive.state.frames),
        `${name}: decoded frame counter reset`);
      assert.ok(summary.video_windows_with_decoded_frames >= 2,
        `${name}: expected decoding progress in at least two sampling windows`);
      assert.ok(summary.video_longest_no_decode_ms_after_progress < 2500,
        `${name}: decoding stalled for ${summary.video_longest_no_decode_ms_after_progress} ms after recovery`);
    }
  } else {
    assert.ok(result.phases.every(phase => phase.summary.audio_playout.jitter_buffer_ms !== null &&
      phase.summary.audio_playout.received_samples > 0), 'Audio playout statistics did not progress');
  }
  assert.ok(result.phases.every(phase => phase.summary.publisher_rtp_payload_bps > 0), 'Publisher stopped sending');
  assert.ok(result.phases.every(phase => phase.samples.every(entry => entry.receive.state.sessionId === receiverId &&
    entry.receive.state.restarts === 0)), 'Subscriber changed sessions or restarted ICE during measurement');
  console.table(result.phases.map(({name, summary}) => ({phase: name, ...summary})));
  result.passed = true;
} catch (error) {
  result.passed = false;
  result.error = error.stack;
  result.browser_errors = pageErrors;
  process.exitCode = 1;
  console.error(error.stack);
} finally {
  proxy?.close();
  try {
    if (measureVideoAge && viewer) {
      const frames = await viewer.evaluate(() => window.packetiaVideoAge?.frames() ?? []);
      await writeFile(resolve(artifactDir, 'video-age-frames.json'), JSON.stringify(frames, null, 2));
    }
    await writeFile(resolve(artifactDir, 'result.json'), JSON.stringify(result, null, 2));
    console.log(`Results: ${artifactDir}`);
  } finally {
    await Promise.race([Promise.allSettled(browserServers.map(server => server.close())), delay(5000)]);
    for (const server of browserServers) {
      const child = server.process();
      if (child.exitCode === null && child.signalCode === null) child.kill('SIGKILL');
    }
  }
}
// Playwright can retain open driver handles after its browser processes exit.
process.exit(process.exitCode ?? 0);
