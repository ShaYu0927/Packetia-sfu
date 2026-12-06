import {createServer} from 'node:http';
import {Agent} from 'node:https';
import {spawn} from 'node:child_process';
import {readFile} from 'node:fs/promises';
import {createHmac, randomBytes} from 'node:crypto';
import {fileURLToPath} from 'node:url';
import {resolve, dirname} from 'node:path';
import {readDemoSettings} from './demo-config.mjs';
import {publicControlOrigin, publicRoomAdmission, publicCreateRoom, publicRegister, PublicAdmissionError} from './public-control.mjs';
import {createDemoLog, demoTrace, handleBrowserLog} from './demo-log.mjs';
import {createRemoteSignaling} from './remote-signaling.mjs';

const directory = dirname(fileURLToPath(import.meta.url));
const root = resolve(directory, '../..');
const remoteMode = process.argv.includes('--remote');
const {httpPort, wsPort, mediaPort, turnPort, publicIp, listenIp, localTurnEnabled} = readDemoSettings();
const origin = `http://127.0.0.1:${httpPort}`;
const logPath = resolve(process.env.PACKETIA_DEMO_LOG_FILE || resolve(directory, 'artifacts/demo.jsonl'));
const log = createDemoLog(logPath, remoteMode ? 'remote' : 'local');
// The usual public deployment serves both the Control API and SFU WSS on one TLS endpoint.
const publicAgent = remoteMode ? new Agent({keepAlive: true, maxSockets: 4, maxTotalSockets: 32}) : undefined;
const remoteSignaling = publicAgent ? createRemoteSignaling(origin, log, publicAgent) : undefined;
if (!remoteMode && process.env.PACKETIA_WEBRTC_TOKEN !== undefined)
  throw new Error('PACKETIA_WEBRTC_TOKEN was removed; unset it before running the JWT demo');
// Only this loopback development issuer and the child service see the secret.
const apiKey = `demo-${randomBytes(8).toString('hex')}`;
const apiSecret = randomBytes(32).toString('hex');
const username = 'room-demo';
const credential = randomBytes(24).toString('hex');
const config = remoteMode ? {mode: 'remote', browserLog: true} : {url: `ws://127.0.0.1:${wsPort}`, browserLog: true};
if (remoteMode && process.env.PACKETIA_CONTROL_URL)
  config.controlUrl = publicControlOrigin(process.env.PACKETIA_CONTROL_URL);
if (!remoteMode && localTurnEnabled)
  config.iceServer = {urls: `turn:127.0.0.1:${turnPort}?transport=udp`, username, credential};
const binary = process.env.PACKETIA_ROOM_DEMO_BINARY || resolve(root, 'build/webrtc-integration/server/PacketiaRoomDemo');
const child = remoteMode ? null : spawn(binary, [String(wsPort), String(mediaPort), String(turnPort)], {
  cwd: '/tmp', env: {...process.env, PACKETIA_QOS_LOG: process.env.PACKETIA_QOS_LOG ?? '1',
    PACKETIA_DEMO_PUBLIC_IP: publicIp, PACKETIA_DEMO_LISTEN_IP: listenIp,
    PACKETIA_LOG_MODE: process.env.PACKETIA_LOG_MODE || 'both',
    PACKETIA_LOG_FORMAT: process.env.PACKETIA_LOG_FORMAT || 'json',
    PACKETIA_LOG_FILE: process.env.PACKETIA_LOG_FILE || resolve(directory, 'artifacts/server-qos.jsonl'),
    PACKETIA_WEBRTC_API_KEY: apiKey, PACKETIA_WEBRTC_API_SECRET: apiSecret,
    PACKETIA_TURN_USER: username, PACKETIA_TURN_PASSWORD: credential}, stdio: ['ignore', 'pipe', 'pipe']
});
let server;
let stopping = false;
const stop = () => {
  if (stopping) return;
  stopping = true;
  log('server', 'demo_stopped');
  remoteSignaling?.close();
  publicAgent?.destroy();
  server?.close();
  if (!child) return;
  child.kill('SIGTERM');
  const timer = setTimeout(() => child.kill('SIGKILL'), 5000);
  timer.unref();
};
process.on('SIGINT', stop);
process.on('SIGTERM', stop);
child?.stderr.on('data', chunk => process.stderr.write(chunk));
child?.on('error', error => {
  log('server', 'room_service_error', {code: error.code});
  console.error(error.message); process.exitCode = 1; stop();
});
child?.on('exit', code => {
  server?.close();
  if (!stopping) {
    log('server', 'room_service_exit', {code});
    console.error(`Room service exited (${code})`); process.exitCode = 1;
  }
});
if (child) await new Promise((resolveReady, reject) => {
  let output = '';
  const timeout = setTimeout(() => {stop(); reject(new Error('Room service startup timed out'));}, 10000);
  child.stdout.on('data', chunk => {
    process.stdout.write(chunk);
    output = (output + chunk.toString()).slice(-2048);
    if (output.includes('ROOM_DEMO_READY')) {clearTimeout(timeout); resolveReady();}
  });
  child.once('error', error => {clearTimeout(timeout); reject(error);});
  child.once('exit', () => {clearTimeout(timeout); reject(new Error('Room service startup failed; check ports and build'));});
});
const files = new Map([['/', ['index.html', 'text/html']], ['/app.js', ['app.js', 'text/javascript']],
  ['/style.css', ['style.css', 'text/css']], ['/quality-stats.js', ['quality-stats.js', 'text/javascript']],
  ['/quality-panel.js', ['quality-panel.js', 'text/javascript']]]);
