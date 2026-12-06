import {after, before, test} from 'node:test';
import assert from 'node:assert/strict';
import {createServer, request as httpRequest} from 'node:http';
import {createServer as createHttpsServer, request as httpsRequest} from 'node:https';
import {createHash} from 'node:crypto';
import {execFile, spawn} from 'node:child_process';
import {once} from 'node:events';
import {setTimeout as delay} from 'node:timers/promises';
import {promisify} from 'node:util';
import {mkdtemp, readFile, rm} from 'node:fs/promises';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {startClusterFrontend} from './cluster-server.mjs';

let directory, tls;
const password = 'public-fixture-password-long-enough';
before(async () => {
  directory = await mkdtemp(join(tmpdir(), 'packetia-public-test-'));
  await promisify(execFile)('openssl', ['req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-days', '1',
    '-keyout', join(directory, 'key.pem'), '-out', join(directory, 'cert.pem'),
    '-subj', '/CN=127.0.0.1', '-addext', 'subjectAltName=IP:127.0.0.1']);
  tls = {key: await readFile(join(directory, 'key.pem')), cert: await readFile(join(directory, 'cert.pem'))};
});
after(async () => {if (directory) await rm(directory, {recursive: true, force: true});});

const listen = server => new Promise(resolve => server.listen(0, '127.0.0.1', resolve));

