# Packetia HTTP 与 WebSocket 接口文档

示例中的地址、ID、令牌和 SDP 用实际返回值替换。文档编排参考 ZLMediaKit。 [ZLMediaKit HTTP API 文档](https://github.com/ZLMediaKit/ZLMediaKit/wiki/MediaServer%E6%94%AF%E6%8C%81%E7%9A%84HTTP-API)

- [HTTP 接口列表](#http-接口列表)
- [HTTP 接口详解](#http-接口详解)
- [WebSocket 接口列表](#websocket-接口列表)
- [WebSocket 请求详解](#websocket-请求详解)
- [WebSocket 服务端推送](#websocket-服务端推送)

## HTTP 接口列表

| 方法与路径 | 功能 |
| --- | --- |
| [`POST /api/v1/accounts`](#http-account-create) | 注册账号 |
| [`POST /api/v1/sessions`](#http-session-login) | 登录并签发会话令牌 |
| [`GET /api/v1/me`](#http-account-me) | 读取当前登录身份 |
| [`POST /api/v1/sessions/renew`](#http-session-renew) | 续签登录会话 |
| [`DELETE /api/v1/sessions/current`](#http-session-logout) | 退出当前登录会话 |
| [`POST /api/v1/rooms`](#http-room-create) | 创建房间 |
| [`POST /api/v1/room-members`](#http-room-member-role) | 为房间账号设置角色 |
| [`POST /api/v1/room-admissions`](#http-room-admission) | 获取房间 WebSocket 地址和入房 JWT |
| [`POST /api/v1/rooms/participants`](#http-room-participants) | 分页查询房间成员 |
| [`POST /api/v1/rooms/participant`](#http-room-participant) | 查询单个房间成员 |
| [`POST /api/v1/rooms/participants/update`](#http-room-participant-update) | 修改成员资料或权限 |
| [`POST /api/v1/rooms/participants/remove`](#http-room-participant-remove) | 移除房间成员 |
| [`POST /api/v1/rooms/end`](#http-room-end) | 结束房间 |
| [`POST /api/v1/rooms/recordings/start`](#http-recording-start) | 在房间所属 SFU 开始录制 |
| [`POST /api/v1/agent-sessions`](#http-agent-create) | 派发语音 Agent 入房 |
| [`POST /api/v1/agent-sessions/get`](#http-agent-get) | 查询 Agent 会话状态 |
| [`POST /api/v1/agent-sessions/stop`](#http-agent-stop) | 请求 Agent 退出房间 |
| [`GET /healthz`](#http-health) | 查询进程健康状态 |
| [`GET /readyz`](#http-ready) | 查询服务就绪状态 |
| [`GET /api/v1/metrics`](#http-metrics) | 读取发送队列、Worker 和进程资源的 JSON 快照 |
| [`GET /metrics`](#http-metrics) | 读取发送队列、Worker 和进程资源的 JSON 快照 |
| [`POST /internal/v1/nodes/register`](#http-node-register) | 向 Control 注册 SFU 节点 |
| [`POST /internal/v1/nodes/heartbeat`](#http-node-heartbeat) | 续租 SFU 节点并查询待清理房间 |
| [`POST /internal/v1/rooms/release`](#http-node-room-release) | 回收房间节点分配 |
| [`POST /internal/v1/rooms/command`](#http-node-room-command) | 由 Control 向房间所属 SFU 下发管理命令 |
| [`POST /internal/v1/agent-workers/heartbeat`](#http-worker-heartbeat) | 注册 Agent Worker 并续租 |

## HTTP 接口详解

`CONTROL_URL` 指向 `PacketiaControl` 的客户端 HTTP 地址。集群示例通过 Caddy 转发 `/api/*` 和 `/healthz`。单进程 `Packetia` 开启 HTTP 和账号服务后也提供账号及监控接口。

`CONTROL_INTERNAL_URL` 和 `SFU_INTERNAL_URL` 指向各进程的内部监听地址。SFU 配置了 `management_url` 时启用内部房间管理接口。调用文档中的 `curl` 示例时，请先设置对应的地址变量。

- 客户端鉴权使用登录响应的 `session_token`，放入 `Authorization: Bearer <session_token>`。房主权限按该令牌对应的账号校验。
- 节点管理使用节点密钥。Agent Worker 心跳使用 Worker 注册令牌。
- JSON 请求体使用 `Content-Type: application/json`。下列状态码为实际 HTTP 状态。路由和鉴权层错误返回嵌套的 `error` 对象，SFU 转发错误也可能是 `{"type":"error","error":"...","code":"..."}`。`code` 随错误分支变化。

```json
{
  "error": {
    "code": "unauthenticated",
    "message": "Authentication required or credentials invalid."
  }
}
```

<a id="http-account-create"></a>

### `POST /api/v1/accounts`

- **功能**　注册账号。
- **鉴权**　匿名，服务需开启注册。

**请求参数**

| 参数 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `login` | `string` | 是 | 登录名，HTTP 层最多 256 字节 |
| `password` | `string` | 是 | 密码，HTTP 层最多 4096 字节 |
| `display_name` | `string` | 否 | 显示名称，最多 256 字节 |

**请求示例**

```bash
curl -i -X POST "$CONTROL_URL/api/v1/accounts" \
  -H 'Content-Type: application/json' \
  --data '{"login":"alice","password":"example-pass-123","display_name":"Alice"}'
```

**响应示例**　HTTP `201`。

```json
{
  "user": {
    "id": "user-001",
    "login": "alice",
    "display_name": "Alice",
    "status": "active",
    "created_at_unix_seconds": 1797408000
  }
}
```

`403 registration_disabled`、`409 already_exists`。

<a id="http-session-login"></a>

### `POST /api/v1/sessions`

- **功能**　登录并签发会话令牌。
- **鉴权**　匿名。

**请求参数**

| 参数 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `login` | `string` | 是 | 登录名，HTTP 层最多 256 字节 |
| `password` | `string` | 是 | 密码，HTTP 层最多 4096 字节 |

**请求示例**

```bash
curl -i -X POST "$CONTROL_URL/api/v1/sessions" \
  -H 'Content-Type: application/json' \
  --data '{"login":"alice","password":"example-pass-123"}'
```

**响应示例**　HTTP `200`。

```json
{
  "identity": {
    "user_id": "user-001",
    "session_id": "session-001",
    "display_name": "Alice"
  },
  "session_token": "<session-token>",
  "expires_at_unix_seconds": 1797494400
}
```

令牌随后用于 HTTP 请求头。`expires_at_unix_seconds` 为 Unix 秒。凭据无效时返回 `401 unauthenticated`。

<a id="http-account-me"></a>

### `GET /api/v1/me`

- **功能**　读取当前登录身份。
- **鉴权**　登录令牌。

**请求参数**

无。

**请求示例**

```bash
curl -i -X GET "$CONTROL_URL/api/v1/me" \
  -H "Authorization: Bearer $SESSION_TOKEN"
```

**响应示例**　HTTP `200`。

```json
{
  "user_id": "user-001",
  "session_id": "session-001",
  "display_name": "Alice"
}
```

<a id="http-session-renew"></a>

### `POST /api/v1/sessions/renew`

- **功能**　续签登录会话。
- **鉴权**　当前登录令牌。

**请求参数**

无。

**请求示例**

```bash
curl -i -X POST "$CONTROL_URL/api/v1/sessions/renew" \
  -H "Authorization: Bearer $SESSION_TOKEN"
```

**响应示例**　HTTP `200`。

```json
{
  "identity": {
    "user_id": "user-001",
    "session_id": "session-001",
    "display_name": "Alice"
  },
  "session_token": "<session-token>",
  "expires_at_unix_seconds": 1797494400
}
```

响应中的 `session_token` 是续签后的令牌。

<a id="http-session-logout"></a>

### `DELETE /api/v1/sessions/current`

- **功能**　退出当前登录会话。
- **鉴权**　登录令牌。

**请求参数**

无。

**请求示例**

```bash
curl -i -X DELETE "$CONTROL_URL/api/v1/sessions/current" \
  -H "Authorization: Bearer $SESSION_TOKEN"
```

**响应示例**　HTTP `204`。

响应体为空。

<a id="http-room-create"></a>

### `POST /api/v1/rooms`

- **功能**　创建房间。
- **鉴权**　登录令牌。

**请求参数**

| 参数 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `auto_start_agent` | `boolean` | 否 | 创建成功后尝试派发 Agent，默认 false |

**请求示例**

```bash
curl -i -X POST "$CONTROL_URL/api/v1/rooms" \
  -H "Authorization: Bearer $SESSION_TOKEN" \
  -H 'Content-Type: application/json' \
  --data '{}'
```

**响应示例**　HTTP `201`。

```json
{
  "room_id": "room-001"
}
```

传 `auto_start_agent: true` 时，受理成功会附 `agent_session`，其中含 `session_id`、`agent_id`。派发失败时保留 `201` 和 `room_id`，附 `agent_error`。

<a id="http-room-member-role"></a>

### `POST /api/v1/room-members`

- **功能**　为房间账号设置角色。
- **鉴权**　房主。

**请求参数**

| 参数 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `room_id` | `string` | 是 | 建房返回的房间 ID |
| `user_id` | `string` | 是 | 目标账号 ID |
| `role` | `string` | 是 | speaker 或 listener |

**请求示例**

```bash
curl -i -X POST "$CONTROL_URL/api/v1/room-members" \
  -H "Authorization: Bearer $SESSION_TOKEN" \
  -H 'Content-Type: application/json' \
  --data '{"room_id":"room-001","user_id":"user-002","role":"speaker"}'
```

**响应示例**　HTTP `200`。

```json
{
  "status": "ok",
  "effective": "next_join"
}
```

<a id="http-room-admission"></a>

### `POST /api/v1/room-admissions`

- **功能**　获取房间 WebSocket 地址和入房 JWT。
- **鉴权**　登录令牌与房间成员权限。

**请求参数**

| 参数 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `room_id` | `string` | 是 | 建房返回的房间 ID |

**请求示例**

```bash
curl -i -X POST "$CONTROL_URL/api/v1/room-admissions" \
  -H "Authorization: Bearer $SESSION_TOKEN" \
  -H 'Content-Type: application/json' \
  --data '{"room_id":"room-001"}'
```

**响应示例**　HTTP `200`。

```json
{
  "node_id": "sfu-a",
  "instance_id": "boot-001",
  "room_id": "room-001",
  "assignment_id": "assignment-001",
  "signaling_url": "wss://rtc.example.com/sfu-a/webrtc",
  "token": "<room-jwt>",
  "expires_at": 1797408060
}
```

`expires_at` 为 Unix 秒。Control 签发时的 JWT 有效期为 60 秒。

<a id="http-room-participants"></a>

### `POST /api/v1/rooms/participants`

- **功能**　分页查询房间成员。
- **鉴权**　房主。

**请求参数**

| 参数 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `room_id` | `string` | 是 | 建房返回的房间 ID |
| `limit` | `integer` | 否 | 每页 1–100 条，默认 20 |
| `cursor` | `string` | 否 | 上页 next_cursor，非空时须同时提供 revision |
| `revision` | `integer` | 否 | 上页返回的成员版本 |

**请求示例**

```bash
curl -i -X POST "$CONTROL_URL/api/v1/rooms/participants" \
  -H "Authorization: Bearer $SESSION_TOKEN" \
  -H 'Content-Type: application/json' \
  --data '{"room_id":"room-001","limit":20}'
```

**响应示例**　HTTP `200`。

```json
{
  "type": "participants",
  "room_id": "room-001",
  "revision": 8,
  "participants": [
    {
      "participant_id": "p-1234",
      "subject_id": "user-001",
      "name": "Alice",
      "metadata": "",
      "attributes": {},
      "state": "joined",
      "permissions": {
        "can_publish": true,
        "can_subscribe": true,
        "room_admin": true,
        "can_update_own_metadata": true
      }
    }
  ],
  "total": 1,
  "next_cursor": "",
  "assignment_id": "assignment-001"
}
```

游标为空时已到最后一页。房间分配代次或成员版本变更时返回 `409 snapshot_changed`，从第一页重查。尚未分配的房间返回空列表和空 `assignment_id`。

<a id="http-room-participant"></a>

### `POST /api/v1/rooms/participant`

- **功能**　查询单个房间成员。
- **鉴权**　房主。

**请求参数**

| 参数 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `room_id` | `string` | 是 | 建房返回的房间 ID |
| `participant_id` | `string` | 是 | SFU 返回的房间成员 ID |

**请求示例**

```bash
curl -i -X POST "$CONTROL_URL/api/v1/rooms/participant" \
  -H "Authorization: Bearer $SESSION_TOKEN" \
  -H 'Content-Type: application/json' \
  --data '{"room_id":"room-001","participant_id":"p-1234"}'
```

**响应示例**　HTTP `200`。

```json
{
  "type": "participant",
  "room_id": "room-001",
  "revision": 8,
  "participant": {
    "participant_id": "p-1234",
    "subject_id": "user-001",
    "name": "Alice",
    "metadata": "",
    "attributes": {},
    "state": "joined",
    "permissions": {
      "can_publish": true,
      "can_subscribe": true,
      "room_admin": true,
      "can_update_own_metadata": true
    }
  }
}
```

目标成员不存在时返回 `404 participant_not_found`。

<a id="http-room-participant-update"></a>

### `POST /api/v1/rooms/participants/update`

- **功能**　修改成员资料或权限。
- **鉴权**　房主。

**请求参数**

| 参数 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `room_id` | `string` | 是 | 建房返回的房间 ID |
| `participant_id` | `string` | 是 | SFU 返回的房间成员 ID |
| `name` | `string` | 否 | 显示名称，最多 256 字节 |
| `metadata` | `string` | 否 | 成员元数据，最多 4096 字节 |
| `attributes` | `object` | 否 | 属性增量。字符串值设置键，null 删除键。最多 32 项，键最多 64 字节，值最多 512 字节，总计最多 8192 字节 |
| `permissions` | `object` | 否 | 至少一个布尔字段。支持 can_publish、can_subscribe、room_admin、can_update_own_metadata |

**请求示例**

```bash
curl -i -X POST "$CONTROL_URL/api/v1/rooms/participants/update" \
  -H "Authorization: Bearer $SESSION_TOKEN" \
  -H 'Content-Type: application/json' \
  --data '{"room_id":"room-001","participant_id":"p-1234","name":"Alice Zhang"}'
```

**响应示例**　HTTP `200`。

```json
{
  "type": "participant_updated",
  "room_id": "room-001",
  "revision": 9,
  "participant": {
    "participant_id": "p-1234",
    "subject_id": "user-001",
    "name": "Alice Zhang",
    "metadata": "",
    "attributes": {},
    "state": "joined",
    "permissions": {
      "can_publish": true,
      "can_subscribe": true,
      "room_admin": true,
      "can_update_own_metadata": true
    }
  },
  "media_stopped": false,
  "stopped_sessions": []
}
```

至少传一个可更新字段。权限变更可能结束现有媒体会话，`stopped_sessions` 的每项包含 `session_id` 和 `role`。

<a id="http-room-participant-remove"></a>

### `POST /api/v1/rooms/participants/remove`

- **功能**　移除房间成员。
- **鉴权**　房主。

**请求参数**

| 参数 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `room_id` | `string` | 是 | 建房返回的房间 ID |
| `participant_id` | `string` | 是 | SFU 返回的房间成员 ID |

**请求示例**

```bash
curl -i -X POST "$CONTROL_URL/api/v1/rooms/participants/remove" \
  -H "Authorization: Bearer $SESSION_TOKEN" \
  -H 'Content-Type: application/json' \
  --data '{"room_id":"room-001","participant_id":"p-5678"}'
```

**响应示例**　HTTP `200`。

```json
{
  "type": "participant_removed",
  "room_id": "room-001",
  "participant_id": "p-5678",
  "revision": 10
}
```

<a id="http-room-end"></a>

### `POST /api/v1/rooms/end`

- **功能**　结束房间。
- **鉴权**　房主。

**请求参数**

| 参数 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `room_id` | `string` | 是 | 建房返回的房间 ID |

**请求示例**

```bash
curl -i -X POST "$CONTROL_URL/api/v1/rooms/end" \
  -H "Authorization: Bearer $SESSION_TOKEN" \
  -H 'Content-Type: application/json' \
  --data '{"room_id":"room-001"}'
```

**响应示例**　HTTP `200`。

```json
{
  "type": "room_ended",
  "room_id": "room-001",
  "released": true
}
```

直接在 Control 完成结束时，响应只含 `type` 和 `room_id`。

<a id="http-recording-start"></a>

### `POST /api/v1/rooms/recordings/start`

- **功能**　向目标 SFU 发送开录命令。
- **鉴权**　房主。

**请求参数**

| 参数 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `room_id` | `string` | 是 | 建房返回的房间 ID |
| `publisher_id` | `string` | 是 | 目标发布者的成员 ID，从轨道列表获取 |

**请求示例**

```bash
curl -i -X POST "$CONTROL_URL/api/v1/rooms/recordings/start" \
  -H "Authorization: Bearer $SESSION_TOKEN" \
  -H 'Content-Type: application/json' \
  --data '{"room_id":"room-001","publisher_id":"p-1234"}'
```

**响应示例**　HTTP `200`。

```json
{
  "type": "recording_started",
  "recording_id": 42,
  "publisher_id": "p-1234"
}
```

同一发布会话重复开录会返回已有任务的 `recording_id`。令牌无效返回 `401`，房主权限不符返回 `403`，房间未运行或发布者不在该房间返回 `404`，会话未发布或录制任务无法受理返回 `409`。

用房间 WebSocket 的 `get_recording` 查询状态，发送 `stop_recording` 收尾。MP4 由房间所属的 SFU 写入节点配置中的 `recording_directory`，默认是该进程工作目录下的 `recordings/`。 [查询录制](#ws-get-recording) · [停止录制](#ws-stop-recording)

<a id="http-agent-create"></a>

### `POST /api/v1/agent-sessions`

- **功能**　派发语音 Agent 入房。
- **鉴权**　房主。

**请求参数**

| 参数 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `room_id` | `string` | 是 | 建房返回的房间 ID |

**请求示例**

```bash
curl -i -X POST "$CONTROL_URL/api/v1/agent-sessions" \
  -H "Authorization: Bearer $SESSION_TOKEN" \
  -H 'Content-Type: application/json' \
  --data '{"room_id":"room-001"}'
```

**响应示例**　HTTP `201`。

```json
{
  "session_id": "agent-session-001",
  "room_id": "room-001",
  "state": "starting",
  "agent_id": "agent-001"
}
```

重复创建或容量冲突返回 `409`。Agent 禁用或无可用 Worker 时返回 `503`。

<a id="http-agent-get"></a>

### `POST /api/v1/agent-sessions/get`

- **功能**　查询 Agent 会话状态。
- **鉴权**　会话所有者。

**请求参数**

| 参数 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `session_id` | `string` | 二选一 | Agent 创建接口返回的会话 ID |
| `room_id` | `string` | 二选一 | 按房间查询当前 Agent 会话 |

**请求示例**

```bash
curl -i -X POST "$CONTROL_URL/api/v1/agent-sessions/get" \
  -H "Authorization: Bearer $SESSION_TOKEN" \
  -H 'Content-Type: application/json' \
  --data '{"room_id":"room-001"}'
```

**响应示例**　HTTP `200`。

```json
{
  "session_id": "agent-session-001",
  "room_id": "room-001",
  "state": "running",
  "agent_id": "agent-001",
  "participant_id": "p-agent001"
}
```

状态包括 `prepared`、`starting`、`running`、`stopping`、`stopped`、`failed`。错误存在时附 `error`。两个查询参数同时提供或都缺失时返回 `400`。没有可访问的会话时返回 `404`。

<a id="http-agent-stop"></a>

### `POST /api/v1/agent-sessions/stop`

- **功能**　请求 Agent 退出房间。
- **鉴权**　会话所有者。

**请求参数**

| 参数 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `session_id` | `string` | 是 | Agent 创建接口返回的会话 ID |

**请求示例**

```bash
curl -i -X POST "$CONTROL_URL/api/v1/agent-sessions/stop" \
  -H "Authorization: Bearer $SESSION_TOKEN" \
  -H 'Content-Type: application/json' \
  --data '{"session_id":"agent-session-001"}'
```

**响应示例**　HTTP `200`。

```json
{
  "session_id": "agent-session-001",
  "room_id": "room-001",
  "state": "stopping",
  "agent_id": "agent-001",
  "participant_id": "p-agent001"
}
```

退会在后台执行，任务回收后查询返回 `404`。已失败会话可直接清理。

<a id="http-health"></a>

### `GET /healthz`

- **功能**　查询进程健康状态。
- **鉴权**　匿名。

**请求参数**

无。

**请求示例**

```bash
curl -i -X GET "$CONTROL_URL/healthz"
```

**响应示例**　HTTP `200`。

```json
{
  "status": "ok",
  "role": "control",
  "meeting_state": 3,
  "meeting_error": 0
}
```

Control 在会议模块不可用时返回 `503` 和 `status: unavailable`。SFU 内部管理地址返回 `200` 与 `{"status":"ok","role":"sfu","node_id":"sfu-a"}`。

<a id="http-ready"></a>

### `GET /readyz`

- **功能**　查询服务就绪状态。
- **鉴权**　匿名。

**请求参数**

无。

**请求示例**

```bash
curl -i -X GET "$CONTROL_URL/readyz"
```

**响应示例**　HTTP `200`。

```json
{
  "status": "ok",
  "role": "control",
  "meeting_state": 3,
  "meeting_error": 0
}
```

Control 响应与 `/healthz` 相同。SFU 内部管理地址检查节点租约，返回 `{status,role,node_id}`。`status` 为 `ok` 或 `lease_expired`，对应 HTTP `200` 或 `503`。

<a id="http-metrics"></a>

### `GET /api/v1/metrics` / `GET /metrics`

- **功能**　读取发送队列、Worker 和进程资源的 JSON 快照。
- **鉴权**　匿名。

**请求参数**

无。

**请求示例**

```bash
curl -i -X GET "$CONTROL_URL/api/v1/metrics"
```

**响应示例**　HTTP `200`。

```json
{
  "schema_version": 1,
  "rate_window_seconds": 5,
  "monitor": {
    "healthy": true,
    "error_code": 0,
    "captured_monotonic_ns": 10000000000,
    "snapshot_age_ms": 2
  },
  "workers": [],
  "send_queues": [],
  "send_queue": {
    "bytes": 0,
    "packets": 0,
    "oldest_wait_ms": 0
  },
  "send": {
    "tcp": {
      "bytes_total": 0,
      "packets_total": 0,
      "failures_total": 0,
      "blocked_total": 0,
      "rejected_total": 0,
      "abandoned_packets_total": 0,
      "bitrate_bps": 0,
      "packet_rate_pps": 0,
      "dropped_packets_total": {
        "expired": 0,
        "invalidated": 0,
        "closed": 0,
        "cancelled": 0,
        "blocked": 0,
        "failed": 0,
        "callback_error": 0
      }
    },
    "udp": {
      "bytes_total": 0,
      "packets_total": 0,
      "failures_total": 0,
      "blocked_total": 0,
      "rejected_total": 0,
      "abandoned_packets_total": 0,
      "bitrate_bps": 0,
      "packet_rate_pps": 0,
      "dropped_packets_total": {
        "expired": 0,
        "invalidated": 0,
        "closed": 0,
        "cancelled": 0,
        "blocked": 0,
        "failed": 0,
        "callback_error": 0
      }
    }
  },
  "resources": {
    "logical_cpus": 8,
    "process_cpu_percent": 0,
    "host_cpu_percent": 0,
    "process_cpu_seconds": 0,
    "process_rss_bytes": 10485760,
    "host_memory_total_bytes": 17179869184,
    "host_memory_available_bytes": 10737418240
  }
}
```

两个路径返回同一结构。监控未就绪时返回 `503 unavailable`。SFU 需配置 `metrics_http_port`，支持这两个路径。 [指标字段说明](../monitoring/README.md)

<a id="http-node-register"></a>

### `POST /internal/v1/nodes/register`

- **功能**　向 Control 注册 SFU 节点。
- **鉴权**　节点密钥。

**请求参数**

| 参数 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `node_id` | `string` | 是 | 节点 ID |
| `instance_id` | `string` | 是 | 节点进程实例 ID |
| `signaling_url` | `string` | 是 | 面向客户端的 WebSocket 地址 |
| `max_rooms` | `integer` | 是 | 房间容量，1–10000 |
| `participants` | `integer` | 是 | 节点当前参与人数，0–65536 |
| `management_url` | `string` | 否 | 供 Control 访问的内部 HTTP 地址 |

**请求示例**

```bash
curl -i -X POST "$CONTROL_INTERNAL_URL/internal/v1/nodes/register" \
  -H "Authorization: Bearer $NODE_SECRET" \
  -H 'Content-Type: application/json' \
  --data '{"node_id":"sfu-a","instance_id":"boot-001","signaling_url":"wss://rtc.example.com/sfu-a/webrtc","max_rooms":100,"participants":1,"management_url":"http://sfu-a:18083"}'
```

**响应示例**　HTTP `200`。

```json
{
  "lease_seconds": 10,
  "reclaim": [
    {
      "room_id": "room-001",
      "assignment_id": "assignment-001",
      "closing": false
    }
  ]
}
```

<a id="http-node-heartbeat"></a>

### `POST /internal/v1/nodes/heartbeat`

- **功能**　续租 SFU 节点并查询待清理房间。
- **鉴权**　节点密钥。

**请求参数**

| 参数 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `node_id` | `string` | 是 | 节点 ID |
| `instance_id` | `string` | 是 | 节点进程实例 ID |
| `participants` | `integer` | 是 | 节点当前参与人数，0–65536 |

**请求示例**

```bash
curl -i -X POST "$CONTROL_INTERNAL_URL/internal/v1/nodes/heartbeat" \
  -H "Authorization: Bearer $NODE_SECRET" \
  -H 'Content-Type: application/json' \
  --data '{"node_id":"sfu-a","instance_id":"boot-001","participants":1}'
```

**响应示例**　HTTP `200`。

```json
{
  "lease_seconds": 10,
  "reclaim": [
    {
      "room_id": "room-001",
      "assignment_id": "assignment-001",
      "closing": false
    }
  ]
}
```

<a id="http-node-room-release"></a>

### `POST /internal/v1/rooms/release`

- **功能**　回收房间节点分配。
- **鉴权**　节点密钥。

**请求参数**

| 参数 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `node_id` | `string` | 是 | 节点 ID |
| `instance_id` | `string` | 是 | 节点进程实例 ID |
| `room_id` | `string` | 是 | 建房返回的房间 ID |
| `assignment_id` | `string` | 是 | 房间分配代次 |

**请求示例**

```bash
curl -i -X POST "$CONTROL_INTERNAL_URL/internal/v1/rooms/release" \
  -H "Authorization: Bearer $NODE_SECRET" \
  -H 'Content-Type: application/json' \
  --data '{"node_id":"sfu-a","instance_id":"boot-001","room_id":"room-001","assignment_id":"assignment-001"}'
```

**响应示例**　HTTP `200`。

```json
{
  "released": true
}
```

`released` 表示这次操作是否释放了匹配的房间分配。

<a id="http-node-room-command"></a>

### `POST /internal/v1/rooms/command`

- **功能**　由 Control 向房间所属 SFU 下发管理命令。
- **鉴权**　节点密钥。

**请求参数**

| 参数 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `node_id` | `string` | 是 | 节点 ID |
| `instance_id` | `string` | 是 | 节点进程实例 ID |
| `room_id` | `string` | 是 | 建房返回的房间 ID |
| `assignment_id` | `string` | 是 | 房间分配代次 |
| `command` | `object` | 是 | 含 type 及对应命令参数 |

**请求示例**

```bash
curl -i -X POST "$SFU_INTERNAL_URL/internal/v1/rooms/command" \
  -H "Authorization: Bearer $NODE_SECRET" \
  -H 'Content-Type: application/json' \
  --data '{"node_id":"sfu-a","instance_id":"boot-001","room_id":"room-001","assignment_id":"assignment-001","command":{"type":"participants","limit":20}}'
```

**响应示例**　HTTP `200`。

```json
{
  "type": "participants",
  "room_id": "room-001",
  "revision": 8,
  "participants": [
    {
      "participant_id": "p-1234",
      "subject_id": "user-001",
      "name": "Alice",
      "metadata": "",
      "attributes": {},
      "state": "joined",
      "permissions": {
        "can_publish": true,
        "can_subscribe": true,
        "room_admin": true,
        "can_update_own_metadata": true
      }
    }
  ],
  "total": 1,
  "next_cursor": ""
}
```

`command.type` 支持 `participants`、`participant`、`update_participant`、`remove_participant`、`end_room`、`start_recording`。参数对应客户端房间管理接口，`room_id` 放在外层。实例或分配不匹配时返回 `409`，租约失效或房间命令不可用时返回 `503`。

<a id="http-worker-heartbeat"></a>

### `POST /internal/v1/agent-workers/heartbeat`

- **功能**　注册 Agent Worker 并续租。
- **鉴权**　Agent Worker 注册令牌。

**请求参数**

| 参数 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `address` | `string` | 是 | Worker 的 IPv4 回环监听地址，格式为 127.0.0.1:<port> |
| `capacity` | `integer` | 是 | 可接收的会话数，0–128 |

**请求示例**

```bash
curl -i -X POST "$CONTROL_INTERNAL_URL/internal/v1/agent-workers/heartbeat" \
  -H "Authorization: Bearer $AGENT_WORKER_TOKEN" \
  -H 'Content-Type: application/json' \
  --data '{"address":"127.0.0.1:50051","capacity":16}'
```

**响应示例**　HTTP `200`。

```json
{
  "lease_seconds": 6
}
```

Control 启用 Worker 注册模式时提供该接口。

HTTP 路由和响应实现见 [账号](../server/api/AccountController.cpp)、[房间](../server/meeting/RoomController.cpp)、[Agent](../server/api/AgentController.cpp)、[指标](../server/api/MetricsController.cpp)、[Control 装配](../server/cluster/ControlApp.cpp)、[SFU 装配](../server/cluster/SfuApp.cpp)、[节点注册](../server/cluster/NodeController.cpp) 和 [SFU 内部房间管理](../server/meeting/RoomControlController.cpp)。

## WebSocket 接口列表

| 请求 `type` | 功能 |
| --- | --- |
| [`join`](#ws-join) | 首次加入房间 |
| [`resume`](#ws-resume) | 在重连宽限期内恢复成员与媒体会话 |
| [`leave`](#ws-leave) | 退出房间并关闭信令连接 |
| [`close`](#ws-leave) | 退出房间并关闭信令连接 |
| [`tracks`](#ws-tracks) | 获取房间的发布轨道快照 |
| [`participants`](#ws-participants) | 分页获取房间成员 |
| [`participant`](#ws-participant) | 读取单个房间成员 |
| [`update_participant`](#ws-update-participant) | 更新成员资料或权限 |
| [`remove_participant`](#ws-remove-participant) | 移除房间内的其他成员 |
| [`kick`](#ws-remove-participant) | 移除房间内的其他成员 |
| [`publish`](#ws-publish) | 创建发布会话并协商 SDP |
| [`subscribe`](#ws-subscribe) | 订阅指定轨道并创建下行媒体会话 |
| [`offer`](#ws-offer) | 对已有发布会话发起重协商 |
| [`restart_ice`](#ws-restart-ice) | 在已有媒体会话上重启 ICE |
| [`answer`](#ws-answer) | 提交对服务端 offer 的 SDP answer |
| [`rollback`](#ws-rollback) | 撤销服务端尚待完成的 SDP 协商 |
| [`unpublish`](#ws-unpublish) | 关闭指定的发布会话 |
| [`unsubscribe`](#ws-unsubscribe) | 关闭指定的订阅会话 |
| [`set_audio_subscription`](#ws-set-audio-subscription) | 静音或恢复当前成员的下行音频 |
| [`set_track_muted`](#ws-set-track-muted) | 静音或恢复本人发布的音轨 |
| [`start_recording`](#ws-start-recording) | 录制当前房间内一个发布者的流 |
| [`get_recording`](#ws-get-recording) | 查询任务状态和已完成文件 |
| [`stop_recording`](#ws-stop-recording) | 停止录制并等待 MP4 封装完成 |

## WebSocket 请求详解

通过入房许可返回的 `signaling_url` 连接，子协议为 `packetia`。客户端和服务端交换 JSON 文本帧，每条消息都有 `type`。首次入房发 `join`，同一成员断线恢复发 `resume`。两条消息都传入房 JWT，后续请求使用连接绑定的成员身份和权限。

`participant_id` 是房间成员 ID。轨道快照中的 `publisher_id` 使用同一个 ID。WebRTC 媒体 `session_id` 和 `recording_id` 为正整数。HTTP 登录和 Agent 使用独立的字符串 `session_id`。房间成员快照中的状态包括 `joining`、`joined`、`active`、`disconnected` 和 `reconnecting`。

单条消息上限 397312 字节，SDP 上限 65536 字节。通用错误为 `{"type":"error","error":"..."}`，鉴权、版本冲突等分支另附 `code`。

<a id="ws-join"></a>

### `join`

- **功能**　首次加入房间。
- **鉴权**　入房 JWT。

**请求参数**

| 参数 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `room_id` | `string` | 是 | 房间 ID，1–64 字节，允许字母、数字和 _-. |
| `token` | `string` | 是 | 该房间的入房 JWT |
| `name` | `string` | 否 | 显示名称，最多 256 字节 |
| `metadata` | `string` | 否 | 成员元数据，最多 4096 字节 |
| `attributes` | `object` | 否 | 属性增量。字符串值设置键，null 删除键。最多 32 项，键最多 64 字节，值最多 512 字节，总计最多 8192 字节 |

**请求示例**

```json
{
  "type": "join",
  "room_id": "room-001",
  "token": "<room-jwt>"
}
```

**响应示例**

```json
{
  "type": "joined",
  "room_id": "room-001",
  "participant_id": "p-1234",
  "resume_token": "<resume-token>",
  "subject_id": "user-001",
  "reconnect_timeout_ms": 5000,
  "revision": 1,
  "participant": {
    "participant_id": "p-1234",
    "subject_id": "user-001",
    "name": "Alice",
    "metadata": "",
    "attributes": {},
    "state": "joined",
    "permissions": {
      "can_publish": true,
      "can_subscribe": true,
      "room_admin": true,
      "can_update_own_metadata": true
    }
  }
}
```

可选资料字段需要本人资料更新权限。

<a id="ws-resume"></a>

### `resume`

- **功能**　在重连宽限期内恢复成员与媒体会话。
- **鉴权**　入房 JWT 和恢复令牌。

**请求参数**

| 参数 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `room_id` | `string` | 是 | 房间 ID，1–64 字节，允许字母、数字和 _-. |
| `token` | `string` | 是 | 该房间的入房 JWT |
| `participant_id` | `string` | 是 | 当前房间的成员 ID |
| `resume_token` | `string` | 是 | joined 或 resumed 返回的恢复令牌 |

**请求示例**

```json
{
  "type": "resume",
  "room_id": "room-001",
  "token": "<room-jwt>",
  "participant_id": "p-1234",
  "resume_token": "<resume-token>"
}
```

**响应示例**

```json
{
  "type": "resumed",
  "room_id": "room-001",
  "participant_id": "p-1234",
  "resume_token": "<resume-token>",
  "subject_id": "user-001",
  "signaling_generation": 2,
  "ice_restart": true,
  "media_sessions": [
    {
      "session_id": 101,
      "role": "publish",
      "ice_restart": true,
      "sdp_revision": 2
    }
  ],
  "participant": {
    "participant_id": "p-1234",
    "subject_id": "user-001",
    "name": "Alice",
    "metadata": "",
    "attributes": {},
    "state": "joined",
    "permissions": {
      "can_publish": true,
      "can_subscribe": true,
      "room_admin": true,
      "can_update_own_metadata": true
    }
  },
  "revision": 9
}
```

同一成员身份复用原 `participant_id`。按 `media_sessions` 中的 `ice_restart` 执行对应会话的 ICE 重启。

<a id="ws-leave"></a>

### `leave` / `close`

- **功能**　退出房间并关闭信令连接。
- **鉴权**　当前连接。

**请求参数**

无。

**请求示例**

```json
{
  "type": "leave"
}
```

**响应示例**

```json
{
  "type": "closed"
}
```

<a id="ws-tracks"></a>

### `tracks`

- **功能**　获取房间的发布轨道快照。
- **鉴权**　房间成员。

**请求参数**

无。

**请求示例**

```json
{
  "type": "tracks"
}
```

**响应示例**

```json
{
  "type": "tracks",
  "room_id": "room-001",
  "revision": 4,
  "tracks": [
    {
      "track_id": "track-audio-001",
      "publisher_id": "p-1234",
      "kind": "audio",
      "mime_type": "audio/opus",
      "muted": false
    }
  ]
}
```

`tracks` 每项的 `publisher_id` 可用于开录请求，`track_id` 可用于订阅请求。

<a id="ws-participants"></a>

### `participants`

- **功能**　分页获取房间成员。
- **鉴权**　房间成员。

**请求参数**

| 参数 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `limit` | `integer` | 否 | 每页 1–100 条，默认 20 |
| `cursor` | `string` | 否 | 上页 next_cursor，非空时须同时提供 revision |
| `revision` | `integer` | 否 | 上页返回的成员版本 |

**请求示例**

```json
{
  "type": "participants",
  "limit": 20
}
```

**响应示例**

```json
{
  "type": "participants",
  "room_id": "room-001",
  "revision": 8,
  "participants": [
    {
      "participant_id": "p-1234",
      "subject_id": "user-001",
      "name": "Alice",
      "metadata": "",
      "attributes": {},
      "state": "joined",
      "permissions": {
        "can_publish": true,
        "can_subscribe": true,
        "room_admin": true,
        "can_update_own_metadata": true
      }
    }
  ],
  "total": 1,
  "next_cursor": ""
}
```

使用上一页的 `next_cursor` 和 `revision` 继续分页。版本变化时收到 `snapshot_changed`，从第一页重查。

<a id="ws-participant"></a>

### `participant`

- **功能**　读取单个房间成员。
- **鉴权**　房间成员。

**请求参数**

| 参数 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `participant_id` | `string` | 是 | 当前房间的成员 ID |
| `revision` | `integer` | 否 | 要校验的成员快照版本 |

**请求示例**

```json
{
  "type": "participant",
  "participant_id": "p-1234"
}
```

**响应示例**

```json
{
  "type": "participant",
  "room_id": "room-001",
  "revision": 8,
  "participant": {
    "participant_id": "p-1234",
    "subject_id": "user-001",
    "name": "Alice",
    "metadata": "",
    "attributes": {},
    "state": "joined",
    "permissions": {
      "can_publish": true,
      "can_subscribe": true,
      "room_admin": true,
      "can_update_own_metadata": true
    }
  }
}
```

<a id="ws-update-participant"></a>

### `update_participant`

- **功能**　更新成员资料或权限。
- **鉴权**　本人资料权限或房间管理员。

**请求参数**

| 参数 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `participant_id` | `string` | 否 | 省略时更新本人 |
| `name` | `string` | 否 | 显示名称，最多 256 字节 |
| `metadata` | `string` | 否 | 成员元数据，最多 4096 字节 |
| `attributes` | `object` | 否 | 属性增量。字符串值设置键，null 删除键。最多 32 项，键最多 64 字节，值最多 512 字节，总计最多 8192 字节 |
| `permissions` | `object` | 否 | 至少一个布尔字段。支持 can_publish、can_subscribe、room_admin、can_update_own_metadata |

**请求示例**

```json
{
  "type": "update_participant",
  "name": "Alice Zhang"
}
```

**响应示例**

```json
{
  "type": "participant_updated",
  "room_id": "room-001",
  "revision": 9,
  "participant": {
    "participant_id": "p-1234",
    "subject_id": "user-001",
    "name": "Alice Zhang",
    "metadata": "",
    "attributes": {},
    "state": "joined",
    "permissions": {
      "can_publish": true,
      "can_subscribe": true,
      "room_admin": true,
      "can_update_own_metadata": true
    }
  },
  "media_stopped": false,
  "stopped_sessions": []
}
```

至少传一个可更新字段。修改他人或成员权限需要管理员权限。`stopped_sessions` 每项含 `session_id` 和 `role`。

<a id="ws-remove-participant"></a>

### `remove_participant` / `kick`

- **功能**　移除房间内的其他成员。
- **鉴权**　房间管理员。

**请求参数**

| 参数 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `participant_id` | `string` | 是 | 当前房间的成员 ID |

**请求示例**

```json
{
  "type": "remove_participant",
  "participant_id": "p-5678"
}
```

**响应示例**

```json
{
  "type": "participant_removed",
  "room_id": "room-001",
  "participant_id": "p-5678",
  "revision": 10
}
```

<a id="ws-publish"></a>

### `publish`

- **功能**　创建发布会话并协商 SDP。
- **鉴权**　具备发布权限。

**请求参数**

| 参数 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `sdp` | `string` | 是 | 浏览器生成的 SDP offer，最多 65536 字节 |
| `sdp_revisioned` | `boolean` | 否 | 启用发布 SDP 版本号，默认 false |

**请求示例**

```json
{
  "type": "publish",
  "sdp": "<RTCPeerConnection.localDescription.sdp>",
  "sdp_revisioned": true
}
```

**响应示例**

```json
{
  "type": "answer",
  "session_id": 101,
  "sdp": "<SDP answer>",
  "sdp_revision": 1
}
```

启用版本化时返回 `sdp_revision`，初始值为 1。

<a id="ws-subscribe"></a>

### `subscribe`

- **功能**　订阅指定轨道并创建下行媒体会话。
- **鉴权**　具备订阅权限。

**请求参数**

| 参数 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `sdp` | `string` | 是 | 浏览器生成的 SDP offer，最多 65536 字节 |
| `tracks` | `array<object>` | 是 | 1–8 项，每项包含字符串 track_id 和 mid。两者各自唯一，mid 长度 1–16 字节 |

**请求示例**

```json
{
  "type": "subscribe",
  "sdp": "<RTCPeerConnection.localDescription.sdp>",
  "tracks": [
    {
      "track_id": "track-audio-001",
      "mid": "0"
    }
  ]
}
```

**响应示例**

```json
{
  "type": "answer",
  "session_id": 102,
  "sdp": "<SDP answer>"
}
```

<a id="ws-offer"></a>

### `offer`

- **功能**　对已有发布会话发起重协商。
- **鉴权**　具备发布权限。

**请求参数**

| 参数 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `session_id` | `integer` | 是 | 媒体会话 ID，取 answer 返回的正整数 |
| `sdp` | `string` | 是 | 浏览器生成的 SDP offer，最多 65536 字节 |
| `base_revision` | `integer` | 条件必填 | 启用版本化时传当前 sdp_revision |
| `request_id` | `string` | 条件必填 | 启用版本化时必填，同一轮重试复用，长度 1–128 字节 |

**请求示例**

```json
{
  "type": "offer",
  "session_id": 101,
  "sdp": "<RTCPeerConnection.localDescription.sdp>",
  "base_revision": 1,
  "request_id": "offer-002"
}
```

**响应示例**

```json
{
  "type": "answer",
  "session_id": 101,
  "sdp": "<SDP answer>",
  "sdp_revision": 2
}
```

版本不匹配时返回 `sdp_revision_conflict` 和当前 `sdp_revision`。最近一次成功请求可以原样重试。`request_id` 绑定了不同请求时返回 `sdp_request_id_conflict`。

<a id="ws-restart-ice"></a>

### `restart_ice`

- **功能**　在已有媒体会话上重启 ICE。
- **鉴权**　具备对应媒体角色的权限。

**请求参数**

| 参数 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `session_id` | `integer` | 条件必填 | 双媒体会话或已启用版本化时必填 |
| `sdp` | `string` | 是 | 浏览器生成的 SDP offer，最多 65536 字节 |
| `base_revision` | `integer` | 条件必填 | 启用版本化时传当前 sdp_revision |
| `request_id` | `string` | 条件必填 | 启用版本化时必填，同一轮重试复用，长度 1–128 字节 |

**请求示例**

```json
{
  "type": "restart_ice",
  "session_id": 101,
  "sdp": "<RTCPeerConnection.localDescription.sdp>",
  "base_revision": 2,
  "request_id": "ice-003"
}
```

**响应示例**

```json
{
  "type": "answer",
  "session_id": 101,
  "sdp": "<SDP answer>",
  "sdp_revision": 3
}
```

版本规则与 `offer` 相同。

<a id="ws-answer"></a>

### `answer`

- **功能**　提交对服务端 offer 的 SDP answer。
- **鉴权**　具备对应媒体角色的权限。

**请求参数**

| 参数 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `negotiation_id` | `string` | 是 | 服务端 offer 中的原值 |
| `sdp` | `string` | 是 | SDP answer，最多 65536 字节 |
| `session_id` | `integer` | 否 | 同时拥有发布和订阅会话时必填 |

**请求示例**

```json
{
  "type": "answer",
  "session_id": 101,
  "negotiation_id": "2",
  "sdp": "<RTCPeerConnection.localDescription.sdp>"
}
```

**响应示例**

```json
{
  "type": "negotiated",
  "session_id": 101,
  "negotiation_id": "2",
  "sdp_revision": 2
}
```

启用版本化时响应附 `sdp_revision`。

<a id="ws-rollback"></a>

### `rollback`

- **功能**　撤销服务端尚待完成的 SDP 协商。
- **鉴权**　具备对应媒体角色的权限。

**请求参数**

| 参数 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `negotiation_id` | `string` | 是 | 服务端 offer 中的原值 |
| `session_id` | `integer` | 否 | 同时拥有发布和订阅会话时必填 |

**请求示例**

```json
{
  "type": "rollback",
  "session_id": 101,
  "negotiation_id": "2"
}
```

**响应示例**

```json
{
  "type": "rolled_back",
  "session_id": 101,
  "negotiation_id": "2",
  "sdp_revision": 2
}
```

启用版本化时响应附 `sdp_revision`。

<a id="ws-unpublish"></a>

### `unpublish`

- **功能**　关闭指定的发布会话。
- **鉴权**　具备发布权限。

**请求参数**

| 参数 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `session_id` | `integer` | 是 | 媒体会话 ID，取 answer 返回的正整数 |

**请求示例**

```json
{
  "type": "unpublish",
  "session_id": 101
}
```

**响应示例**

```json
{
  "type": "unpublished",
  "session_id": 101,
  "changed": true
}
```

`changed` 表示本次是否移除了会话。

<a id="ws-unsubscribe"></a>

### `unsubscribe`

- **功能**　关闭指定的订阅会话。
- **鉴权**　具备订阅权限。

**请求参数**

| 参数 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `session_id` | `integer` | 是 | 媒体会话 ID，取 answer 返回的正整数 |

**请求示例**

```json
{
  "type": "unsubscribe",
  "session_id": 102
}
```

**响应示例**

```json
{
  "type": "unsubscribed",
  "session_id": 102,
  "changed": true
}
```

`changed` 表示本次是否移除了会话。

<a id="ws-set-audio-subscription"></a>

### `set_audio_subscription`

- **功能**　静音或恢复当前成员的下行音频。
- **鉴权**　具备订阅权限。

**请求参数**

| 参数 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `session_id` | `integer` | 是 | 媒体会话 ID，取 answer 返回的正整数 |
| `track_id` | `string` | 是 | 当前会话绑定的轨道 ID |
| `muted` | `boolean` | 是 | true 静音，false 恢复 |

**请求示例**

```json
{
  "type": "set_audio_subscription",
  "session_id": 102,
  "track_id": "track-audio-001",
  "muted": true
}
```

**响应示例**

```json
{
  "type": "audio_subscription_updated",
  "session_id": 102,
  "track_id": "track-audio-001",
  "muted": true,
  "changed": true
}
```

<a id="ws-set-track-muted"></a>

### `set_track_muted`

- **功能**　静音或恢复本人发布的音轨。
- **鉴权**　具备发布权限。

**请求参数**

| 参数 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `session_id` | `integer` | 是 | 媒体会话 ID，取 answer 返回的正整数 |
| `track_id` | `string` | 是 | 当前会话绑定的轨道 ID |
| `muted` | `boolean` | 是 | true 静音，false 恢复 |

**请求示例**

```json
{
  "type": "set_track_muted",
  "session_id": 101,
  "track_id": "track-audio-001",
  "muted": true
}
```

**响应示例**

```json
{
  "type": "track_mute_updated",
  "session_id": 101,
  "track_id": "track-audio-001",
  "muted": true,
  "changed": true
}
```

<a id="ws-start-recording"></a>

### `start_recording`

- **功能**　录制当前房间内一个发布者的流。
- **鉴权**　房间管理员。

**请求参数**

| 参数 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `publisher_id` | `string` | 是 | 目标发布者的成员 ID，从 tracks 获取 |

**请求示例**

```json
{
  "type": "start_recording",
  "publisher_id": "p-1234"
}
```

**响应示例**

```json
{
  "type": "recording_started",
  "recording_id": 42,
  "publisher_id": "p-1234"
}
```

该开录消息用于单进程 `Packetia`。启用 `services.recording`，并将 `stream_defaults.recording` 设为 `false` 以按需开录。`recording_started` 表示任务已受理。集群使用 Control 的 HTTP 开录接口。 [HTTP 开录](#http-recording-start)

<a id="ws-get-recording"></a>

### `get_recording`

- **功能**　查询任务状态和已完成文件。
- **鉴权**　房间管理员。

**请求参数**

| 参数 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `recording_id` | `integer` | 是 | 开录响应中的正整数 |

**请求示例**

```json
{
  "type": "get_recording",
  "recording_id": 42
}
```

**响应示例**

```json
{
  "type": "recording_status",
  "recording_id": 42,
  "status": "recording",
  "files": []
}
```

状态包括 `starting`、`recording`、`waiting_for_media`、`stopping`、`completed`、`empty`、`failed`。可查询最近结束的 128 个任务。

<a id="ws-stop-recording"></a>

### `stop_recording`

- **功能**　停止录制并等待 MP4 封装完成。
- **鉴权**　房间管理员。

**请求参数**

| 参数 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `recording_id` | `integer` | 是 | 开录响应中的正整数 |

**请求示例**

```json
{
  "type": "stop_recording",
  "recording_id": 42
}
```

**响应示例**

```json
{
  "type": "recording_stopped",
  "recording_id": 42,
  "status": "completed",
  "files": [
    "1797408000000-1-1.mp4"
  ]
}
```

结果为 `completed`、`empty` 或 `failed`。`files` 提供相对于录制目录的已完成文件路径。

WebSocket 消息定义与分派见 [SignalMessages](../server/signaling/SignalMessages.h)、[AdmissionValidator](../server/signaling/AdmissionValidator.cpp) 和 [RoomSignalHandler](../server/signaling/RoomSignalHandler.cpp)。

## WebSocket 服务端推送

| 消息 `type` | 发送时机 |
| --- | --- |
| [`tracks_changed`](#event-tracks-changed) | 轨道增删或状态更新。入房或恢复后也可收到 |
| [`participants_changed`](#event-participants-changed) | 成员版本变化。用新版本重新请求成员列表 |
| [`permissions_changed`](#event-permissions-changed) | 其他操作者更新当前成员的权限 |
| [`removed`](#event-removed) | 被踢出或房间关闭。房间关闭时 reason 为 room_closed |
| [`offer`](#event-offer) | 服务端发起协商。客户端回 answer 或 rollback。仅版本化会话带 base_revision |
| [`media_closed`](#event-media-closed) | 某个媒体会话关闭或超时 |
| [`error`](#event-error) | 请求或连接处理失败。按错误分支附 code、session_id 或 negotiation_id |

<a id="event-tracks-changed"></a>

### `tracks_changed`

轨道增删或状态更新。入房或恢复后也可收到。

**消息示例**

```json
{
  "type": "tracks_changed",
  "room_id": "room-001",
  "revision": 4,
  "tracks": [
    {
      "track_id": "track-audio-001",
      "publisher_id": "p-1234",
      "kind": "audio",
      "mime_type": "audio/opus",
      "muted": false
    }
  ]
}
```

<a id="event-participants-changed"></a>

### `participants_changed`

成员版本变化。用新版本重新请求成员列表。

**消息示例**

```json
{
  "type": "participants_changed",
  "room_id": "room-001",
  "revision": 11
}
```

<a id="event-permissions-changed"></a>

### `permissions_changed`

其他操作者更新当前成员的权限。

**消息示例**

```json
{
  "type": "permissions_changed",
  "room_id": "room-001",
  "revision": 9,
  "participant": {
    "participant_id": "p-1234",
    "subject_id": "user-001",
    "name": "Alice Zhang",
    "metadata": "",
    "attributes": {},
    "state": "joined",
    "permissions": {
      "can_publish": true,
      "can_subscribe": true,
      "room_admin": true,
      "can_update_own_metadata": true
    }
  },
  "media_stopped": false,
  "stopped_sessions": []
}
```

<a id="event-removed"></a>

### `removed`

被踢出或房间关闭。房间关闭时 reason 为 room_closed。

**消息示例**

```json
{
  "type": "removed",
  "reason": "kicked",
  "room_id": "room-001",
  "participant_id": "p-1234"
}
```

<a id="event-offer"></a>

### `offer`

服务端发起协商。客户端回 answer 或 rollback。仅版本化会话带 base_revision。

**消息示例**

```json
{
  "type": "offer",
  "session_id": 101,
  "negotiation_id": "2",
  "sdp": "<SDP offer>",
  "base_revision": 2
}
```

<a id="event-media-closed"></a>

### `media_closed`

某个媒体会话关闭或超时。

**消息示例**

```json
{
  "type": "media_closed",
  "session_id": 101,
  "role": "publish",
  "reason": "WebRTC connection closed or timed out"
}
```

<a id="event-error"></a>

### `error`

请求或连接处理失败。按错误分支附 code、session_id 或 negotiation_id。

**消息示例**

```json
{
  "type": "error",
  "session_id": 101,
  "negotiation_id": "2",
  "error": "Negotiation timed out; previous media retained"
}
```
