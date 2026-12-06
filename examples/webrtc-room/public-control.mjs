import {request} from 'node:https';

const controlTimeoutMs = 24000;
const firstConnectionTimeoutMs = 14000;
const maxControlBodyBytes = 64 * 1024;
const retryableConnectionErrors = new Set(['CONTROL_CONNECT_TIMEOUT', 'ECONNRESET', 'EPIPE', 'ETIMEDOUT', 'EAI_AGAIN']);

export class PublicAdmissionError extends Error {
  constructor(status, message) {
    super(message);
    this.status = status;
  }
}

export function publicControlOrigin(value) {
  let url;
  try { url = new URL(value); } catch {}
  if (url?.protocol !== 'https:' || url.username || url.password || url.search || url.hash || url.pathname !== '/')
    throw new PublicAdmissionError(400, '请填写 Control 的 HTTPS 根地址，例如 https://sfu.example.com:8443。');
  return url.origin;
}

function sendControlRequest(origin, path, body, session, agent, signal, connectTimeoutMs) {
  return new Promise((resolve, reject) => {
    const payload = JSON.stringify(body);
    let connected = false, timer;
    const req = request(new URL(`/api/v1/${path}`, origin), {
      method: 'POST', agent, signal,
      headers: {'Content-Type': 'application/json', 'Content-Length': Buffer.byteLength(payload),
        ...(session && {Authorization: `Bearer ${session}`})}
    }, response => {
      const chunks = [];
      let size = 0;
      response.on('data', chunk => {
        size += chunk.length;
        if (size > maxControlBodyBytes) {
          response.destroy(Object.assign(new Error('Control response too large'), {code: 'CONTROL_RESPONSE_TOO_LARGE'}));
          return;
        }
        chunks.push(chunk);
      });
      response.on('error', reject);
      response.on('end', () => resolve({status: response.statusCode, body: Buffer.concat(chunks).toString()}));
    });
    if (connectTimeoutMs) {
      timer = setTimeout(() => req.destroy(Object.assign(new Error('Control connection timed out'),
        {code: 'CONTROL_CONNECT_TIMEOUT'})), connectTimeoutMs);
      timer.unref();
    }
    const ready = () => {connected = true; clearTimeout(timer);};
    req.on('socket', socket => {
      if (req.reusedSocket) ready();
      else socket.once('secureConnect', ready);
    });
    req.on('error', error => {
      clearTimeout(timer);
      error.beforeTls = !connected;
      reject(error);
    });
    req.end(payload);
  });
}

async function controlRequest(origin, path, body, session, agent, log) {
  const action = path === 'accounts' ? '注册账号' : path === 'sessions' ? '登录' : path === 'rooms' ? '创建会议' : '申请入房';
  const event = path === 'accounts' ? 'control_register' : path === 'sessions' ? 'control_login' : path === 'rooms' ? 'control_create_room' : 'control_admission';
  const start = performance.now();
  const record = fields => log(event, {duration_ms: Math.round(performance.now() - start), ...fields});
  const signal = AbortSignal.timeout(controlTimeoutMs);
  let response;
  try {
    try { response = await sendControlRequest(origin, path, body, session, agent, signal, firstConnectionTimeoutMs); }
    catch (error) {
      // A request cannot have reached Control if the TLS handshake did not finish.
      if (signal.aborted || !error.beforeTls || !retryableConnectionErrors.has(error.code)) throw error;
      record({state: 'retrying', code: error.code});
      response = await sendControlRequest(origin, path, body, session, agent, signal, 0);
    }
  } catch (error) {
    const code = signal.aborted ? 'CONTROL_TIMEOUT' : (error.cause?.code || error.code || error.name);
    record({state: 'failed', code: typeof code === 'string' && /^[A-Za-z0-9_]{1,50}$/.test(code) ? code : 'REQUEST_FAILED'});
    if (signal.aborted || error.code === 'CONTROL_CONNECT_TIMEOUT' || error.code === 'ETIMEDOUT')
      throw new PublicAdmissionError(504, `连接公网 Control 超时（${action}）。请稍后重试。`);
    throw new PublicAdmissionError(502, `无法连接 Control（${action}）。请检查 HTTPS 地址和证书。`);
  }
  record({status: response.status});
  if (response.status < 200 || response.status >= 300) {
    if (response.status === 403 && path === 'accounts')
      throw new PublicAdmissionError(403, '公网 Control 未开放账号注册，请使用已有账号或联系管理员。');
    if (response.status === 401)
      throw new PublicAdmissionError(401, session ? '账号会话已失效，请重新输入密码。' : '登录失败，请检查账号和密码。');
    if (response.status === 403 && session)
      throw new PublicAdmissionError(403, '此账号没有加入该房间的权限。');
    throw new PublicAdmissionError(502, `Control ${action}失败（HTTP ${response.status}）。`);
  }
  try { return JSON.parse(response.body); } catch {
    throw new PublicAdmissionError(502, `Control ${action}返回了无法读取的结果。`);
  }
}

export async function publicRoomAdmission(input, log, agent) {
  const origin = publicControlOrigin(input?.control_url);
  if (typeof input.room !== 'string' || !/^[A-Za-z0-9_.-]{1,64}$/.test(input.room))
    throw new PublicAdmissionError(400, '请填写有效的房间 ID。');

  const session = await accountSession(input, origin, log, agent);

  const admission = await controlRequest(origin, 'room-admissions', {room_id: input.room}, session, agent, log);
  let signaling;
  try { signaling = new URL(admission?.signaling_url); } catch {}
  if (admission?.room_id !== input.room || typeof admission.token !== 'string' || !admission.token ||
      signaling?.protocol !== 'wss:' || signaling.username || signaling.password || signaling.hash)
    throw new PublicAdmissionError(502, 'Control 没有为此房间返回有效的入房令牌和 WSS 地址。');
  return {token: admission.token, signaling_url: signaling.href, session_token: session};
}

async function accountSession(input, origin, log, agent) {
  let session = input.session_token;
  if (typeof session !== 'string' || !session) {
    if (typeof input.login !== 'string' || !input.login.trim() || typeof input.password !== 'string' || !input.password)
      throw new PublicAdmissionError(400, '请填写已有账号和密码。');
    const login = await controlRequest(origin, 'sessions', {login: input.login.trim(), password: input.password},
      undefined, agent, log);
    session = login?.session_token;
    if (typeof session !== 'string' || !session)
      throw new PublicAdmissionError(502, 'Control 没有返回账号会话。');
  }

  return session;
}

export async function publicCreateRoom(input, log, agent) {
  const origin = publicControlOrigin(input?.control_url);
  const session = await accountSession(input, origin, log, agent);
  const room = await controlRequest(origin, 'rooms', {}, session, agent, log);
  if (typeof room?.room_id !== 'string' || !/^[A-Za-z0-9_.-]{1,64}$/.test(room.room_id))
    throw new PublicAdmissionError(502, 'Control 没有返回有效的房间 ID。');
  return {room_id: room.room_id, session_token: session};
}

export async function publicRegister(input, log, agent) {
  const origin = publicControlOrigin(input?.control_url);
  if (typeof input.login !== 'string' || !/^demo-[a-f0-9]{32}$/.test(input.login) ||
      typeof input.password !== 'string' || !/^[a-f0-9]{64}$/.test(input.password))
    throw new PublicAdmissionError(400, '自动生成的账号无效。');
  await controlRequest(origin, 'accounts', {login: input.login, password: input.password, display_name: 'Demo user'}, undefined, agent, log);
  return {ok: true};
}
