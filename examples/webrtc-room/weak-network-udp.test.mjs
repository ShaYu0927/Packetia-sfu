import assert from 'node:assert/strict';
import test from 'node:test';
import {impairments, videoImpairment} from './weak-network-udp.mjs';

function packet(seq, ssrc = 42, pt = 96, flags = 0x80) {
  const data = Buffer.alloc(12);
  data[0] = flags;
  data[1] = pt;
  data.writeUInt16BE(seq, 2);
  data.writeUInt32BE(ssrc, 8);
  return data;
}

test('burst only affects original non-padding video packets and records late retries once', () => {
  const {processPacket, stats} = videoImpairment(42, impairments['burst-loss']);
  for (const p of [packet(1, 43), packet(1, 42, 200), packet(1, 42, 96, 0xa0), Buffer.alloc(6)])
    assert.equal(processPacket(p, true), 0);
  assert.equal(stats.originals, 0);
  for (let i = 0; i < 200; i++)
    assert.equal(processPacket(packet(i), true), i % 100 < 3 ? null : 0);
  assert.equal(processPacket(packet(1), true), 0);
  assert.equal(processPacket(packet(1), false), 0);
  assert.equal(processPacket(packet(102), false), 0);
  assert.equal(processPacket(packet(200), false), 0);
  assert.equal(stats.injected_drops, 6);
  assert.equal(stats.retried_drops, 2);
  assert.equal(stats.originals, 200);
});

test('seeded random loss and jitter are repeatable and independent', () => {
  function run(profile) {
    const {processPacket} = videoImpairment(42, impairments[profile]);
    return Array.from({length: 1000}, (_, i) => processPacket(packet(i), true));
  }
  const loss = run('random-loss');
  assert.deepEqual(loss, run('random-loss'));
  assert.ok(loss.includes(null) && loss.includes(0));
  const delays = run('jitter');
  assert.deepEqual(delays, run('jitter'));
  assert.ok(delays.every(ms => ms !== null && ms >= 0 && ms < 60));
  assert.ok(delays.some((ms, i) => ms < delays[i - 1]));
});
