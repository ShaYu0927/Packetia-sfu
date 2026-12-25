import assert from 'node:assert/strict';
import test from 'node:test';
import {agePercentiles, installVideoAgeMeter, summarizeVideoAge} from './video-age.mjs';

test('timestamp codec handles unsigned time, rejects uncertain pixels and single-bit corruption', () => {
  const {encode, decode} = installVideoAgeMeter();
  for (const timestamp of [0, 1, 65536, 0x80000000, 0xffffffff]) {
    const bits = encode(timestamp);
    assert.equal(decode(bits), timestamp);
    for (let index = 0; index < bits.length; ++index) {
      const damaged = [...bits];
      damaged[index] ^= 1;
      assert.equal(decode(damaged), null);
    }
    bits[12] = null;
    assert.equal(decode(bits), null);
  }
  assert.throws(() => encode(-1));
  assert.throws(() => encode(2 ** 32));
});

const phase = (ages, frames = ages.map((_, i) => i + 1)) => ({started_at_ms: 10000,
  samples: ages.map((age, i) => ({at_ms: 10000 + i * 1000, receive: {frame_age: {
    displayed_age_ms: age, source_at_ms: age === null ? null : 10000 + i * 1000 - age,
    callbacks: frames[i], valid_frames: frames[i], rejected: 0,
  }}}))});

test('catch-up requires post-recovery content and sustained progressing presentations', () => {
  const summary = summarizeVideoAge(phase([200, 200, 200, 200, 200]), {thresholdMs: 300});
  assert.equal(summary.first_post_recovery_source_frame_detected_ms, 1000);
  assert.equal(summary.stable_catchup_start_ms, 1000);
  assert.equal(summary.stable_catchup_confirmed_ms, 4000);
  for (const p of [phase([200, 200, 200, 200, 200], [1, 2, 2, 3, 4]),
    phase([200, 200, null, 200, 200]), phase([200, 200, 500, 200, 200])])
    assert.equal(summarizeVideoAge(p, {thresholdMs: 300}).stable_catchup_start_ms, null);
});

test('missing baseline and absent measurements stay unknown', () => {
  assert.deepEqual(agePercentiles([null, undefined, NaN]),
    {count: 0, p50_ms: null, p95_ms: null, max_ms: null});
  assert.equal(summarizeVideoAge(phase([200, 200, 200, 200, 200])).stable_catchup_start_ms, null);
  const summary = summarizeVideoAge(phase([null, null]), {thresholdMs: 300});
  assert.equal(summary.first_post_recovery_source_frame_detected_ms, null);
  assert.equal(summary.displayed_age.count, 0);
});
