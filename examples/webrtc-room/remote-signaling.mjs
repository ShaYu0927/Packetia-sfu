import {createHash, randomBytes} from 'node:crypto';
import {request} from 'node:https';

const ticketLifetimeMs = 60000;
const upstreamTimeoutMs = 22000;

export function createRemoteSignaling(origin, log, agent) {
  const host = new URL(origin).host;
  const routes = new Map(), sockets = new Set();
  function offer(upstreamUrl, trace_id) {
    const now = Date.now();
    for (const [ticket, route] of routes) if (route.expires <= now) routes.delete(ticket);
    if (routes.size >= 256) routes.delete(routes.keys().next().value);
    const ticket = randomBytes(18).toString('base64url');
    const target = new URL(upstreamUrl);
    target.protocol = 'https:';
    routes.set(ticket, {target, trace_id, expires: now + ticketLifetimeMs});
    return `ws://${host}/demo-signaling?ticket=${ticket}`;
  }

  function track(socket) {
    sockets.add(socket);
    socket.on('error', () => socket.destroy());
    socket.once('close', () => sockets.delete(socket));
  }

  function reject(socket, status) {
    if (!socket.destroyed) socket.end(`HTTP/1.1 ${status}\r\nConnection: close\r\nContent-Length: 0\r\n\r\n`);
  }

  function upgrade(browser, client, head) {
    track(client);
    const ticket = /^\/demo-signaling\?ticket=([A-Za-z0-9_-]{24})$/.exec(browser.url)?.[1];
    const key = browser.headers['sec-websocket-key'];
    if (!ticket || browser.headers.host !== host || browser.headers.origin !== origin ||
        browser.method !== 'GET' || browser.headers.upgrade?.toLowerCase() !== 'websocket' ||
        browser.headers['sec-websocket-version'] !== '13' || browser.headers['sec-websocket-protocol'] !== 'packetia' ||
        typeof key !== 'string' || !/^[A-Za-z0-9+/]{22}==$/.test(key)) {
      reject(client, '403 Forbidden'); return;
    }
    const route = routes.get(ticket);
    routes.delete(ticket);
    if (!route || route.expires <= Date.now()) {reject(client, '403 Forbidden'); return;}

    const started = performance.now();
    const record = fields => log('server', 'signaling_proxy', {trace_id: route.trace_id,
      duration_ms: Math.round(performance.now() - started), ...fields});
    const upstream = request(route.target, {agent, headers: {
      Connection: 'Upgrade', Upgrade: 'websocket', Origin: origin,
      'Sec-WebSocket-Version': '13', 'Sec-WebSocket-Key': key, 'Sec-WebSocket-Protocol': 'packetia'
    }});
    let finished = false;
    const timer = setTimeout(() => upstream.destroy(Object.assign(new Error('WSS upgrade timed out'),
      {code: 'UPSTREAM_TIMEOUT'})), upstreamTimeoutMs);
    timer.unref();
    const finish = () => {finished = true; clearTimeout(timer);};
    const fail = fields => {
      if (finished) return;
      finish(); record({state: 'failed', ...fields}); reject(client, '502 Bad Gateway');
    };
    client.once('close', () => {finish(); upstream.destroy();});
    upstream.on('error', error => fail({code: error.code || 'UPSTREAM_ERROR'}));
    upstream.on('response', response => {fail({status: response.statusCode}); response.destroy();});
    upstream.on('upgrade', (response, peer, peerHead) => {
      const accept = createHash('sha1').update(key + '258EAFA5-E914-47DA-95CA-C5AB0DC85B11').digest('base64');
      if (client.destroyed || response.statusCode !== 101 || response.headers['sec-websocket-protocol'] !== 'packetia' ||
          response.headers['sec-websocket-accept'] !== accept || response.headers['sec-websocket-extensions']) {
        fail({code: 'INVALID_UPSTREAM_HANDSHAKE'}); peer.destroy(); return;
      }
      finish(); record({state: 'connected', status: 101, reused_socket: upstream.reusedSocket});
      track(peer); peer.setTimeout(0);
      client.once('close', () => peer.destroy());
      peer.once('close', () => client.destroy());
      client.write('HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: websocket\r\n' +
        `Sec-WebSocket-Accept: ${accept}\r\nSec-WebSocket-Protocol: packetia\r\n\r\n`);
      if (head.length) peer.write(head);
      if (peerHead.length) client.write(peerHead);
      client.pipe(peer).pipe(client);
    });
    upstream.end();
  }

  return {offer, upgrade, close() {routes.clear(); for (const socket of sockets) socket.destroy();}};
}