test('remote frontend logs in to the configured HTTPS Control and uses the WSS admission', async t => {
  const calls = [], sockets = [], upgrades = [], upgradeSockets = [];
  const control = createHttpsServer(tls, async (request, response) => {
    let text = ''; for await (const bytes of request) text += bytes.toString();
    const body = JSON.parse(text);
    const auth = request.headers.authorization;
    calls.push({path: request.url, method: request.method, body, auth});
    sockets.push(request.socket);
    const login = request.url === '/api/v1/sessions';
    if (request.url === '/api/v1/accounts') {response.writeHead(201, {'Content-Type': 'application/json'}).end('{}'); return;}
    if (login && body.login === 'interrupt-after-login') {request.socket.destroy(); return;}
    if (!login && auth !== 'Bearer account-session') {response.writeHead(401).end(); return;}
    if (!login && body.room_id === 'restricted') {response.writeHead(403).end(); return;}
    response.writeHead(200, {'Content-Type': 'application/json'});
    response.end(JSON.stringify(login ? {session_token: 'account-session'} : request.url === '/api/v1/rooms' ? {room_id: 'new-room'} : {
      room_id: body.room_id, token: 'room-jwt',
      signaling_url: body.room_id === 'insecure' ? 'ws://sfu.example/webrtc' : signalingUrl
    }));
  });
  const peers = new Set();
  control.on('upgrade', (request, socket) => {
    peers.add(socket); socket.once('close', () => peers.delete(socket)); socket.on('error', () => {});
    upgrades.push({path: request.url, cookie: request.headers.cookie, auth: request.headers.authorization});
    upgradeSockets.push(socket);
    const accept = createHash('sha1').update(request.headers['sec-websocket-key'] +
      '258EAFA5-E914-47DA-95CA-C5AB0DC85B11').digest('base64');
    socket.write('HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n' +
      `Sec-WebSocket-Accept: ${accept}\r\nSec-WebSocket-Protocol: packetia\r\n\r\n`);
    socket.on('data', data => socket.write(data));
  });
  await listen(control);
  t.after(() => {
    for (const socket of peers) socket.destroy();
    return new Promise(resolve => control.close(resolve));
  });
  const controlUrl = `https://127.0.0.1:${control.address().port}`;
  const signalingUrl = controlUrl.replace('https:', 'wss:') + '/sfu-a/webrtc';

  const reservation = createServer();
  await listen(reservation);
  const port = reservation.address().port;
  await new Promise(resolve => reservation.close(resolve));
  const origin = `http://127.0.0.1:${port}`;
  const demoLogPath = join(directory, 'demo.jsonl');
  const child = spawn(process.execPath, ['dev-server.mjs', '--remote'], {
    cwd: new URL('.', import.meta.url), stdio: ['ignore', 'pipe', 'pipe'],
    env: {...process.env, PACKETIA_DEMO_HTTP_PORT: String(port), PACKETIA_CONTROL_URL: controlUrl,
      NODE_EXTRA_CA_CERTS: join(directory, 'cert.pem'), PACKETIA_ROOM_DEMO_BINARY: '/nonexistent-sfu',
      PACKETIA_DEMO_LOG_FILE: demoLogPath}
  });
  let output = '';
  child.stdout.on('data', bytes => {output += bytes;});
  child.stderr.on('data', bytes => {output += bytes;});
  const exited = once(child, 'exit');
  t.after(async () => { child.kill('SIGTERM'); await exited; });
  const deadline = Date.now() + 10000;
  while (!output.includes('Public SFU frontend:')) {
    if (child.exitCode !== null || Date.now() >= deadline) throw new Error(`Remote frontend failed: ${output}`);
    await delay(25);
  }
  assert.deepEqual(await (await fetch(`${origin}/config`)).json(), {mode: 'remote', controlUrl, browserLog: true});
  const trace_id = 'demo-12345678-1234-4321-1234-123456789abc';
  const submit = (body, from = origin) => fetch(`${origin}/token`, {method: 'POST',
    headers: {'Content-Type': 'application/json', Origin: from}, body: JSON.stringify({control_url: controlUrl, identity: trace_id, ...body})});
  const login = {room: 'existing-room', login: 'demo-user', password: 'fixture-password'};
  assert.equal((await submit(login, 'https://foreign.example')).status, 403);
  assert.equal((await submit({...login, control_url: 'http://127.0.0.1'})).status, 400);
  assert.equal(calls.length, 0);
  control.prependOnceListener('connection', socket => socket.destroy());
  const admitted = await submit(login);
  assert.equal(admitted.status, 200);
  const {signaling_proxy_url: proxyUrl, ...admission} = await admitted.json();
  assert.deepEqual(admission, {token: 'room-jwt', signaling_url: signalingUrl, session_token: 'account-session'});
  const proxy = new URL(proxyUrl);
  assert.equal(proxy.host, new URL(origin).host);
  assert.equal(proxy.protocol, 'ws:');
  const handshake = from => new Promise((resolve, reject) => {
    const req = httpRequest(origin + proxy.pathname + proxy.search, {signal: AbortSignal.timeout(3000), headers: {
      Connection: 'Upgrade', Upgrade: 'websocket', Origin: from, 'Sec-WebSocket-Version': '13',
      'Sec-WebSocket-Key': 'dGhlIHNhbXBsZSBub25jZQ==', 'Sec-WebSocket-Protocol': 'packetia',
      Cookie: 'private-local-cookie', Authorization: 'Bearer private-local-header'
    }});
    req.on('response', response => {response.resume(); resolve({status: response.statusCode});});
    req.on('upgrade', (response, socket) => resolve({status: response.statusCode, socket}));
    req.on('error', reject); req.end();
  });
  assert.equal((await handshake('https://foreign.example')).status, 403);
  const bridged = await handshake(origin);
  assert.equal(bridged.status, 101);
  try {
    const received = once(bridged.socket, 'data', {signal: AbortSignal.timeout(3000)});
    bridged.socket.write('signaling payload');
    assert.equal((await received)[0].toString(), 'signaling payload');
  } finally {bridged.socket.destroy();}
  assert.equal((await handshake(origin)).status, 403);
  assert.deepEqual(upgrades, [{path: '/sfu-a/webrtc', cookie: undefined, auth: undefined}]);
  assert.equal(upgradeSockets[0], sockets[1]);
  assert.deepEqual(calls, [
    {path: '/api/v1/sessions', method: 'POST', body: {login: login.login, password: login.password}, auth: undefined},
    {path: '/api/v1/room-admissions', method: 'POST', body: {room_id: login.room}, auth: 'Bearer account-session'}
  ]);
  assert.equal(sockets[0], sockets[1]);
  const registered = await fetch(`${origin}/register`, {method: 'POST',
    headers: {'Content-Type': 'application/json', Origin: origin},
    body: JSON.stringify({control_url: controlUrl, login: `demo-${'a'.repeat(32)}`, password: 'b'.repeat(64), identity: trace_id})});
  assert.equal(registered.status, 200);
  assert.ok(calls.some(call => call.path === '/api/v1/accounts'));
  const created = await fetch(`${origin}/create-room`, {method: 'POST',
    headers: {'Content-Type': 'application/json', Origin: origin},
    body: JSON.stringify({control_url: controlUrl, session_token: 'account-session', identity: trace_id})});
  assert.equal(created.status, 200);
  assert.deepEqual(await created.json(), {room_id: 'new-room', session_token: 'account-session'});
  assert.ok(calls.some(call => call.path === '/api/v1/rooms' && call.auth === 'Bearer account-session'));
  assert.equal((await submit({room: 'new-room', session_token: 'account-session'})).status, 200);
  assert.equal((await submit({room: login.room, session_token: 'account-session'})).status, 200);
  assert.equal((await submit({room: 'restricted', session_token: 'account-session'})).status, 403);
  assert.equal((await submit({room: 'insecure', session_token: 'account-session'})).status, 502);
  assert.equal(calls.filter(call => call.path.endsWith('/sessions')).length, 1);
  assert.equal((await submit({...login, login: 'interrupt-after-login'})).status, 502);
  assert.equal(calls.filter(call => call.body.login === 'interrupt-after-login').length, 1);

  const event = {event: 'action', operation: 'join', state: 'succeeded', trace_id, duration_ms: 35,
    password: login.password, token: 'room-jwt', sdp: 'private SDP content', message: 'private browser text'};
  const report = (input, from = origin) => fetch(`${origin}/demo-log`, {method: 'POST',
    headers: {'Content-Type': 'application/json', Origin: from}, body: JSON.stringify(input)});
  assert.equal((await report(event, 'https://foreign.example')).status, 403);
  assert.equal((await report({...event, event: 'arbitrary_text'})).status, 400);
  assert.equal((await report({...event, message: 'x'.repeat(1100)})).status, 413);
  assert.equal((await report(event)).status, 204);
  const saved = await readFile(demoLogPath, 'utf8');
  const entries = saved.trim().split('\n').map(JSON.parse);
  assert.ok(entries.some(row => row.event === 'demo_started' && row.mode === 'remote'));
  for (const name of ['control_login', 'control_admission', 'token_response'])
    assert.ok(entries.some(row => row.event === name && row.source === 'server' && row.trace_id === trace_id && row.status === 200));
  assert.ok(entries.some(row => row.event === 'control_login' && row.state === 'retrying' && row.code === 'ECONNRESET'));
  assert.ok(entries.some(row => row.event === 'signaling_proxy' && row.trace_id === trace_id && row.status === 101 && row.reused_socket));
  assert.ok(entries.some(row => row.event === 'action' && row.source === 'browser' && row.trace_id === trace_id &&
    row.operation === 'join' && row.state === 'succeeded' && row.duration_ms === 35));
  assert.equal(entries.filter(row => row.source === 'browser').length, 1);
  for (const secret of [login.login, login.password, 'room-jwt', 'account-session', event.sdp, event.message, proxy.searchParams.get('ticket')])
    assert.equal(saved.includes(secret), false);
});

