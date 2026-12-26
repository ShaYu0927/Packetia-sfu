// Kept self-contained so Playwright can inject the same codec into both pages.
// This measures synthetic canvas draw -> browser presentation on one host.
export function installVideoAgeMeter({epochMs = 0, mode} = {}) {
  const columns = 24;
  const rowHeight = 24;
  const checksum = bytes => {
    let crc = 0;
    for (const byte of bytes) {
      crc ^= byte;
      for (let bit = 0; bit < 8; ++bit)
        crc = ((crc << 1) ^ ((crc & 128) ? 7 : 0)) & 255;
    }
    return crc;
  };
  const encode = elapsedMs => {
    if (!Number.isInteger(elapsedMs) || elapsedMs < 0 || elapsedMs > 0xffffffff)
      throw new Error('Video age timestamp must fit in unsigned 32-bit milliseconds');
    const bytes = [0xa7, elapsedMs >>> 24, (elapsedMs >>> 16) & 255,
      (elapsedMs >>> 8) & 255, elapsedMs & 255];
    bytes.push(checksum(bytes));
    return bytes.flatMap(byte => Array.from({length: 8}, (_, bit) => (byte >>> (7 - bit)) & 1));
  };
  const decode = bits => {
    if (bits.length !== 48 || bits.some(bit => bit !== 0 && bit !== 1)) return null;
    const bytes = Array.from({length: 6}, (_, index) =>
      bits.slice(index * 8, index * 8 + 8).reduce((byte, bit) => byte * 2 + bit, 0));
    if (bytes[0] !== 0xa7 || checksum(bytes.slice(0, 5)) !== bytes[5]) return null;
    return bytes.slice(1, 5).reduce((value, byte) => value * 256 + byte, 0);
  };
  const draw = context => {
    const bits = encode(Date.now() - epochMs);
    const cellWidth = context.canvas.width / columns;
    bits.forEach((bit, index) => {
      context.fillStyle = bit ? '#fff' : '#000';
      const x = (index % columns) * cellWidth;
      context.fillRect(x, Math.floor(index / columns) * rowHeight, cellWidth + 1, rowHeight);
    });
  };
  if (mode === 'source') globalThis.packetiaVideoAge = {draw};
  if (mode === 'viewer') {
    const video = document.getElementById('remote');
    if (!video?.requestVideoFrameCallback) throw new Error('Video presentation callbacks unavailable');
    const canvas = document.createElement('canvas');
    canvas.width = 640;
    canvas.height = rowHeight * 2;
    const context = canvas.getContext('2d', {willReadFrequently: true});
    const frames = [];
    let latest = null;
    let callbacks = 0;
    let rejected = 0;
    const observe = (_now, metadata) => {
      ++callbacks;
      // Copy only the timestamp strip, scaling low simulcast back to source size.
      context.drawImage(video, 0, 0, video.videoWidth, video.videoHeight * 48 / 360,
        0, 0, 640, 48);
      const pixels = context.getImageData(0, 0, 640, 48).data;
      const bits = Array.from({length: 48}, (_, index) => {
        const x = Math.floor(((index % columns) + 0.5) * 640 / columns);
        const y = Math.floor(index / columns) * rowHeight + rowHeight / 2;
        const offset = (y * 640 + x) * 4;
        const luminance = (pixels[offset] + pixels[offset + 1] + pixels[offset + 2]) / 3;
        return luminance < 80 ? 0 : luminance > 175 ? 1 : null;
      });
      const elapsed = decode(bits);
      const displayedAt = performance.timeOrigin + metadata.expectedDisplayTime;
      const sourceAt = elapsed === null ? null : epochMs + elapsed;
      const age = sourceAt === null ? null : displayedAt - sourceAt;
      // Reject corrupted, out-of-order, future or implausibly old timecodes.
      if (age === null || age < 0 || age > 120_000 ||
          (frames.length && sourceAt < frames.at(-1).source_at_ms)) {
        ++rejected;
        latest = null;
      } else {
        latest = {displayed_at_ms: displayedAt, source_at_ms: sourceAt, age_ms: age,
          width: video.videoWidth, height: video.videoHeight};
        frames.push(latest);
      }
      video.requestVideoFrameCallback(observe);
    };
    video.requestVideoFrameCallback(observe);
    globalThis.packetiaVideoAge = {
      snapshot: () => ({callbacks, rejected, valid_frames: frames.length,
        source_at_ms: latest?.source_at_ms ?? null,
        // Unlike a per-frame mean, this keeps growing while the picture freezes.
        displayed_age_ms: latest ? Date.now() - latest.source_at_ms : null}),
      frames: () => frames,
    };
  }
  return {encode, decode};
}

export function agePercentiles(values) {
  const sorted = values.filter(Number.isFinite).sort((a, b) => a - b);
  const percentile = p => sorted.length ? sorted[Math.ceil(sorted.length * p) - 1] : null;
  return {count: sorted.length, p50_ms: percentile(0.5), p95_ms: percentile(0.95),
    max_ms: sorted.at(-1) ?? null};
}

export function summarizeVideoAge(phase, {thresholdMs, stableMs = 3000} = {}) {
  let candidate = null;
  let stableAt = null;
  let stableConfirmedAt = null;
  let firstFresh = null;
  let previous = null;
  for (const sample of phase.samples) {
    const current = sample.receive.frame_age;
    const fresh = current && current.source_at_ms >= phase.started_at_ms;
    if (fresh) firstFresh ??= sample.at_ms;
    const progressing = previous && current?.valid_frames > previous.valid_frames &&
      current.source_at_ms > previous.source_at_ms;
    if (!fresh || !Number.isFinite(thresholdMs) ||
        !Number.isFinite(current.displayed_age_ms) || current.displayed_age_ms > thresholdMs || !progressing) {
      candidate = null;
    } else {
      candidate ??= sample.at_ms;
      if (stableAt === null && sample.at_ms - candidate >= stableMs) {
        stableAt = candidate;
        stableConfirmedAt = sample.at_ms;
      }
    }
    previous = current;
  }
  const first = phase.samples[0].receive.frame_age;
  const last = phase.samples.at(-1).receive.frame_age;
  return {
    displayed_age: agePercentiles(phase.samples.map(s => s.receive.frame_age?.displayed_age_ms)),
    callbacks: first && last ? last.callbacks - first.callbacks : null,
    rejected_timecodes: first && last ? last.rejected - first.rejected : null,
    first_post_recovery_source_frame_detected_ms: firstFresh === null ? null : firstFresh - phase.started_at_ms,
    catchup_threshold_ms: thresholdMs ?? null,
    catchup_hold_ms: stableMs,
    stable_catchup_start_ms: stableAt === null ? null : stableAt - phase.started_at_ms,
    stable_catchup_confirmed_ms: stableConfirmedAt === null ? null : stableConfirmedAt - phase.started_at_ms,
  };
}
