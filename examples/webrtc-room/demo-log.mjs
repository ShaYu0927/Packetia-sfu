import {appendFileSync, mkdirSync, renameSync, statSync} from 'node:fs';
import {dirname} from 'node:path';

const maxBytes = 5 * 1024 * 1024;
const maxEventBytes = 1024;
const operations = new Set(['join', 'create_room', 'publish', 'watch', 'stop_publish', 'stop_watch', 'leave', 'apply_bitrate']);
const errors = new Set(['Error', 'TypeError', 'AbortError', 'NotAllowedError', 'NotFoundError', 'NotReadableError',
  'OverconstrainedError', 'InvalidStateError', 'OperationError', 'TimeoutError']);
const mediaStates = new Set(['new', 'checking', 'connecting', 'connected', 'completed', 'disconnected', 'failed', 'closed']);
const completion = new Set(['started', 'succeeded', 'failed']);

export function demoTrace(value) {
  return typeof value === 'string' && /^demo-[0-9a-f]{8}(?:-[0-9a-f]{4}){3}-[0-9a-f]{12}$/.test(value) ? value : undefined;
}

export function createDemoLog(path, mode) {
  let failureReported = false;
  return (source, event, fields = {}) => {
    const line = JSON.stringify({ts: new Date().toISOString(), source, mode, event, ...fields}) + '\n';
    try {
      mkdirSync(dirname(path), {recursive: true});
      if ((statSync(path, {throwIfNoEntry: false})?.size || 0) + Buffer.byteLength(line) > maxBytes)
        renameSync(path, `${path}.1`);
      appendFileSync(path, line, {mode: 0o600});
      failureReported = false;
      return true;
    } catch (error) {
      if (!failureReported) console.warn(`Demo log unavailable (${error.code || 'write error'}).`);
      failureReported = true;
      return false;
    }
  };
}

function readBrowserEvent(input) {
  const trace_id = demoTrace(input?.trace_id);
  if (!trace_id) return;
  const {event, operation, state, direction} = input;
  const fields = {trace_id};
  if (event === 'action') {
    if (!operations.has(operation) || !completion.has(state)) return;
    Object.assign(fields, {operation, state});
  } else if (event === 'reconnect') {
    if (!completion.has(state)) return;
    fields.state = state;
  } else if (event === 'signaling') {
    if (!['open', 'closed', 'failed'].includes(state)) return;
    fields.state = state;
    if (Number.isInteger(input.code) && input.code >= 1000 && input.code <= 4999) fields.code = input.code;
  } else if (event === 'ice' || event === 'peer_connection') {
    if (!['publish', 'subscribe'].includes(direction) || !mediaStates.has(state)) return;
    Object.assign(fields, {direction, state});
  } else if (event !== 'page_ready' && event !== 'browser_error') return;
  if (Number.isInteger(input.duration_ms) && input.duration_ms >= 0 && input.duration_ms <= 86400000)
    fields.duration_ms = input.duration_ms;
  if (errors.has(input.error_type)) fields.error_type = input.error_type;
  return {event, fields};
}

export async function handleBrowserLog(request, response, origin, log) {
  if (request.method !== 'POST') {response.writeHead(405).end(); return;}
  if (request.headers.host !== new URL(origin).host || request.headers.origin !== origin ||
      request.headers['content-type'] !== 'application/json') {response.writeHead(403).end(); return;}
  if (Number(request.headers['content-length']) > maxEventBytes) {response.writeHead(413).end(); return;}
  const chunks = [];
  let size = 0;
  for await (const chunk of request.iterator({destroyOnReturn: false})) {
    size += chunk.length;
    if (size > maxEventBytes) {response.writeHead(413).end(); return;}
    chunks.push(chunk);
  }
  let input;
  try { input = JSON.parse(Buffer.concat(chunks).toString()); } catch {response.writeHead(400).end(); return;}
  const record = readBrowserEvent(input);
  if (!record) {response.writeHead(400).end(); return;}
  response.writeHead(log('browser', record.event, record.fields) ? 204 : 503).end();
}