async function fixture(t) {
  let origin;
  const calls = [], peers = new Set();
  const sfu = createServer();
  sfu.on('upgrade', (request, socket, head) => {
    peers.add(socket); socket.on('close', () => peers.delete(socket)); socket.on('error', () => {});
    assert.equal(request.url, '/webrtc');
    assert.equal(request.headers.cookie, undefined);
    assert.equal(request.headers['sec-websocket-protocol'], 'packetia');
    const accept = createHash('sha1').update(request.headers['sec-websocket-key'] +
      '258EAFA5-E914-47DA-95CA-C5AB0DC85B11').digest('base64');
    socket.write('HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n' +
      `Sec-WebSocket-Accept: ${accept}\r\nSec-WebSocket-Protocol: packetia\r\n\r\n`);
    if (head.length) socket.write(head);
    socket.on('data', data => socket.write(data));
  });
  await listen(sfu);
  const control = createServer(async (request, response) => {
    let text = ''; for await (const chunk of request) text += chunk.toString();
    calls.push({path: request.url, auth: request.headers.authorization});
    let value = {};
    if (request.url.endsWith('/sessions')) value = {session_token: 'fixture-session', identity: {user_id: 'fixture-user'}};
    if (request.url.endsWith('/rooms')) value = {room_id: 'public-test-room'};
    if (request.url.endsWith('/room-admissions')) value = {room_id: 'public-test-room',
      signaling_url: origin.replace('https:', 'wss:') + '/webrtc', token: 'fixture-admission'};
    response.writeHead(request.method === 'DELETE' ? 204 : 200, {'Content-Type': 'application/json'});
    response.end(request.method === 'DELETE' ? undefined : JSON.stringify(value));
  });
  await listen(control);
  // Reserve a free HTTPS port before constructing the public origin.
  const reservation = createServer(); await listen(reservation);
  const port = reservation.address().port;
  await new Promise(resolve => reservation.close(resolve));
  origin = `https://127.0.0.1:${port}`;
  const bridge = await startClusterFrontend({httpPort: port,
    controlUrl: `http://127.0.0.1:${control.address().port}`, signalingPort: sfu.address().port,
    publicAccess: {origin, password, tls}});
  t.after(async () => {
    await bridge.stop();
    for (const peer of peers) peer.destroy();
    await Promise.all([new Promise(resolve => control.close(resolve)), new Promise(resolve => sfu.close(resolve))]);
  });
  function request(path, {method = 'GET', body, headers = {}} = {}) {
    return new Promise((resolve, reject) => {
      const req = httpsRequest(`${origin}${path}`, {method, ca: tls.cert, headers}, response => {
        let text = ''; response.on('data', chunk => {text += chunk;});
        response.on('end', () => resolve({status: response.statusCode, headers: response.headers, text}));
      });
      req.on('error', reject); req.end(body);
    });
  }
  async function login(value = password, from = origin) {
    return request('/login', {method: 'POST', headers: {Origin: from,
      'Content-Type': 'application/x-www-form-urlencoded'}, body: new URLSearchParams({password: value}).toString()});
  }
  return {request, login, bridge, calls, origin};
}

