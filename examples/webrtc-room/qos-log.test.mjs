import {test} from 'node:test';
import assert from 'node:assert/strict';
import {mkdtemp, writeFile, rm} from 'node:fs/promises';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {readQosLog, selectRoom, summarizeQos, summarizeVideoEvents} from './qos-log.mjs';

const record = (event, data, pid = 1) => ({event, data, pid, node_id: 'sfu-a'});
test('room correlation separates reused transport IDs in different server processes', () => {
  const records = [record('qos_session', {transport_id: 2, room_id: 'wanted'}),
    record('qos_sample', {transport_id: 2, sent_rtp_bps: 1000}),
    record('qos_session', {transport_id: 2, room_id: 'other'}, 2),
    record('qos_sample', {transport_id: 2, sent_rtp_bps: 9999}, 2)];
  const selected = selectRoom(records, 'wanted');
  assert.equal(selected.length, 2); assert.ok(selected.every(item => item.pid === 1));
});
test('summary preserves zero throughput and unknown values and distinguishes RR from TWCC', () => {
  const summary = summarizeQos([
    record('qos_sample', {transport_id: 2, sent_rtp_bps: null, feedback_source: 'none'}),
    record('qos_sample', {transport_id: 2, sent_rtp_bps: 0, feedback_source: 'rr', rr_reports_total: 2, twcc_reports_total: 0}),
    record('qos_sample', {transport_id: 2, sent_rtp_bps: 800000, feedback_source: 'rr', rr_reports_total: 3, twcc_reports_total: 0}),
    record('qos_allocation', {transport_id: 2, budget_estimate_valid: false}),
    record('qos_track_state', {transport_id: 2, to: 'paused'})]);
  const connection = summary.transports[0];
  assert.deepEqual(connection.sent_rtp_bps, {min: 0, mean: 400000, max: 800000});
  assert.deepEqual(connection.feedback_sources, ['none', 'rr']);
  assert.equal(connection.twcc_reports_total, 0); assert.equal(connection.valid_allocation_estimate_seen, false);
  assert.equal(connection.oldest_wait_ms, null); assert.equal(connection.state_events[0].to, 'paused');
});
test('video diagnostics distinguish zero queue drops, failed keyframes, and confirmed recovery', () => {
  const events = [
    record('qos_layer_switch', {transport_id: 2, from_rid: 'f', to_rid: 'q', media_generation: 3,
      pacer_discarded_packets: 0}),
    record('qos_video_recovery', {transport_id: 2, media_generation: 3, outcome: 'enqueue_rejected',
      keyframe_packets: 5, accepted_packets: 1, keyframe_wait_ms: 15}),
    record('qos_video_recovery', {transport_id: 2, media_generation: 3, outcome: 'queued',
      keyframe_packets: 4, accepted_packets: 4, keyframe_wait_ms: 25}),
    record('qos_video_recovery_frame', {transport_id: 2, keyframe: true}),
    record('qos_video_recovery_frame', {transport_id: 2, keyframe: false}),
  ].map((event, i) => ({...event, timestamp: new Date(1000 + i * 10).toISOString()}));
  const phase = summarizeVideoEvents(events, 1000);
  assert.equal(phase.video_layer_switches[0].pacer_discarded_packets, 0);
  assert.equal(phase.video_layer_switches[0].elapsed_ms, 0);
  assert.deepEqual(phase.video_recovery_attempts.map(event => [event.outcome, event.keyframe_wait_ms]),
    [['enqueue_rejected', 15], ['queued', 25]]);
  assert.equal(phase.video_recovery_keyframe_feedback.length, 1);
  assert.equal(phase.video_recovery_keyframe_feedback[0].elapsed_ms, 30);
  assert.equal(summarizeQos(events).transports[0].video_events.length, 5);
});

test('live log reading ignores other output and an unfinished final record', async () => {
  const directory = await mkdtemp(join(tmpdir(), 'packetia-qos-'));
  try {
    const path = join(directory, 'trace.jsonl');
    await writeFile(path, 'third-party output\n' + JSON.stringify(record('qos_sample', {transport_id: 3})) + '\n{"event":"qos_sample"');
    assert.equal((await readQosLog(path)).length, 1);
  } finally {await rm(directory, {recursive: true});}
});