server = createServer(async (request, response) => {
  try {
    response.setHeader('Cache-Control', 'no-store');
    const path = new URL(request.url, 'http://localhost').pathname;
    if (path === '/demo-log') {await handleBrowserLog(request, response, origin, log); return;}
    if (path === '/token' || (remoteMode && (path === '/create-room' || path === '/register'))) {
      const start = performance.now();
      let trace_id;
      response.once('finish', () => log('server', 'token_response',
        {trace_id, status: response.statusCode, duration_ms: Math.round(performance.now() - start)}));
      // Demo-only admission endpoint. A real issuer must verify login and room access.
      if (request.method !== 'POST') {response.writeHead(405).end(); return;}
      if (request.headers.host !== `127.0.0.1:${httpPort}` ||
          request.headers.origin !== origin ||
          request.headers['content-type'] !== 'application/json') {response.writeHead(403).end(); return;}
      let body = '';
      for await (const chunk of request) {
        body += chunk.toString();
        if (body.length > 2048) {response.writeHead(413).end(); return;}
      }
      let input;
      try {input = JSON.parse(body);} catch {response.writeHead(400).end(); return;}
      trace_id = demoTrace(input?.identity);
      if (remoteMode) {
        response.setHeader('Content-Type', 'application/json');
        const controlLog = (event, fields) => log('server', event, {trace_id, ...fields});
        try {
          if (path === '/register') {
            response.end(JSON.stringify(await publicRegister(input, controlLog, publicAgent)));
            return;
          }
          if (path === '/create-room') {
            response.end(JSON.stringify(await publicCreateRoom(input, controlLog, publicAgent)));
            return;
          }
          const admission = await publicRoomAdmission(input, controlLog, publicAgent);
          const signaling_proxy_url = remoteSignaling.offer(admission.signaling_url, trace_id);
          response.end(JSON.stringify({...admission, signaling_proxy_url}));
        }
        catch (error) {
          if (!(error instanceof PublicAdmissionError)) throw error;
          response.writeHead(error.status).end(JSON.stringify({error: error.message}));
        }
        return;
      }
      if (!input || typeof input.room !== 'string' || typeof input.identity !== 'string' ||
          !/^[A-Za-z0-9_.-]{1,64}$/.test(input.room) ||
          !/^demo-[a-f0-9-]{36}$/.test(input.identity) || !['participant', 'publisher', 'viewer'].includes(input.role)) {
        response.writeHead(400).end(); return;
      }
      const now = Math.floor(Date.now() / 1000);
      const claims = {iss: apiKey, sub: input.identity, aud: 'packetia-webrtc', iat: now, nbf: now, exp: now + 3600,
        video: {room: input.room, roomJoin: true, canPublish: input.role !== 'viewer', canSubscribe: input.role !== 'publisher',
          canUpdateOwnMetadata: true}};
      const encode = value => Buffer.from(JSON.stringify(value)).toString('base64url');
      const signing = `${encode({alg: 'HS256', typ: 'JWT'})}.${encode(claims)}`;
      const token = `${signing}.${createHmac('sha256', apiSecret).update(signing).digest('base64url')}`;
      response.setHeader('Content-Type', 'application/json'); response.end(JSON.stringify({token})); return;
    }
    if (request.method !== 'GET') {response.writeHead(405).end(); return;}
    if (path === '/config') {response.setHeader('Content-Type', 'application/json'); response.end(JSON.stringify(config)); return;}
    const file = files.get(path);
    if (!file) {response.writeHead(404).end(); return;}
    response.setHeader('Content-Type', `${file[1]}; charset=utf-8`);
    response.end(await readFile(resolve(directory, file[0])));
  } catch {response.writeHead(500).end();}
});
if (remoteSignaling) server.on('upgrade', remoteSignaling.upgrade);
server.on('error', error => {
  log('server', 'http_server_error', {code: error.code});
  console.error(error.message); process.exitCode = 1; stop();
});
server.listen(httpPort, remoteMode ? '127.0.0.1' : listenIp, () => {
  console.log(`${remoteMode ? 'Public SFU frontend' : 'Room demo'}: ${origin}`);
  if (log('server', 'demo_started', {port: httpPort})) console.log(`Demo log: ${logPath}`);
});