test('HTTPS public page requires login and protects admissions with cookies and Origin', async t => {
  const f = await fixture(t);
  assert.equal((await f.request('/healthz')).status, 200);
  assert.equal((await f.request('/')).headers.location, '/login');
  assert.equal((await f.request('/config')).status, 401);
  assert.equal((await f.request('/token', {method: 'POST'})).status, 401);
  assert.equal((await f.login('wrong-password')).status, 403);
  assert.equal((await f.login(password, 'https://other.example')).status, 403);
  const login = await f.login();
  assert.equal(login.status, 303);
  const cookie = login.headers['set-cookie'][0];
  assert.match(cookie, /Secure; HttpOnly; SameSite=Strict/);
  const headers = {Cookie: cookie.split(';')[0]};
  const config = await f.request('/config', {headers});
  assert.equal(JSON.parse(config.text).url, f.origin.replace('https:', 'wss:') + '/webrtc');
  assert.doesNotMatch(config.text, /password|session|fixture-admission/);
  assert.match((await f.request('/', {headers})).text, /id="join-form"/);
  const tokenRequest = {method: 'POST', body: JSON.stringify({room: 'public-test-room', role: 'viewer'}),
    headers: {...headers, 'Content-Type': 'application/json', Origin: 'https://other.example'}};
  const before = f.calls.length;
  assert.equal((await f.request('/token', tokenRequest)).status, 403);
  assert.equal(f.calls.length, before);
  tokenRequest.headers.Origin = f.origin;
  assert.deepEqual(JSON.parse((await f.request('/token', tokenRequest)).text), {token: 'fixture-admission'});
});

test('authenticated WSS upgrade preserves subprotocol and proxies bytes in both directions', async t => {
  const f = await fixture(t);
  const cookie = (await f.login()).headers['set-cookie'][0].split(';')[0];
  function upgrade(headers = {}) {
    return new Promise((resolve, reject) => {
      const request = httpsRequest(`${f.origin}/webrtc`, {ca: tls.cert, headers: {
        Connection: 'Upgrade', Upgrade: 'websocket', Origin: f.origin,
        'Sec-WebSocket-Key': 'dGhlIHNhbXBsZSBub25jZQ==', 'Sec-WebSocket-Version': '13',
        'Sec-WebSocket-Protocol': 'packetia', ...headers}});
      request.on('upgrade', (response, socket) => resolve({response, socket}));
      request.on('response', response => {response.resume(); resolve({response});});
      request.on('error', reject); request.end();
    });
  }
  assert.equal((await upgrade()).response.statusCode, 403);
  assert.equal((await upgrade({Cookie: cookie, Origin: 'https://other.example'})).response.statusCode, 403);
  const {response, socket} = await upgrade({Cookie: cookie});
  assert.equal(response.statusCode, 101);
  assert.equal(response.headers['sec-websocket-protocol'], 'packetia');
  // A real masked text frame; the fixture echoes bytes to verify both proxy directions.
  const frame = Buffer.from([0x81, 0x82, 1, 2, 3, 4, 'h'.charCodeAt(0) ^ 1, 'i'.charCodeAt(0) ^ 2]);
  const echoed = new Promise((resolve, reject) => {
    socket.once('data', resolve); socket.once('error', reject);
  });
  socket.write(frame);
  assert.deepEqual(await echoed, frame);
  const closed = new Promise(resolve => socket.once('close', resolve));
  await f.bridge.stop();
  await closed;
});
