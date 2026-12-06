import {createServer} from 'node:http';
import {randomBytes} from 'node:crypto';
import {readFile} from 'node:fs/promises';

// Local development only: creates real accounts and a room in the control database.
const control = process.env.PACKETIA_CONTROL_URL || 'http://127.0.0.1:18082';
const port = Number(process.env.PACKETIA_PERF_PORT || 18000);
if (!Number.isInteger(port) || port < 1 || port > 65535) throw new Error('Invalid PACKETIA_PERF_PORT');
const files = new Map([['/', ['index.html', 'text/html']], ['/app.js', ['app.js', 'text/javascript']],
  ['/style.css', ['style.css', 'text/css']], ['/auto-join.js', ['auto-join.js', 'text/javascript']]]);
async function api(path, body, token) {
  const response = await fetch(new URL(path, control), {method: 'POST', signal: AbortSignal.timeout(15000),
    headers: {'content-type': 'application/json', ...(token ? {authorization: `Bearer ${token}`} : {})},
    body: JSON.stringify(body)});
  const text = await response.text();
  let data; try { data = JSON.parse(text); } catch { throw new Error(`Control ${path}: HTTP ${response.status}: ${text.slice(0, 200)}`); }
  if (!response.ok) throw new Error(`Control ${path}: HTTP ${response.status}: ${JSON.stringify(data)}`);
  return data;
}
async function account() {
  const login = `perf-${randomBytes(12).toString('hex')}`;
  const password = randomBytes(24).toString('hex');
  const registered = await api('/api/v1/accounts', {login, password});
  const session = await api('/api/v1/sessions', {login, password});
  return {id: registered.user.id, token: session.session_token};
}
const owner = await account();
const {room_id: room} = await api('/api/v1/rooms', {}, owner.token);
const participants = new Map();
async function participant(identity, role) {
  const existing = participants.get(identity);
  if (existing) {
    if (existing.role !== role) throw new Error('Participant role cannot change');
    return existing.promise;
  }
  const entry = {role, promise: (async () => {
    const user = await account();
    await api('/api/v1/room-members', {room_id: room, user_id: user.id,
      role: role === 'publisher' ? 'speaker' : 'listener'}, owner.token);
    return user;
  })()};
  participants.set(identity, entry);
  try { return await entry.promise; } catch (error) { participants.delete(identity); throw error; }
}
const server = createServer(async (req, res) => {
  res.setHeader('Cache-Control', 'no-store');
  try {
    const path = new URL(req.url, 'http://localhost').pathname;
    if (req.method === 'GET' && path === '/config') {
      res.setHeader('Content-Type', 'application/json'); res.end(JSON.stringify({room})); return;
    }
    if (req.method === 'POST' && path === '/token') {
      let body = '';
      for await (const chunk of req) { body += chunk; if (body.length > 4096) throw new Error('Request too large'); }
      const input = JSON.parse(body);
      if (!/^demo-[a-f0-9-]{36}$/.test(input.identity) || input.room !== room || !['publisher', 'viewer'].includes(input.role))
        throw new Error('Invalid participant, room or role');
      const user = await participant(input.identity, input.role);
      const admission = await api('/api/v1/room-admissions', {room_id: room}, user.token);
      res.setHeader('Content-Type', 'application/json'); res.end(JSON.stringify(admission)); return;
    }
    if (req.method === 'GET' && files.has(path)) {
      const [name, type] = files.get(path);
      res.setHeader('Content-Type', `${type}; charset=utf-8`); res.end(await readFile(new URL(name, import.meta.url))); return;
    }
    res.writeHead(404).end('Not found');
  } catch (error) {
    console.error('Request failed:', error.message);
    if (!res.headersSent) res.writeHead(400, {'content-type': 'application/json'});
    res.end(JSON.stringify({error: error.message}));
  }
});
server.listen(port, '127.0.0.1', () => {
  console.log(`Cluster test: http://127.0.0.1:${port}/`);
  console.log(`Room: ${room}; control: ${control}`);
  console.log('Development accounts and room are stored in the control database. Ctrl+C to stop.');
});

