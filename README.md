# Packetia SFU

基于 C++17 的音视频服务学习与实验项目，围绕房间、发布订阅和 RTP/RTCP 转发实现 SFU，
并提供录制、转码、混流及 AI 处理组件的接入边界。

项目正在逐步拆清媒体核心、业务控制和处理组件的职责。当前支持单进程运行，以及独立控制服务与多个 SFU 节点；
语音 Agent 支持独立 Worker。录制支持单进程和集群 SFU，转码和混流组件在单进程入口运行。

- [当前能力与限制](#当前能力与限制)
- [架构与模块](#架构与模块)
- [集群现状与演进方向](#集群现状与演进方向)
- [构建与依赖](#构建与依赖)
- [运行方式](#运行方式)
- [接口文档](docs/api.md)
- [SIP 设备注册](#sip-设备注册)
- [发送侧控制与恢复](#发送侧控制与恢复)
- [日志](#日志)
- [近期改动与验证](#近期改动与验证)
- [处理组件与构建目标](#处理组件与构建目标)
- [录制与会议合成](#录制与会议合成)
- [测试](#测试)
- [后续拆分方向](#后续拆分方向)
- [详细文档](#详细文档)

## 当前能力与限制

| 模块 | 已有能力 | 当前边界 |
| --- | --- | --- |
| WebRTC / SFU | WebSocket 信令、H264/Opus 协商、ICE-Lite、DTLS/SRTP、独立发布与订阅双会话，支持在原发布会话中重协商轨道 | 每个订阅会话最多 8 条轨道，订阅轨道集合通过新的订阅会话更新 |
| RTP / RTCP | 接收排序、H264 组帧、NACK、PLI/FIR、TWCC/RR、发送侧带宽控制、H264 Simulcast 自动选层及升层探测、切层时定向清理 Pacer 与 WebRTC 有界 Pacer | Opus 内置 FEC 支持上行 SDP 协商。SVC、丢弃已编号包后的序号空洞和其他视频格式的完整 RTP 接入仍待完善 |
| 断线恢复 | 信令恢复、参与者保留、同会话 ICE restart | 同进程内恢复，不包含服务重启或跨节点媒体迁移 |
| TURN / STUN | UDP 中继、长期凭证认证、权限与通道、IPv4/IPv6 | 不支持 TURN TCP/TLS；TLS 传输组件尚未接入 WSS/TURN 监听 |
| SIP | TCP 入站 `REGISTER`、Digest 鉴权、设备绑定的查询、续期和注销，以及 `INVITE` 的拒绝、取消和失败响应确认 | 注册表为进程内存，每个设备一个 `Contact`。来电入口覆盖失败响应流程，默认回 `501` |
| 录制 | H264/AAC fMP4 切片直接落盘、逐流启停、房间按需录制与文件路径返回 | 浏览器 Opus 音轨暂不参与录制，会议合成需要接入混流后端 |
| 视频转码 | FFmpeg 软件编解码，支持 H264/H265/VP8/VP9/AV1，一次解码生成多档输出 | 依赖本机 FFmpeg 实现；尚无远程任务 API、派生流 RTP 输出与浏览器播放闭环 |
| 混流 | 输入配置、任务生命周期、有界队列及输出接口 | 实际拼画面、混音和编解码后端需要实现 `IMixBackend` |
| 语音 Agent | Control 管理会话和房主权限，独立 Worker 经 gRPC 接收任务，支持 WebSocket 入退房、Opus 订阅、外接 ASR 和文本客服 | 音频识别要求房间内恰有一条符合条件的 Opus 音轨，语音回复需接入 TTS 和音轨发布 |
| 控制面 | 账号与会话、房间管理、节点注册与心跳、房间分配、JWT 准入 | 单控制服务与 SQLite；同一房间固定一个 SFU，尚无跨节点媒体分发和节点故障迁移 |
| 监控 | HTTP 指标快照、Worker、发送队列与进程资源指标 | 混流和转码自有队列的指标尚未统一覆盖 |

RTSP、RTMP、SIP 等协议代码与服务入口保留在项目中，具体接入和互通边界见[技术参考](docs/reference.md)。
下行发送轨道将 RTP 序号与恢复映射、重传缓存和反馈状态分开管理；WebRTC 的 TWCC 发送历史在 UDP socket 接受数据后记录，
切网或关闭导致失效的排队任务不会写入新路径历史。RTP 重传目前仍使用原包，RTX 协商与构包尚未接通。
编解码计算层支持某种格式，并不意味着该格式已经贯通协议、容器和浏览器播放。
项目尚未完成系统容量压测，配置中的会话上限不代表实际承载能力。

## 架构与模块

```text
应用入口与组装
├─ Packetia：网络服务 + 媒体核心 + 本地处理组件
├─ PacketiaControl：账号、会议控制、节点调度与入房凭证
└─ PacketiaSfu：房间运行时、连接管理与媒体转发

媒体数据
RTP 接收 / 解包 → 完整编码帧 → EncodedFrameRouter
                              ├─ 录制
                              ├─ 混流任务 → 独立输出路由
                              └─ 转码任务 → 独立输出路由
```

`ServerApp` 负责应用资源、配置协调和生命周期，通过服务接口控制处理组件。
`MediaProcessingServices` 描述组件集合与输出路由；默认工厂只创建对象，实际线程和任务由各服务管理。
服务启动失败会回滚，停机按依赖顺序排空资源。

房间、成员、媒体会话和发送队列的归属及释放顺序见[资源生命周期](#房间与媒体资源生命周期)。
临时 WebSocket 断开保留成员及媒体等待恢复；退出或结束房间时，先关闭发送与协议，再解除轨道关系和成员身份。

| 目录 | 主要职责 |
| --- | --- |
| `server/` | 应用启动、信令接入、HTTP 接口和进程组装 |
| `service/core/` | 通用服务生命周期 |
| `service/meeting/`、`service/Cluster/` | 会议业务、节点租约和房间调度 |
| `service/processing/` | 处理组件接口集合、工厂类型和默认本地组装 |
| `service/RecordService/` | 逐流录制、fMP4 封装与切片完成通知 |
| `service/AIService/` | Agent Worker、语音会话管理及房间接入 |
| `service/ConferenceMixService/` | 混流任务和后端接口 |
| `service/TranscodeService/` | 转码任务、队列和运行时 |
| `media/` | 媒体类型、流与轨道、帧路由、端点、质量控制和 codec 适配 |
| `media/routing/`、`media/types/` | 编码帧分发与订阅、公共媒体帧类型 |
| `protocol/` | 协议、RTP/RTCP、ICE、WebRTC、TURN 等实现 |
| `network/`、`utils/` | 网络传输、EventLoop、线程与有界队列 |
| `config/`、`monitoring/` | 配置快照与运行指标 |

### 房间与媒体资源生命周期

Control 记录会议和房主权限，并签发入房凭证。SFU 在收到 `join` 后绑定当前 WebSocket 与 `Participant`。`Room` 按 `track_id` 记录发布者与订阅关系，发布和订阅各有一个 `WebRtcSessionContext`，共用同一个房间成员身份。[入房信令](server/signaling/RoomSignalHandler.cpp) · [房间索引](Room/Room.h) · [媒体会话资源](server/WebRtcSessionContext.h)

| 操作 | 服务端处理 |
| --- | --- |
| WebSocket 临时断开 | 成员进入 `Reconnecting`，回滚未完成的协商，保留可恢复的发布、订阅和轨道 |
| 在恢复期限内 `resume` | 校验凭证并把原成员绑定到新连接，递增绑定代次，根据会话结果处理 ICE restart |
| `unpublish` / `unsubscribe` | 关闭对应方向的媒体会话，保留成员和另一方向的会话 |
| 退出、恢复超时或移除成员 | 清理该成员的发布与订阅会话，释放参与者名额。最后一个成员离开后回收房间分配 |
| `end_room` | 先退役房间分配，再清理该房间的全部成员和媒体资源 |

`RemoveMediaSession()` 先关闭发送闸门、接收入口和 Pacer，再在房间线程同步停止 ICE、DTLS 和 SRTP。随后撤销房间轨道关系与媒体角色，注销 UDP mux、Endpoint 和发布流。`RemoveSession()` 清理两个媒体方向后再移除成员。单轨取消订阅只关闭该订阅路由和发送器，连接仍可承载其他订阅。账号注销与 SFU 踢人各有独立入口。[关闭顺序](server/signaling/RoomSignalHandler.cpp) · [下行订阅清理](media/endpoint/DownlinkTrackManager.cpp)

## 集群现状与演进方向

当前已实现“多个房间分配到多个 SFU 节点”，单个房间的在线成员与媒体运行时仍由一个节点管理：

```text
客户端 → PacketiaControl：检查权限、查询或分配房间归属、签发入房令牌
                       ├─ 房间 A → SFU 1
                       └─ 房间 B → SFU 2
客户端 → 目标 SFU：WebSocket 信令与 WebRTC 媒体连接
```

`POST /api/v1/room-admissions` 返回 `signaling_url` 和令牌；客户端随后连接对应 SFU，
媒体无需经过 Control。已有房间沿用原绑定；新房间从租约有效且房间容量未满的节点中选择，
主要比较已绑定房间数与 `max_rooms` 的比例，其次比较参与人数。

| 状态 | 当前归属与存储 |
| --- | --- |
| 房间业务权限、节点注册与租约、房间绑定 | Control 的 SQLite 数据库，由事务协调分配 |
| 在线成员、发布轨道、订阅关系 | 房间所属 SFU 的内存；管理请求先定位节点再转发 |
| 连接、TWCC、Pacer、发送历史 | 实际服务该连接的 SFU 本地状态 |

`node_id` 标识节点，`instance_id` 区分进程实例，`assignment_id` 区分房间分配代次。
集群节点分配与进程内 Owner 分配是两层职责：前者决定房间在哪个节点，后者决定在哪个执行线程。
当前使用房间哈希固定 Owner，Owner 内串行，多个 Owner 和媒体 Worker 并行；WebRTC 共用 UDP 收发入口。

客户端信令进入每条 WebSocket 对应的有界请求队列。房间状态变更通过进程内 `EventBus` 通知信令层，房间线程在 `Tick()` 中按版本将更新放进各成员的响应队列。`tracks_changed` 携带当前房间的轨道快照，`participants_changed` 携带房间 ID 和成员版本，详细成员资料通过 `participant` 或 `participants` 查询。[信令通道](server/signaling/SignalSession.h) · [房间事件与通知](server/signaling/RoomSignalHandler.cpp)

已有轨道的房间在 `joined` 后补发轨道快照，`resumed` 后也会补发当前快照，空列表用于清除客户端缓存。主动查询 `tracks` 和推送 `tracks_changed` 使用相同的 `room_id` 和轨道 `revision`。

客户端可在 `publish` 请求设置 `"sdp_revisioned": true`，首次成功时收到 `sdp_revision: 1`。该会话后续提交 `offer` 或 `restart_ice` 时，携带 `session_id`、已应用的 `base_revision` 和本次协商的 `request_id`。同一轮重试原样重发请求。SFU 保留产生当前版本的 Answer，版本过期时返回 `sdp_revision_conflict` 和当前版本。信令恢复时，`resumed.media_sessions` 带回启用此协议的会话版本。

房主经 Control 调用 `POST /api/v1/rooms/participants` 时，Control 从房间所属 SFU 读取成员快照。翻页时原样回传 `next_cursor` 为 `cursor`，并带上同页的 `revision`。房间重新分配或成员版本变更时返回 HTTP 409 `snapshot_changed`，客户端从第一页重新读取。响应的 `assignment_id` 标识快照所属的分配代次。

后续重点是“单个逻辑房间跨多个 SFU”，先面向少量发布者、大量观众设计。以下为目标结构，尚未实现：

```text
                  同一个逻辑房间
主播 → 源 SFU ──┬─→ 接入 SFU 1 → 部分观众
                ├─→ 接入 SFU 2 → 部分观众
                └─→ 接入 SFU 3 → 部分观众
```

需要增加跨节点媒体转发、源流目录、按用户分配接入节点，以及节点间的权限和房间状态协调。
每个接入节点维护自己的用户连接与反馈状态；房间规则和流目录按需共享。
多人发布场景还需限制每个用户实际订阅的流数。多个大房间是在这些分发关系上继续做负载分配。

Redis、MySQL/PostgreSQL 或 OceanBase 都属于后续存储方案评估，目前均未接入；
跨机器部署多个 Control 需要明确共享状态的权威存储、原子分配与故障处理规则，不能直接共享本地 SQLite 文件。
增加数据库节点或同机 Docker 容器不等于增加媒体出口容量。

下一步先验证现有集群入房路径并测量节点容量，再以“两台 SFU 服务同一房间的一路源流”为跨节点分发的首个验收目标。
当前尚无万人房间、多房间大规模并发或公网弱网容量的实测结论。
控制服务与 SFU 的状态归属、租约过期行为及真实浏览器故障测试见
[控制服务与媒体服务的职责边界](docs/control-media-boundaries.md)。
部署入口见[集群 README](deploy/cluster/README.md)，源码与接口见[会议控制与节点调度](docs/reference.md#会议控制与节点调度)。

## 构建与依赖

需要支持 C++17 的编译器、CMake 3.16 以上版本、`pkg-config`、OpenSSL、SQLite 3.24 以上版本，
以及 FFmpeg 的 libavformat、libavcodec、libavutil、libswscale 开发库。
默认启用 libwebsockets；WebRTC 媒体运行需要 libsrtp2，控制面 HTTP 客户端需要 libcurl。

`BUILD_TESTING` 默认开启，需要 GoogleTest。录像集成测试另需 `ffmpeg` 命令行、Python 3 及相应编码器。
项目默认使用系统 FFmpeg 开发包，也支持从 `third/ffmpeg` 编译后通过 `PACKETIA_FFMPEG_ROOT` 接入。
源码构建、组件选择和录制 / 转码复测见[FFmpeg 源码构建说明](third/ffmpeg/README.md)。
Agent 可选的 gRPC C++ 依赖支持随项目编译 `third/grpc`，或使用已安装的库；
gRPC v1.85.0 及 C++ 构建所需依赖已随仓库提供；macOS/Linux 配置和 RPC 验证见
[gRPC 构建说明](third/grpc/PACKETIA.md)。
以下命令均从仓库根目录执行。

### Linux

Ubuntu / Debian：

```sh
sudo apt update
sudo apt install build-essential cmake pkg-config libssl-dev libsqlite3-dev \
  libavformat-dev libavcodec-dev libavutil-dev libswscale-dev \
  libwebsockets-dev libsrtp2-dev libcurl4-openssl-dev libgtest-dev

cmake -S . -B build/dev -DBUILD_TESTING=ON
cmake --build build/dev --parallel
```

### macOS

安装 Xcode Command Line Tools 和 Homebrew 后：

```sh
brew install cmake pkgconf googletest openssl@3 ffmpeg sqlite libwebsockets libsrtp

cmake -S . -B build/dev -DBUILD_TESTING=ON \
  -DCMAKE_PREFIX_PATH="$(brew --prefix)" \
  -DOPENSSL_ROOT_DIR="$(brew --prefix openssl@3)" \
  -DPACKETIA_LIBWEBSOCKETS_ROOT="$(brew --prefix libwebsockets)"
cmake --build build/dev --parallel
```

### 常用构建选项

| 选项 | 默认值 | 用途 |
| --- | --- | --- |
| `BUILD_TESTING` | `ON` | 构建测试并查找 GoogleTest |
| `PACKETIA_WITH_LIBWEBSOCKETS` | `ON` | WebSocket 信令和相应 HTTP 后端 |
| `PACKETIA_WITH_SRTP` | `ON` | 查找并启用 libsrtp2 媒体后端 |
| `PACKETIA_BUILD_RECORDING_TESTS` | `OFF` | 额外的 FFmpeg 录像集成测试 |
| `PACKETIA_FFMPEG_ROOT` | 空 | 指定自编译 FFmpeg 安装目录；头文件、容器 / 编解码库与缩放库统一从该目录查找 |
| `PACKETIA_WITH_GRPC` | `OFF` | 为 Agent 服务启用 gRPC C++ 编译依赖 |
| `PACKETIA_GRPC_PROVIDER` | `source` | `source` 随项目编译，`package` 查找已安装的库 |
| `PACKETIA_GRPC_SOURCE_DIR` | `third/grpc` | 指定 gRPC 源码目录；源码方式需要 CMake 3.22+ |
| `PACKETIA_GRPC_ROOT` | 空 | `package` 方式使用的 gRPC 安装目录 |

编译仓库内的 FFmpeg 并用于主程序：

```sh
python3 scripts/build_ffmpeg.py --jobs 4
cmake -S . -B build/ffmpeg-app -DPACKETIA_FFMPEG_ROOT="$PWD/build/ffmpeg/install"
cmake --build build/ffmpeg-app --target Packetia --parallel 4
```

基础构建包含常用解码、AAC 编码、容器与缩放库；H264/H265 等软件编码需显式启用外部 codec。
脚本使用独立的源码、工作和安装目录，不写系统目录，构建产物留在已忽略的 `build/` 中。

只构建需要的程序：

```sh
cmake --build build/dev --target Packetia --parallel
cmake --build build/dev --target PacketiaControl PacketiaSfu --parallel
```

`PacketiaControl` 需要 libwebsockets，`PacketiaSfu` 还要求检测到 libsrtp2。
关闭相关依赖后，不会生成所有 WebRTC 示例、集群入口和测试目标。

## 运行方式

### 单进程开发

```sh
./build/dev/Packetia --check-config
./build/dev/Packetia
```

首次配置时，CMake 将 [config/packetia.json](config/packetia.json) 复制到构建目录；后续构建保留其中的修改。
默认开发配置启用账号服务和本机 HTTP API，监听 `127.0.0.1:8081`，RTSP 端口为 `8554`。
Ctrl+C 会停止服务并排空资源。

```sh
./build/dev/Packetia --config config/packetia.http-local.json
./build/dev/Packetia --help

# 未登录时预期返回 401。
curl -i http://127.0.0.1:8081/api/v1/me
```

配置查找顺序为 `--config`、`PACKETIA_CONFIG`、可执行文件旁的 `packetia.json`、当前目录的 `packetia.json`、
`config/packetia.json`，最后使用内置默认值。环境变量可覆盖对应配置。
数据库、录像等相对路径按进程工作目录解析，建议从仓库根目录运行。

完整字段见 [AppConfig](config/AppConfig.h) 和[配置示例](config/packetia.example.json)。
内置默认值与仓库开发配置不同；部署时应明确设置监听地址、凭据和功能开关。

### 控制服务与多个 SFU 节点

```sh
cmake --build build/dev --target PacketiaControl PacketiaSfu --parallel
python3 scripts/run_cluster_local.py --build-dir build/dev --nodes 2
```

启动脚本生成本地凭据、配置和节点日志，并运行一个控制服务与两个 SFU。
也可以分别执行 `build/dev/server/PacketiaControl CONFIG.json` 和 `build/dev/server/PacketiaSfu CONFIG.json`。
配置模板与容器定义位于 [deploy/cluster](deploy/cluster)。

Docker 部署支持生成节点配置与持久密钥、健康检查启动顺序，以及 Caddy HTTPS/WSS 入口：

```sh
python3 deploy/cluster/deploy.py init --domain rtc.example.com --public-ip 203.0.113.10
python3 deploy/cluster/deploy.py up --build
python3 deploy/cluster/deploy.py check
```

替换示例域名和地址，详细端口、更新方式和客户端接入见 [Docker 部署](deploy/cluster/README.md)。

只有公网 IP 时，可使用 Caddy 测试 CA 提供 HTTPS/WSS，并复用已加载的后端镜像：

```sh
python3 deploy/cluster/deploy.py init --domain '' --public-ip 203.0.113.10 --tls-mode internal
python3 deploy/cluster/deploy.py up --single-sfu --recreate
```

客户端需导入 Caddy 根证书，导出和信任步骤见上述部署说明。
反向代理提供后端 API 和信令入口，不包含测试网页；媒体直接通过 SFU 的 UDP 端口传输。

单进程入口提供账号 API 和本地服务；会议创建、成员管理、节点分配和入房 JWT 签发由 `PacketiaControl` 提供。
独立 `PacketiaSfu` 当前专注房间和媒体转发，本地录制、AI、混流、转码组件尚未接入该入口。
接口和权限说明见[会议控制与节点调度](docs/reference.md#会议控制与节点调度)。
登录、建房、入会许可的额外业务限制集中在 `server/api/BusinessAccessPolicy.cpp`，
原有账号凭证、房主和房间成员权限检查继续由各自服务执行。

浏览器示例位于 [examples/webrtc-room](examples/webrtc-room)，启用 WebSocket 和 libSRTP 时可构建
`PacketiaRoomDemo`。选择 Participant 后可同时发布摄像头、麦克风并接收其他参与者，
发布和订阅可分别停止、重建；推流参数、实时质量曲线、JSON 导出及算法测试入口见
[传输实验室 README](examples/webrtc-room/README.md)。本地房间的构建和运行步骤见[示例启动说明](examples/webrtc-room/README.md#启动)。

## SIP 设备注册

单进程 `Packetia` 通过 `server.listen_ip` 和 `server.sip_port` 监听 SIP TCP 连接。`SipSession` 按 `Content-Length` 拆包，兼容 `v`、`f`、`t`、`i`、`m`、`l`、`c` 等短头字段。注册请求经非 INVITE 服务端事务和 Virtual Dialog 交给 `SipRegistrar`。 [服务入口](server/ServerApp.cpp) · [报文解析](protocol/sip/SipSession.cpp) · [注册器](server/SipRegistrar.cpp)

### 配置注册设备

在 `packetia.json` 根对象加入 `sip_registration`。`users` 以设备 ID 为键，值为 `MD5(设备ID:realm:密码)` 的 32 位小写十六进制 HA1。以下值供本机测试使用，设备密码为 `example-password`。 [配置解析](config/AppConfig.cpp)

```json
{
  "sip_registration": {
    "realm": "packetia-sip",
    "default_expires_seconds": 3600,
    "users": {
      "34020000001320000001": "5a94a809f02294ed5236424477917d43"
    }
  }
}
```

```sh
printf '%s' '34020000001320000001:packetia-sip:example-password' | openssl dgst -md5 -r
./build/dev/Packetia --config packetia.json --check-config
```

已配置的设备首次发送 `REGISTER` 时收到带 `WWW-Authenticate` 的 `401`。随后用新的 `Via branch`、递增的 `CSeq` 和 `Authorization` 重发，校验通过后收到 `200 OK` 和当前 `Contact`。Digest 校验与 RTSP 共用同一实现。 [Digest 校验](service/Auth/DigestVerifier.cpp)

每个设备保留一个内存绑定。省略 `Contact` 可查询，提交 Contact 可登记或续期，`expires=0` 可注销对应 Contact，`Contact: *` 配合 `Expires: 0` 可清除绑定。有效期依次取 Contact 的 `expires` 参数、`Expires` 请求头和配置默认值。过期绑定在该设备下次通过鉴权的请求中清理。TCP 断开会释放连接上的事务和 Dialog，已经登记的绑定按自己的有效期保留。 [绑定管理](server/SipRegistrar.cpp)

### 事务状态与日志

每条 TCP 连接维护一张 Call 表，按 `Call-ID` 查找 Call，再根据对端 `From-tag` 和双方 URI 找到信令会话。`REGISTER`、`MESSAGE` 使用 Virtual Dialog，入站 `INVITE` 使用 Invite Dialog。Dialog 记录关联的事务 ID，最后一笔事务释放时逐层清理空的 Dialog、信令会话和 Call。 [状态结构](protocol/sip/SipProtocolState.h) · [生命周期](protocol/sip/SipProtocolState.cpp)

`REGISTER` 和 `MESSAGE` 的服务端事务复用 `utils::StateController`，按 `Idle → Trying → Completed → Terminated` 推进。首次请求在 `Trying` 调用应用，收到最终响应后进入 `Completed`，保留响应 500 ms。重复报文命中 `Completed` 时重发原响应。响应保留时间到期或 TCP 断开时终止事务。正常注册中的 `401` 和 `200 OK` 分属两笔事务。 [状态机](utils/StateController.h) · [事务处理](protocol/sip/SipNonInviteServer.cpp)

```sh
PACKETIA_LOG_MODE=console PACKETIA_LOG_FORMAT=json PACKETIA_LOG_LEVEL=debug \
  ./build/dev/Packetia --config packetia.json
```

筛选日志事件 `sip_transaction_state`。用 `call_id` 和 `cseq` 关联报文，用 `transaction_id` 跟踪单笔事务。`fsm_event`、`state_before` 和 `state_after` 记录触发事件和迁移前后的状态。 [状态日志](protocol/sip/SipNonInviteServer.cpp)

## 发送侧控制与恢复

一个下行连接共享发送侧带宽预算，分配器再决定该连接上各条订阅是否允许转发：

```text
接收端 RTCP/TWCC 反馈 + 本地发送历史
    → PacketGroupObserver：包分组、时延差 → 引入的 WebRTC TrendlineEstimator
    → TransportBweController / RemoteBitrateController：链路目标码率
    → SendSideController：网络状态与发送预算
    ├─ DownlinkBandwidthAllocator：准备 → 试分配 → 提交
    │    → DownlinkTrackManager：暂停 / 等待关键帧 / 转发
    │    → ConsumerTransport：检查订阅权限及排队包有效性
    └─ PacedSendQueue：按发送速率释放 RTP → UDP 发送队列 → socket
```

分配器借鉴 LiveKit 的阶段划分，音频优先预留，视频按优先级分配。
单层视频按整流准入处理；Simulcast 视频按 SDP 中从低到高的 RID 顺序和各层近期实测码率，
选择预算内可转发的层。提交时先扣除尚在暂停等待期内的发送占用，再恢复其他轨道或提交升层。
默认使用目标带宽的 85%，暂停等待 300 ms，恢复等待 1000 ms，并要求 20% 恢复余量。
过期或无效的预算保留已有视频允许状态；恢复余量不会计入实际请求带宽。
源码对照、带宽变化量和具体算例见[下行分配阅读指南](docs/downlink-allocation-livekit.md)。

未指定 RID 的 Simulcast 订阅自动选层，显式指定 RID 的订阅固定该编码源。
切层时保持下行 SSRC，重建 RTP 序号和时间戳映射，清理重传及恢复缓存，并等待新层完整关键帧。
每条订阅用共享的 `media_queue->generation` 标记切层代次，跨 Worker 任务携带投递时的代次，
发送有效性回调继续传递到 Pacer 和 UDP 队列。旧代次包在处理或发送前丢弃，
即使切回同一 RID 也不会重新放行；音频和其他订阅不受该视频切层影响。
切层时按订阅身份和代次立即移除 Pacer 中旧视频包并释放容量；已经进入 UDP 队列的旧包在发送前检查并丢弃。
已经入队并分配序号的包被丢弃后，仍可能留下下行 RTP 序号空洞。
[选层与代次校验](media/endpoint/DownlinkTrackManager.cpp) · [跨 Worker 投递](media/endpoint/SfuEndpoint.cpp)

仍在低层转发的自动选层订阅也可申请升层探测。候选必须有近期测得码率的更高层，且当前预算不足、连接上限允许；
预算已经足够时由分配器完成稳定等待。升层预算使用高层替换低层占用，探测期间低层和音频继续转发。
固定 RID、最高层、未知或失活编码层不触发升层探测；切层、媒体代次变化、等待关键帧或关闭策略时中止旧探测。
恢复与升层共用现有拥塞判断、冷却、探测时长和总码率限制，日志用 `purpose=resume/upgrade`、`from_layer`、`to_layer` 区分。

趋势检测已引入固定版本的 WebRTC `TrendlineEstimator`，保留原始源码、许可证与适配版本，
并通过测试对照默认配置的逐步输出。包分组、接收速率估计和码率控制仍使用本项目实现。
源码位置、裁剪差异和断点阅读顺序见[WebRTC 趋势检测学习指南](docs/webrtc-trendline.md)。

房间订阅已接通下行 TWCC 协商：独立声明头扩展和 `transport-cc` 反馈能力，与订阅浏览器的 Offer 取交集，
再将 Answer 中的扩展 ID 配给 `RtpSenderTrack`。只有两项能力同时协商成功才启用编号，
同一下行连接共享序号分配器；未协商成功时保留 RR 回退。该实现不要求发布端支持 TWCC。

上行发布也声明音频、视频的 TWCC 扩展与 `transport-cc` 反馈能力，Answer 保留 Offer 的扩展 ID 并使用 `recvonly` 方向；
仅在双方协商出扩展和反馈时保留 `transport-cc`，对未提供 TWCC 的客户端保持兼容。
当前仅完成上行 SDP 协商，接收 Transport 的到达记录、反馈定时生成与 RTCP 回传尚未接通，不能据此认为上行拥塞控制已经工作。

暂停视频的恢复探测已接通：计划 → RTP Padding → WebRTC Pacer 临时提速 → 发送完成历史 → TWCC 簇评估 → 更新共享预算。
成功后仍经过分配器等待和关键帧恢复；丢包或拥塞撤销提速，反馈不足则超时退避。
预算参数、测量口径、源码入口和测试见[下行带宽探测闭环](docs/bandwidth-probing.md)。

`PacedSendQueue::GetStats()` 提供以下本地诊断值：

| 字段 | 口径 |
| --- | --- |
| `queued_bytes` / `queued_packets` | 容量占用，包含已出队但尚未返回的消费回调 |
| `oldest_wait_ms` | 当前队列中最老包的等待时长，包含控制包 |
| `rejected_packets` | 因无效输入、队列容量或内存分配失败而拒绝的累计包数 |
| `queued_rtp_bytes` | 仍在音频、媒体和探测队列中等待的 RTP 字节数，不含控制包及已出队包 |
| `pacing_bitrate_bps` | 当前配置的 pacing 速率，单位 bit/s |
| `estimated_drain_ms` | `ceil(queued_rtp_bytes × 8000 / pacing_bitrate_bps)`；空队列为 0，有积压且速率为 0 时无值 |

预计排空时间假设没有新包入队、速率不变，不包含 pacing 债务和 socket 队列，不能作为端到端时延。
Pacer 之后的 `UdpSendQueue` 同样有容量限制，默认最多 4096 包、4 MiB，入队满 100 ms 的包在出队时丢弃。
有效性检查、发送和完成回调异常会被隔离；Socket 背压时丢弃当前包并继续，不阻塞网络线程或无限重试。
`GetStats()` 提供本地队列统计，HTTP 指标中的 `send.udp.dropped_packets_total` 提供按原因分类的丢弃计数，
具体口径见[网络发送与队列说明](docs/reference.md#网络层边界与线程约定)。
`PacedSendQueue` 的统计已接入可选的服务端 QoS 诊断日志，记录反馈、控制决策、分配和队列状态；
开启方式、字段口径与复测步骤见[媒体质量诊断日志](docs/media-quality-diagnostics.md)。
浏览器面板仍使用自身 `getStats()`；逐连接的 BWE、Pacer 与探测诊断尚未通过 HTTP 接口提供。

视频暂停期间，订阅端缓存最新的完整 IDR 和紧随其后的连续 RTP 包。缓存上限为 500 ms、64 KiB 和 256 包。
分配器放行后，视频进入 `WaitingKeyFrame`。命中有效缓存时在同一次 Tick 将关键帧交给 Pacer。缓存过期、断档或路径切换时，回退到 PLI 请求上游关键帧。
当前 `Tick()` 将下一次 PLI 重试设为一秒后；实际发出还受 Tick 调用时机和请求限流影响。
[关键帧重试策略](media/quality/KeyFrameRetryPolicy.h) 提供独立计算函数
`ComputeKeyFrameRetryIntervalMs(publisher_rtt_ms)`：有效发布端 RTT 按两倍计算，
限制在 200–1000 ms 并向上取整；未知、非有限值或非正数回退为 1000 ms。
例如 RTT 为 150 ms 时返回 300 ms，30 ms 时返回 200 ms。
`SfuEndpoint::OnTrackPli()` 已使用发布端反馈快照中的 RTT 计算限流间隔，
并通过同一发布轨道共享的 `KeyFrameRequestLimiter` 合并多个订阅者的请求。
`DownlinkTrackManager::Tick()` 的重试调度仍固定为一秒，限流间隔变短不会自动提高它的触发频率。
SVC 选层、RTT 驱动的完整重试调度和多协议适配仍待后续实现。

## 日志

日志线程从有界队列批量写出，支持文本/单行 JSON、级别过滤及文件轮转。
集群入口记录服务名和 SFU 节点 ID；QoS 事件提供房间、成员、会话与订阅关联，通用请求上下文尚未统一接入。

```sh
PACKETIA_LOG_MODE=console PACKETIA_LOG_FORMAT=json PACKETIA_LOG_LEVEL=info \
  python3 scripts/run_cluster_local.py --build-dir build/dev --nodes 2
```

原生程序默认使用 `both`（控制台和文件）、`text`、`info`；本地集群启动器固定使用控制台输出并保存各进程日志。
文本日志用单行展示时间、级别、服务名、源码位置和事件，事件字段使用 `key=value`。JSON 日志在 `data` 中保留类型化字段，并提供进程和线程标识。
Docker Compose 默认使用控制台 JSON 日志，交给 Docker 保存和轮转。
`PACKETIA_LOG_MODE` 决定写入控制台（`console`）、应用文件（`file`）还是两者（`both`）；
应用文件默认为进程工作目录下的 `app.log`，可用 `PACKETIA_LOG_FILE` 指定路径。
Docker 的 `json-file` 驱动保存控制台输出，与应用自身文件输出是两种机制。
配置默认值见 [LoggerConfig.h](log/LoggerConfig.h)，结构化字段、队列和轮转实现见 [logger.h](log/logger.h)。

HTTP 适配器复用该日志器，记录启动/停止、关键运行失败和请求终态。
请求字段包括方法、路径、状态码、耗时和正文字节数；异步响应、重复回调和长连接不会重复记录同一次请求。
普通请求使用 INFO，5xx 和传输故障使用 ERROR，成功的 `/healthz`、`/readyz` 使用 DEBUG。
查询参数、正文、Authorization 和 Cookie 不写入日志；尚未写出完整响应头的中止请求状态码为 `null`。
详细事件、查看和导出命令见 [Docker 日志说明](deploy/cluster/README.md#http-核心日志)。

房间日志记录 Control 建房和入房分配，以及 SFU 成员进退房、重连、媒体会话和轨道变更。
在 JSON 日志里可以用 `room_id` 和 `assignment_id` 关联 Control 与 SFU，再用 `participant_id`、`connection_id` 或 `session_id` 跟踪具体会话。
排查信令时，可用以下字段关联同一次请求的日志。

| 协议 | 关联字段 | 日志事件 |
| --- | --- | --- |
| RTSP | `fd`、`cseq` | `rtsp_auth_rejected` 给出鉴权原因，`rtsp_setup_rejected` 给出 SETUP 失败阶段，`rtsp_transport_bound` 给出轨道和 RTP/RTCP 传输参数。 |
| SIP | `call_id`、`cseq`、`transaction_id` | `sip_transaction_state` 在 DEBUG 下记录非 INVITE 服务端事务的事件和状态变化。 |
| WebSocket | `connection_id`、`generation`、`request_sequence` | `room_signal_request_processed` 记录信令队列、等待房间线程和处理耗时。用同一序号查 `signaling_response_queued`，确认响应进入了 WebSocket 发送队列。 |
| HTTP | `listen_port`、`request_id` | `http_api_dispatch_rejected` 记录业务队列拒绝，`http_api_route_rejected` 记录路由或请求校验失败。对照 `http_api_request_processed` 的队列和处理耗时，以及 `http_request_completed` 的总耗时。 |

设置 `PACKETIA_LOG_LEVEL=debug` 可查看成功请求在各阶段的记录。鉴权、路由、队列或传输失败在 INFO 或 ERROR 可见。

Docker 部署设置 `PACKETIA_HOST_LOG_DIR=/var/log/packetia` 后，Control、SFU A 和 SFU B 分别挂载宿主机的 `control/`、`sfu-a/` 和 `sfu-b/` 子目录，容器内统一使用 `/var/log/packetia`。每次启动创建一个以 UTC 时间戳命名的 `.log` 文件。服务就绪时写入 `process_ready`，建房和轨道日志在相应操作发生时写入。[挂载配置](deploy/cluster/compose.logs.yaml) · [部署步骤](deploy/cluster/README.md#日志格式文件输出与导出)

通过 `PACKETIA_QOS_LOG=1` 开启媒体诊断，配合 JSON 与 INFO 输出，记录下行连接约每秒一次的反馈、
目标码率、实际发送完成速率与队列快照，以及轨道和探测状态事件。未知指标输出 `null`。
浏览器示例默认开启，原生与集群入口默认关闭；示例目录中运行 `npm run qos:summary` 可汇总日志。
字段口径和与浏览器报告的关联方法见[媒体质量诊断日志](docs/media-quality-diagnostics.md)。

H.264 下行发送在 RTP 包上保留帧边界，`SendSideController` 用发送历史和 TWCC 回执匹配完整帧。对至少含两个 RTP 包且全部收到回执的帧，样本按 `frame_size_bytes × 8,000,000 / frame_duration_us` 计算，单位为 bit/s。`frame_duration_us` 是最后一个包的到达时间减去第一个包的发送时间，再扣除近期观测到的最小时延。`qos_sample` 同时记录计算所用的时间和字节数，供弱网实验核对。目前该样本用于诊断，拥塞控制仍走现有反馈链路。[采样实现](media/quality/SendSideController.cpp) · [日志字段](media/quality/QosTrace.cpp)

开启 `PACKETIA_QOS_LOG=1` 后，`qos_video_recovery_frame` 记录 H.264 恢复关键帧首包发出后 1 秒内开始发送、且收齐 TWCC 回执的帧。`keyframe` 标出本次恢复的关键帧，`size_bytes` 和 `packets` 记录帧大小与包数。`send_span_us` 和 `receive_span_us` 分别是帧内首尾包的发送和到达跨度。按同一进程内的 `transport_id`、`path_epoch`、`sender_ssrc` 和单调时间，可对齐帧样本与 `qos_track_state`、`qos_control_state`。[逐帧日志实现](media/quality/QosTrace.cpp) · [弱网复跑步骤](examples/webrtc-room/README.md#下行弱网实验)

## 近期改动与验证

### 2026-12-24 切层队列清理与升层探测

- 为视频排队包附加订阅身份和媒体代次，切层时定向释放 Pacer 旧包容量，入队锁内拒绝迟到的旧代次包；保留最终 UDP 发送前校验。补充满队列、零速率、并发入队和发送中清理测试。[发送队列](media/transport/PacedSendQueue.cpp)
- 探测候选扩展到仍在低层转发的订阅；预算计算扣除被替换的低层，避免重复记账。恢复与升层分开校验执行状态，旧探测 Padding 随媒体代次及状态失效，同优先级时优先恢复暂停的视频。[探测调度](media/endpoint/DownlinkTrackManager.cpp)
- QoS 增加 `qos_layer_demand`，记录分配器使用的各层码率快照；探测事件记录用途和起止层。新增测试覆盖候选过滤、预算、冷却/拥塞决定和执行中止。[选层与探测测试](protocol/Rtsp/Test/test_downlink_bandwidth.cpp)

本机 Chrome 使用相同的两层 H.264 和下行 120→700 kbps 档位复测通过。修改前，延长的 700 kbps 对照阶段在 18.46 秒选中高清；修改后在 0.37 秒启动升层探测、2.16 秒首次选中高清，浏览器约 3 秒观察到高清。本轮有一次短暂回到低层，约 6 秒后稳定高清；120 kbps 阶段出现一次视频暂停。全程下行 SSRC 不变，50 个音频采样窗口均有收包进展。这是本机单轮观察，不代表公网稳定性或持续 30 fps。

`media_pacer`、`test_datagram_transport`、`test_weak_network_manual`、`test_rtp_input` 四组共 426 个 C++ 用例通过。

### 2026-12-23 SDP 协商拆分、Simulcast 选层与旧包失效

- 将 SDP 会话校验、单媒体协商与协商状态管理拆分到独立实现。每条 m-line 通过 `MediaProcess` 依次处理编码和 RTP 扩展，保留 Offer 的 PT、扩展 ID 及合法方向；Answer 校验失败时保留原状态供重试。补充 SDP 模型、编解码器及协商接口注释。[媒体处理链](src/sdp/MediaProcessUnit.h) · [会话协商](src/sdp/SdpSessionNegotiation.cpp) · [媒体协商](src/sdp/SdpMediaNegotiation.cpp)
- 支持发布端 RID/Simulcast 协商及按 SSRC 绑定编码层。兼容的重新协商保留各层身份和码率估计，发布轨道更新先准备与校验，再集中提交。TWCC 反馈能力要求同时协商出对应扩展。[协商校验](src/sdp/SdpMediaNegotiation.cpp) · [发布轨道更新](media/endpoint/SfuEndpointTracks.cpp)
- 下行分配器根据共享预算、轨道优先级和各层近期实测码率自动选层，沿用音频优先、升降层等待和恢复余量。切层保留下行 SSRC，从新层完整关键帧恢复，并重新衔接源 RTP 序号与时间戳。[带宽分配](media/quality/DownlinkBandwidthAllocator.cpp) · [发送映射](protocol/Rtsp/Rtp/RtpForwardingState.h)
- 订阅增加 `media_generation`，覆盖 Worker 投递和发送队列校验。旧媒体包及重传包在切层后永久失效，避免新层恢复或切回原 RID 后旧包再次发出。当前仍在出队时丢弃，定向释放旧包容量和消除已分配 RTP 序号空洞尚未实现。[失效检查](media/endpoint/DownlinkTrackManager.cpp) · [回归测试](protocol/Rtsp/Test/test_downlink_bandwidth.cpp)
- 浏览器弱网脚本增加 `PACKETIA_SIMULCAST=1`，发布 q/f 两层 H.264，并检查限速降分辨率、恢复升分辨率和下行 SSRC 稳定；QoS 分配与状态事件增加 `selected_rid`。本次未运行真实 Chrome Simulcast 弱网实验。[运行步骤](examples/webrtc-room/README.md#下行弱网实验)

本机相关 8 项 CTest 全部通过，弱网脚本使用 Node.js 24 完成语法检查。复测入口：

```bash
cmake --build build --target test_sdp_parser test_sdp_codec test_sdp_negotiator \
  test_sdp_media_process test_rtp_input test_weak_network_manual \
  test_media_pacer test_datagram_transport -j 6
ctest --test-dir build --output-on-failure \
  -R '^(test_sdp_parser|test_sdp_codec|test_sdp_negotiator|test_sdp_media_process|test_rtp_input|test_weak_network_manual|media_pacer|test_datagram_transport)$'
node --check examples/webrtc-room/check-weak-network.mjs
```

### 2026-12-17 下行恢复续探与逐帧诊断

- 首轮续探在前一轮成功且视频仍未达标时，可以按恢复门槛加余量制定计划，同时受连接码率和探测配置上限约束。`qos_probe_started` 记录恢复所需预算、活跃媒体码率与当前目标码率。[探测计划](media/quality/ProbeController.cpp) · [探测日志](media/endpoint/DownlinkTrackManager.cpp)
- 本机 Chrome 两轮复测将 SFU 到订阅端的下行从 120 kbps 提升到 700 kbps。计时从升档开始，浏览器约每秒采样一次。两轮在 700 kbps 阶段的每个采样窗口都收到新音频 RTP 包。

| 指标 | 第 1 轮 | 第 2 轮 |
| --- | ---: | ---: |
| SFU 恢复视频转发 | 0.94 秒 | 11.03 秒 |
| 浏览器首次检测到新帧 | 2.01 秒 | 12.01 秒 |
| 恢复窗口内记录的完整帧 | 15 | 16 |
| 恢复后再次暂停 | 0 次 | 0 次 |

第二轮在升档前启动的探测以 `feedback_loss` 结束，升档后约 10.08 秒才启动下一次探测。两轮恢复关键帧的发送跨度均约为 33 ms，到达跨度分别约为 49 ms 和 50 ms。弱网套件 203 个用例全部通过，覆盖续探达标、续探轮数上限，以及一份 TWCC 回执确认多帧时逐帧保留样本。[回归入口](examples/webrtc-room/README.md#下行弱网实验)

### 2026-12-15 房间录制、关键帧缓存与 Opus FEC 协商

- 单进程 `Packetia` 接入房间录制。房间管理员通过 WebSocket 选择同房间的发布者，停止时等待文件封装完成并返回相对路径。房间清空时收尾。分段元数据并入 `RecordingTypes.h`，写入状态收拢到 `Mp4Recorder`，`RecordingOptions` 补齐字段注释。[录制配置与信令](#录制与会议合成) · [房间录制任务](service/RecordService/RoomRecordingManager.cpp)
- 下行增加探测辅助快速放行。近期 TWCC 探测容量和当前预算都达到恢复门槛时，稳定等待 300 ms 后放行。视频暂停期间缓存完整关键帧及后续连续包，放行时优先使用缓存。日志通过 `allocation_allowed_after_probe` 和 `cached_keyframe` 标记两个阶段。[带宽分配](media/quality/DownlinkBandwidthAllocator.cpp) · [关键帧缓存](protocol/Rtsp/Rtp/VideoResumeBuffer.cpp)
- 首次后续探测可参考 `ProbeContext::pre_drop_bitrate_bps` 提高计划上限。当前字段默认值为 0，运行时采样仍待接入。`GetProbeDecision()` 按字段构造上下文，最终计划使用 `ceiling` 约束总发送码率。[探测计划](media/quality/ProbeController.cpp) · [上下文构造](media/quality/GoogCcNetworkController.cpp)
- 发布端 SDP 协商支持 Opus `useinbandfec`。生成下行订阅能力时清除发布侧的 FEC 接收偏好，下行根据自己的 Offer 和 Answer 协商。[信令处理](server/signaling/RoomSignalHandler.cpp) · [SDP 参数](src/sdp/SdpCodec.cpp)

本机 Chrome 通过房间信令录出 2.535 秒的 H.264 视频，FFmpeg 完整解码通过。弱网对照中，下行从 120 kbps 回到 700 kbps 后，开启缓存的一轮在放行后 90 ms 出图，关闭缓存的一轮在放行后 98 ms 出图。两轮恢复后均未再次暂停。公网同档位回升后 18 秒内未出图，解除限速后 4.015 秒恢复。公网样本缺少 SFU 侧 QoS 日志，停顿阶段待确认。[弱网复跑步骤](examples/webrtc-room/README.md#下行弱网实验)

主工程 79 项 CTest 与独立录制套件 8 项测试全部通过。

### 2026-12-14 下行弱网恢复与丢包诊断

- 下行探测按连接独立结算。普通探测从 200 ms 起步，成功后将下一轮时长乘以 1.5，最高 500 ms。拥塞或反馈超时后，时长回到初始值，探测间隔按 1.5 倍退避。冷却期内可根据回暖信号提前发一次 250 ms 小探测，失败时清理本轮状态并沿用原冷却截止时间。少量 TWCC 报缺等待 100 ms 补报，集中丢包和持续排队可提前中止探测。[探测控制器](media/quality/ProbeController.cpp)
- 上一轮 TWCC 结算成功、实测带宽持续上升且视频仍缺恢复预算时，允许在结算后等待 100 ms 与一个 RTT 中的较大值再发下一轮，最多快速续探三轮。QoS 日志用 `recovery_check` 和 `recovery_followup` 标识提前小探测和快速续探。[探测日志](media/endpoint/DownlinkTrackManager.cpp)
- `qos_sample` 增加约 1 秒采样区间内的媒体收包数、确认丢包数和 `media_loss_rate_window`。丢包率按窗口内确认丢包数除以已确认的媒体包总数计算。原有 `loss_rate` 继续记录控制器最近一次采用的丢包率。[日志字段与统计口径](examples/webrtc-room/README.md#下行弱网实验)
- 为 `GoogCcNetworkController` 和 `DownlinkTrackManager` 补充 Doxygen 注释，记录反馈处理、探测生命周期、轨道分配和关键帧恢复等接口的职责。[GCC 控制器](media/quality/GoogCcNetworkController.h) · [下行轨道管理](media/endpoint/DownlinkTrackManager.h)

本机 Chrome 回放中，SFU 到订阅端的下行从 120 kbps 回升到 700 kbps。以升速至浏览器渲染首帧计，改动前为 6.991 秒，快速续探启用后的两轮分别为 2.982 秒和 3.020 秒。加入丢包诊断后的复跑为 2.609 秒。三轮恢复后均未再次暂停。丢包诊断复跑的一个 1.016 秒窗口内确认收到 47 个媒体包、丢失 19 个，窗口丢包率为 28.8%，同期控制器的 `loss_rate` 为 0。[复跑步骤](examples/webrtc-room/README.md#下行弱网实验)

本机 `media_pacer` 和 `test_weak_network_manual` 两组 CTest 通过。

### 2026-12-11 SIP 设备注册与事务状态机

- TCP `REGISTER` 接入 Digest 鉴权、Contact 查询、续期、注销和过期处理。`REGISTER` 与 `MESSAGE` 共用非 INVITE 事务状态机。Call、信令会话、Dialog 和事务的归属按 Avatar 的分层组织。 [SIP 设备注册](#sip-设备注册)
- 本机 TCP 验证了 `401` 与鉴权后 `200 OK` 的事务分离、重复请求重发、超时和断线清理，并检查了 `MESSAGE`、`INVITE` 与 `ACK`。状态机、鉴权、服务配置和服务启动四组 CTest 通过。

### 2026-12-10 SDP 版本、下行反馈与文件录制

- 发布会话支持 SDP 版本校验和重试回放。入房与恢复后可以收到轨道快照。房主查询成员时使用带版本的游标分页。[信令与分页](#集群现状与演进方向)
- RTSP、WebSocket 与 HTTP 增加结构化事件，记录鉴权、路由、请求排队与处理耗时。[日志](#日志)
- 下行 TWCC 对首次报告缺失的普通媒体包保留 100 ms 补报窗口，修正结果归入原报告，窗口结算后将收包与丢包计数交给带宽控制器。探测包保留独立的补报处理。QoS 日志增加 H.264 帧级带宽样本。[发送侧控制器](media/quality/SendSideController.cpp)
- 编码帧路由迁入 `media/routing/`，公用帧类型迁入 `media/types/`。录制改为由 fMP4 文件和切片完成事件提供结果。[录制与会议合成](#录制与会议合成)

本机构建通过 `Packetia`、`PacketiaControl`、`PacketiaSfu` 和 `PacketiaAgentWorker`。选跑的 24 组主工程 CTest 与 8 项独立录制测试全部通过，包括 WebRTC、房间控制、信令、日志、合成框架及弱网回归。12 月 7 日记录的三个 TWCC 用例也已通过本次 `test_weak_network_manual` 回归。

### 2026-12-07 动态发布轨道、Agent 派发与集群日志

- WebRTC 客户端可发送 `type: "offer"`、现有发布 `session_id` 与新 SDP，在原发布会话里新增、停用或恢复轨道。SDP 提交后按 MID 同步 Endpoint、媒体注册表与房间发布表，保留仍有效的轨道索引和订阅。房间用 `tracks_changed` 推送新列表。订阅轨道集合通过新订阅会话更新。[发布重协商](server/signaling/RoomSignalHandler.cpp) · [媒体注册表](media/core/MediaStreamRegistry.cpp)
- Control 支持多个回环 gRPC Agent Worker。Worker 定期注册容量和续租，Control 按槽位占用比例派发。创建房间可传 `auto_start_agent`。Worker 退出后房主可以为原房间重试，Control 受理替代派发后清理旧会话，派发失败时保留旧错误。Worker 构建也覆盖纯信令模式。[Worker 配置](#多-worker-派发与建房自动启动) · [会话重试](service/AIService/control/VoiceAgentService.cpp)
- Control 与 SFU 增加结构化的房间、成员、重连、轨道及媒体会话日志。使用 `room_id` 和 `assignment_id` 可以关联入房分配与 SFU 成员记录。公网部署支持将进程日志映射到宿主机，按启动时间命名文件。[日志配置](#日志)
- 下行 `Tick()` 按传输索引遍历各自的订阅，取消订阅时清理对应分组。RTP 扇出把共享包放进 `WorkJob::payload`，让媒体 Worker 的字节预算计入实际载荷，并沿用上游延迟采样时间。TWCC 中同一份报告的普通媒体包共用缺包确认窗口，迟到回执归入首次报告缺包的窗口。完整的丢包报告对带宽估算的接入仍待补齐。[下行管理](media/endpoint/DownlinkTrackManager.cpp) · [RTP 扇出](media/endpoint/SfuEndpoint.cpp) · [TWCC 窗口](media/quality/SendSideController.cpp)
- SIP 已拆出异步来电事件和应答命令，支持 TCP 入站 `INVITE` 的重复请求、取消、失败响应 ACK 和超时。默认应用拒绝来电并返回 `501`。接听成功和 SIP ↔ WebRTC 媒体桥接属于后续开发。[SIP 应用接口](protocol/sip/SipApplication.h) · [入站事务](protocol/sip/SipSession.cpp)

本机 `Packetia`、`PacketiaControl`、`PacketiaSfu` 和 `PacketiaAgentWorker` 构建通过。选跑的 16 组 CTest 有 15 组通过，覆盖 WebRTC、信令、房间控制、Agent Worker、集群配置、日志与 RTP 输入。`test_weak_network_manual` 内部通过 189/192 项，以下 3 个 TWCC 用例仍失败。

- `SendSideTransportTest.ActualSendAndWireFeedbackShareOneControllerAcrossTracks`
- `SendSideTransportTest.SequenceWrapAndPartialFeedbackMatchExtendedHistory`
- `SendSideTransportDiagnostics.ReportsMatchedLostAndRepeatedTwccWithoutDoubleCounting`

### 2026-12-04 下行探测节奏、反馈维护与语音 Agent

- `DownlinkTrackManager` 拆分了探测计划启动、Padding 投递和结束处理。媒体 Tick 按探测码率、已过时间和总字节上限计算入队额度。WebRTC Pacer 将 Padding 放入独立队列，最多 64 包、32 KiB，优先发送控制、音频和媒体包。探测间隔按每包 300 字节的预算折算，最小 1 ms。调度晚醒时从当前时间续发，避免把积压的探测包集中发出。[探测投递](media/endpoint/DownlinkTrackManager.cpp) · [Pacer 调度](media/transport/PacedSendQueue.cpp)
- 常规下行 Tick 通过 `ProcessIntervalAndGetBudget()` 合并控制器维护和带宽预算读取，每条连接在这两步的加锁次数从两次减到一次。反馈超时仍在解锁后通知。超时回调可能取消订阅或切换路径，所以 Tick 在通知结束后重新读取当前连接预算。[发送侧控制器](media/quality/SendSideController.cpp)
- TWCC 首次报告普通媒体包缺失时，控制器保留该包的发送历史，等待 100 ms 确认。迟到的正向回执可撤销待确认记录，超时则清理历史并累计确认丢包数。确认后的丢包报告仍待接入带宽估算。[TWCC 反馈与确认逻辑](media/quality/SendSideController.cpp)
- 弱网报告按阶段记录首次解码时间、解码有进展的采样窗口数、恢复后的最长及末尾连续无新帧时长，以及服务端从转发切到暂停的次数。媒体延迟采样沿发送链路记录订阅 Worker 排队、音频 Pacer 排队、视频 Pacer 排队和 UDP 排队。仓库移除旧的运行产物 `app.log`。[弱网报告口径](examples/webrtc-room/README.md#下行弱网实验) · [延迟采样](utils/MediaLatency.cpp)
- 独立 Agent Worker 新增 `SubmitTranscript` 并接入 `CustomerSupport.HandleCustomerMessage`。启用 ASR 时，Worker 选用 Control 签发的订阅凭证，订阅唯一符合条件的 Opus 音轨，解码为 16 kHz 单声道 Float32 PCM，通过 WebSocket 送给 sherpa-onnx。最终转写按会话和轮次调用文本客服。[提交客服文本](#提交客服文本) · [从房间音轨触发客服](#从房间音轨触发客服)

本机通过 23 项 JavaScript 测试，以及 `test_rtp_input`、`media_pacer` 和 3 组媒体延迟测试。`test_weak_network_manual` 通过 186 项，3 个 TWCC 丢包及诊断断言失败。保留当前 TWCC 改动并使用合并加锁前的代码，得到相同失败结果。本轮未测量实际锁等待时间，也未复跑浏览器弱网实验。

启用 gRPC、libdatachannel 和 libopus 后，`PacketiaControl`、`PacketiaSfu` 和 `PacketiaAgentWorker` 构建通过，`VoiceAgentUnitTest`、`MeetingControlIntegrationTest` 和 `AgentWorkerRpcIntegrationTest` 通过。本轮未连接真实 sherpa-onnx 模型复测完整语音链路。

### 2026-12-02 下行弱网实验与探测反馈修正

- 传输实验室新增 `npm run check:weak-network`。双 Chrome 通过本机 SFU 收发音视频，只在订阅端的下行
  UDP 注入容量变化，依次执行不限速、120 kbps、700 kbps、解除限速。产物记录解码、音频收包、TWCC、
  探测结果和视频轨道状态。音频模式另测 20 ms 和 40 ms 周期性批量到包及 Chrome 抖动缓冲。
- 探测簇按扩展 TWCC 序号累计证据，样本较少时等待更多反馈，明显丢包或持续排队仍可提前中止探测。
  发送历史保留首次报告丢失的探测包，去重后续丢失报告，并把迟到的正向回执用于修正探测簇。
  常规 BWE 的样本和时间戳由首次反馈更新。QoS 日志记录探测判定原因、证据和迟到回执修正数。
- 本机浏览器复测修正了 9 个探测回执。120 kbps 阶段视频暂停，12 个采样窗口均收到音频 RTP。
  升到 700 kbps 后，一轮探测成功并估得约 240 kbps，18 秒内未恢复视频。音频模式的一次对照中，
  设置 20 ms 缓冲目标提示后，两种批量到包条件的实测等待均未下降，继续采用 Chrome 默认值。
  本机验证通过 23 项 JS 测试、4 组媒体 CTest 和浏览器弱网实验。

[复跑命令、日志字段及测量口径](examples/webrtc-room/README.md#下行弱网实验)

### 2026-11-26：独立 Agent Worker 与优先级桶队列

- `PacketiaControl` 可通过 gRPC 将语音 Agent 会话派发给同机运行的 `PacketiaAgentWorker`。
  Worker 通过 WebSocket 加入或退出 SFU，并回传入会结果。部署参数见[独立 Agent Worker](#独立-agent-worker)。
- `VoiceAgentService` 使用专属线程管理会话状态。派发与回调流程见[会话执行模型](#会话执行模型)。
- [`BoundedPriorityQueue`](utils/BoundedPriorityQueue.h) 的普通桶和高优先级桶各有独立容量。
  `TryPush()` 在目标桶满时返回 `false`。`TryPop()` 优先取高优先级桶，同一桶内按 FIFO 取出。
  队列由调用方负责同步，可作为独立工具使用。当前 `AgentExecutor` 使用单个 FIFO。

```cpp
#include "BoundedPriorityQueue.h"

utils::BoundedPriorityQueue<int> queue(2, 1);
using Priority = decltype(queue)::Priority;
queue.TryPush(Priority::Normal, 1);
queue.TryPush(Priority::Normal, 2);
queue.TryPush(Priority::High, 3);
```

此时普通桶已满，高优先级任务 `3` 仍能入队。连续调用 `TryPop()` 会依次得到 `3`、`1`、`2`，随后得到 `std::nullopt`。

本机 macOS 验证通过 `GrpcSmokeTest`、`VoiceAgentUnitTest`、`MeetingControlIntegrationTest`、
`AgentWorkerRpcIntegrationTest` 和 `UtilityHelpersUnitTest`，覆盖信令入退会、SFU 移除、Worker 停机与桶队列行为。

### 2026-11-26：可选 gRPC C++ 构建

- 新增 `PACKETIA_WITH_GRPC`，默认关闭；启用后可从 `third/grpc` 编译，或通过
  `PACKETIA_GRPC_PROVIDER=package` 使用已安装的 gRPC 和 Protobuf。
- `third/grpc` 保存 gRPC v1.85.0 和 7 个必要依赖的固定版本源码快照，保留上游许可证；
  来源及提交号见 `third/grpc/PACKETIA_SOURCES.json`，普通 clone 即可获得源码模式的依赖。
- Agent 服务链接统一的 `packetia_grpc` 目标。源码构建复用项目 OpenSSL，检查必要依赖文件，
  关闭上游测试及其他语言插件，保留 Packetia 自身测试。
- 本机 macOS ARM64 验证：源码方式的 `PacketiaControl` 构建、`GrpcSmokeTest`、`VoiceAgentUnitTest` 通过；
  安装包方式的 `GrpcSmokeTest` 通过；关闭 gRPC 后的 Control 构建和 Agent 测试通过。
  缺失源码、无效安装前缀和错误 provider 均按预期报错。
- Linux 使用同一套原生构建配置。该次构建验证在 macOS 上执行。

### 2026-11-26：弱网观测与 TURN 实验整理

- `OUTrendDetect` 的抖动补偿改成随时间指数衰减的峰值；乱序样本不回退参考时钟，
  长时间采样间隔重建观测基线，连续过载需同时满足时间与不同到达时刻的样本数要求。
  新增乱序、时间戳回绕、间断采样、重置和过载确认测试；这些检查不代表公网弱网效果已经验证。
- TURN 增加双分配之间的中继测试，并保留 relay-only 浏览器验证脚本、可选 Linux Compose 和凭证模板。
  浏览器脚本覆盖双向音视频、数据通道和 ICE restart；需另行提供 TURN 服务或已有测试程序。
- 移除独立 TURN 程序入口与无有效模块映射的 libhv Git 引用；TURN 协议库仍保留。
  独立 TURN 程序、Docker 中的对应程序，以及 GCC 论文实验目录均改为源码存在时才构建。
- `scripts/run_gcc2016_experiment.py` 保留外部实验程序的轨迹汇总工具；本仓库当前不包含对应复现源码，需通过 `--binary` 指定已有程序。

本轮未接入 gRPC 依赖、未启动独立 Agent，相关语音业务仍停留在会话框架阶段。

本轮验证：本机 Debug 构建通过 `PacketiaControl`、`PacketiaSfu` 及相关测试目标；
`TurnUnitTest`、`VoiceAgentUnitTest`、`AccountApiFrameworkUnitTest`、`test_weak_network_manual` 四组 CTest 全部通过。
部署脚本测试通过 16 项、跳过 1 项；TURN 浏览器脚本语法、Python 脚本编译及 Compose 配置检查通过。
尚未执行真实浏览器 TURN 中继、Docker 镜像构建或公网弱网效果验证。

### 2026-11-25：业务接入、WebRTC 初始化整理与语音 Agent 框架

- `WebRtcService::Start()` 保留状态检查与失败回收，组件组装集中到 `InitializeComponents()`，
  再按网络、鉴权、房间 owner、管理通道和信令入口拆成独立函数。房间仍在各自执行器上启动，信令巡检保持 100 ms。
- `RoomController` 将路由注册与处理函数分开；`BusinessAccessPolicy` 提供登录、创建房间、入会许可三个扩展点。
  当前包含 `banned_user` 和 `restricted_user` 的练习规则，策略允许后仍须通过原有鉴权，不会直接生成登录或入会凭证。
- 发布端音频和视频补充 TWCC 扩展与 `transport-cc` 的 SDP 能力协商，覆盖缺失反馈、缺失扩展、
  不支持的扩展 ID 和错误方向；上行到达记录与反馈发送尚未实现。
- `server/api/AgentController` 统一处理 HTTP 入口；`service::ai::VoiceAgentService` 位于 `service/AIService`，
  由 `PacketiaControl` 的 `ServiceManager` 管理，先于会议模块停止。头文件前向声明 `MeetingModule`，完整定义在实现文件中包含。

Agent 接口沿用账号登录的 Bearer token，全部使用 POST 与 JSON 请求体；客户端不能指定任务所有者或权限：

| 路径 | 请求体 | 成功结果 |
| --- | --- | --- |
| `/api/v1/agent-sessions` | `{"room_id":"..."}` | 201，返回 `session_id`、`room_id`、`agent_id`、`state: starting` |
| `/api/v1/agent-sessions/get` | `{"session_id":"..."}` 或 `{"room_id":"..."}`，二选一 | 200，返回当前会话 ID 和状态，`running` 时附上 SFU 的 `participant_id`，`failed` 时附上错误码 |
| `/api/v1/agent-sessions/stop` | `{"session_id":"..."}` | 200，返回 `stopping` 并异步退会；已失败的会话直接删除 |

仅开放房间的房主可创建，只有创建者可查询或停止。每房间最多一个会话，默认总上限 128；
重复创建或超额返回 409，未知及其他账号的会话返回 404，登录失效返回 401，服务停止后返回 503。
Control 配置项 `voice_agent_enabled` 默认开启，设为 `false` 后创建接口返回 503 `agent_disabled`。
退会完成或收到 SFU 的 `removed` 通知后删除会话，再查询或停止返回 404。会话只保存在内存，服务关闭时清空。
接口目前只注册到 `PacketiaControl`，单进程 `Packetia` 未注册。

Control 先检查房主权限并分配 SFU，再为独立的机器人身份签发 60 秒的入会 JWT。凭证绑定房间、节点及房间分配代次，
普通凭证授予入会权限。派发给独立 Worker 时，Control 另附一份带订阅权限的凭证，供启用 ASR 的 Worker 选用。
Worker 的 WebSocket 客户端使用 `packetia` 子协议连接该 SFU 并发送 `join`。
收到匹配房间和机器人身份的 `joined` 后，会话转为 `running`。停止会话会发送 `leave`。

`VoiceAgentService` 通过 `Options::worker` 注入 `AgentWorker`，使用 `StartSession` 和 `StopSession` 启停任务。
这两个入口异步执行，Worker 通过事件报告入会、停止和失败。Worker 的 `Stop` 返回前需结束所有回调。
`packetia_agent_worker` 接收一个 `AgentRoomClient` 实现。外部 CMake 工程可通过 `add_subdirectory`
引入 `service/AIService/agent`，链接 `packetia_agent_worker` 后使用 `MakeLocalAgentWorker` 注入自己的房间客户端。

#### Worker 任务入口

Control 负责派发和记录任务状态。Worker 收到 SFU 的 `joined` 并校验房间、身份后，才会调用
[`AgentEntryPoint`](service/AIService/worker/WebSocketAgentRoomClient.h)。入口接收 `AgentJobContext` 和当前 WebSocket
事件循环的 `lws_context*`。任务上下文只包含会话、房间、Agent 及参会者 ID。入房令牌由信令层处理。

每个任务单独创建一个 [`AgentJobSession`](service/AIService/agent/AgentJobSession.h)。它通过
`Receive` 接收房间事件，通过 `NextRequest` 提交信令，通过 `Pump` 推进处理。回调在房间事件循环上执行，
耗时操作应异步提交。退房、断线和任务失败都会释放会话。未提供入口的 `MakeAgentRoomClient()` 只处理入退房。

独立 Worker 可通过 `MakeVoiceAgentRoomClient` 注册[语音会话](service/AIService/agent/VoiceAgentSession.cpp)。
每个会话独立管理音轨、ASR 流和转写轮次。语音依赖由 `packetia_agent_voice` 引入，Control 无需链接这部分实现。

#### 独立 Agent Worker

配置 CMake 时启用 `-DPACKETIA_WITH_GRPC=ON -DPACKETIA_WITH_LIBWEBSOCKETS=ON`，构建
`PacketiaAgentWorker` 和 `PacketiaControl`。为两个进程设置相同的 `PACKETIA_AGENT_RPC_TOKEN`
（可用 `openssl rand -hex 32` 生成），启动 `PacketiaAgentWorker 127.0.0.1:50051`，并在 Control JSON 中加入
`"voice_agent_worker_address": "127.0.0.1:50051"` 后启动 `PacketiaControl`。RPC 按同机部署，只允许 IPv4 回环地址。
省略 `voice_agent_worker_address` 时，Control 直接加载进程内 Worker。

Control 通过 gRPC 双向流 `RunSession` 派发任务，Worker 使用任务里的 JWT 连接 SFU 并回传 `participant_id`。
Control 结束流的发送方向后，Worker 发起退会并返回终止状态。SFU 移除了 Agent 时，Worker 也会结束流。
Worker 进程退出时，活动 RPC 会话进入 `failed`。房主可在同一房间重新调用创建接口。Control 成功派发替代任务后清理旧会话，派发失败时保留旧会话及错误原因。

#### Worker 生命周期、日志与测试

目录 `service/AIService/` 保留 Agent Worker、语音会话管理和房间接入。旧模型编排和媒体帧接入服务已移除，
旧的 `ai` 配置字段仍可读取以兼容已有配置。

独立 Worker 在房间客户端和 gRPC 监听启动后进入 `Ready`。收到 `SIGINT` 或 `SIGTERM` 后进入
`Draining`，先在本地停止接单，再向 Control 上报容量为零。已有会话最多等待 3 秒自然结束，
其中包括上报所用时间，到期后取消剩余 RPC，最后停止房间客户端。

Control 和 Worker 的结构化日志可用 `session_id` 关联派发、入房、离房和失败。Worker 也记录心跳状态变更、
退出和转写转发失败。日志不写入入房凭证、音频或转写正文。上线时建议为每个进程设置独立的日志文件。
例如为第一个 Worker 设置以下环境变量，并确保日志目录存在且服务账户可写。

```text
PACKETIA_LOG_MODE=file
PACKETIA_LOG_FORMAT=json
PACKETIA_LOG_LEVEL=info
PACKETIA_LOG_FILE=/var/log/packetia/agent-worker-1.log
```

Control 可写入 `/var/log/packetia/control.log`。`both` 会同时写文件和控制台。独立 Worker 如果运行在容器中，
需将文件所在目录挂载到宿主机。排障时下载当前和相邻的轮转文件，在两个进程的日志中搜索同一个 `session_id`。

构建对应测试目标后，使用 CTest 运行 Worker 生命周期与转写测试。

```sh
ctest --test-dir build -R '^(AgentWorkerLifecycleTest|AgentTranscriptIntegrationTest)$' --output-on-failure
```

`VoiceAgentUnitTest` 覆盖 Control 的会话管理。`AgentWorkerRpcIntegrationTest` 和
`AgentWorkerRegistryIntegrationTest` 通过 Python 启动 Control、SFU 和 Worker，
验证独立进程入退房以及多 Worker 注册、容量和租约。完整集群测试还需要 SRTP 支持。

#### 多 Worker 派发与建房自动启动

在 Control JSON 中设置 `"voice_agent_worker_registry_enabled": true`。每个 `PacketiaAgentWorker` 使用各自的回环监听端口，
设置 `PACKETIA_AGENT_CONTROL_URL=http://127.0.0.1:<Control 内部 HTTP 端口>`，并与 Control 共用 `PACKETIA_AGENT_RPC_TOKEN`。
注册模式和 `voice_agent_worker_address` 固定地址模式二选一。可用 `PACKETIA_AGENT_MAX_SESSIONS` 为每个 Worker 配置 1–128 个会话槽位，默认 128。

Worker 启动后每 2 秒向 Control 续租，6 秒无心跳时退出可派发名单。Control 在租约有效且有空余槽位的 Worker 中选择占用比例最低的一个，
发起 `RunSession` 时预占槽位，RPC 结束后释放。没有可用 Worker 时，显式创建接口返回 `503 agent_unavailable`。

房主调用 `POST /api/v1/rooms` 时传入 `{"auto_start_agent":true}`，Control 在房间创建成功后尝试派发。
成功受理时返回 `agent_session.session_id`，可用 `/api/v1/agent-sessions/get` 查询入房结果。派发失败时响应仍返回 `room_id`，并附 `agent_error`，之后可对该房间显式创建 Agent。

#### 提交客服文本

独立客服进程实现 [agent_worker.proto](service/AIService/proto/agent_worker.proto) 中的 `CustomerSupport.HandleCustomerMessage`。
启动 Worker 时用 `PACKETIA_CUSTOMER_SUPPORT_ADDRESS` 指定客服进程的回环地址，例如 `127.0.0.1:50052`。
Agent 入会后，调用 Worker 的 `SubmitTranscript`，携带 `x-packetia-agent-token`、`session_id`、正整数
`turn_id` 和这一轮完整的 `text`。Worker 异步把请求发给客服进程，并将回复的 `text` 返回给调用方。
每个会话一次处理一个请求，客服调用最长等待 5 秒。手动提交时若会话正忙，立即返回
`RESOURCE_EXHAUSTED`。可以直接提交「我想查订单」联调文本链路。

#### 从房间音轨触发客服

独立 C++ Worker 拼接房间音频与外部识别。任务入会和清理沿用 `RunSession`，整句处理借鉴 jambonz `gather`，
由 sherpa-onnx 的 `is_final` 标记决定何时调用客服。

```text
浏览器 → SFU → Worker 订阅 Opus 音轨 → 解码为 PCM → sherpa-onnx
                                               Worker ← 整句文本
                                               Worker → CustomerSupport.HandleCustomerMessage
```

1. 安装 `libdatachannel` 和 `libopus` 后构建独立 Worker。CMake 自动检测依赖。若依赖安装在自定义前缀，
   将其加入 `CMAKE_PREFIX_PATH`，或通过 `LibDataChannel_DIR` 指定 CMake 包目录。
2. 启动独立的 `sherpa-onnx-online-websocket-server`，加载流式模型，设置 `--port=6006`、
   `--input-sample-rate=16000` 和 `--enable-endpoint=true`。
3. 为 Worker 设置 `PACKETIA_AGENT_ASR_ADDRESS=127.0.0.1:6006` 和 `PACKETIA_CUSTOMER_SUPPORT_ADDRESS`，
   通过现有创建 Agent 接口启动会话。省略 ASR 地址时使用纯信令入会，仍可手动调用 `SubmitTranscript`。

房间里恰有一条其他参与者发布的未静音 Opus 音轨时，Worker 自动订阅，并发送单声道 Float32 PCM。
没有唯一音轨时暂停识别。切换音轨或退会时关闭旧的 ASR 流。中间转写只留在识别链路，非空的最终转写携带
`session_id` 和递增的 `turn_id` 进入客服业务。

每个会话可同时处理 1 句并按到达顺序暂存 3 句 ASR 最终转写。队列满时保留仍有效的排队句子。
从收到整句起，排队和客服调用共用 5 秒。新句入队和上一轮处理结束时都会清理已过期的句子。客服调用失败后继续下一句，
不自动重试。Worker 记录失败轮次和状态码，不记录转写内容。退房时取消正在处理的请求并清空等待队列。
这条链路在客服进程返回文本后结束，语音回复仍需要 TTS 和发布音轨。

启用 gRPC、libwebsockets 和测试后，运行 `ctest --test-dir build -R '^AgentTranscriptIntegrationTest$' --output-on-failure`
可通过进程内 gRPC 客服验证排队、超时、会话隔离和退房取消，无需启动 SFU 或语音模型。

#### 会话执行模型

每个 `VoiceAgentService` 启动一个 `voice-agent` 专属线程，登记在 `ThreadManager` 的 `agent` 组中。
HTTP 业务线程将创建、查询和停止命令投递给 `AgentExecutor`，等待 future 后返回响应；网络 I/O 线程不等待。
会话表及停服清理只在 Agent 线程操作，队列锁在执行任务前释放。队列深度达到默认阈值 128 后，业务请求返回
503 `agent_busy`。Worker 回调仍可以入队。停服后拒绝新任务，未开始的任务返回 503 `agent_unavailable`。
正在执行的任务完成后，在 Agent 线程释放全部会话，再 join 回收线程。重新启动不会恢复旧会话。
入会及退会由独立的 WebSocket I/O 线程处理，结果再投递回控制线程。连接及入会超时为 10 秒，退会超时为 2 秒。

会话框架阶段在 macOS 上编译 `PacketiaControl`、`PacketiaSfu` 成功。
`AccountApiFrameworkUnitTest`、`MeetingModuleUnitTest`、`ClusterApiUnitTest`、`VoiceAgentUnitTest`、
`webrtc_service`、`webrtc_twcc`、`webrtc_control`、`webrtc_members`、`webrtc_audio_controls`、`webrtc_duplex`
共 10 个 CTest 入口通过，其中当时新增的 Agent 测试包含 8 个用例。

### 2026-11-24：房间与媒体资源归属、释放顺序

- 完整退出时先关闭 WebRTC 发送适配器和 Pacer，再在房间 owner 上同步停止 ICE、DTLS 与 SRTP，随后撤销轨道关系、端点及发布流注册，最后移除成员。
- 下行协商参数改为弱引用传输对象，活动订阅持有发送所需引用；闲置配置不再延长连接寿命，过期配置在清理时释放 SSRC 占位。
- 临时 WebSocket 断开仍保留成员与媒体等待恢复；单条端点订阅取消后可复用有效协商参数，其他轨道共用的连接继续运行。
- 新增传输引用释放与重新订阅隔离测试；结束房间测试覆盖活动发布端和断线订阅端，并保留外部端点引用检查显式停止与注册清理。

本机 macOS 上 `test_rtp_input`、`webrtc_service`、`webrtc_members`、`webrtc_control`、`webrtc_duplex`、
`webrtc_audio_controls`、`webrtc_twcc` 共 7 个 CTest 入口通过；本轮未执行公网或容量测试。
账号注销与已有 SFU 成员清理尚未联动。对象归属与关闭顺序见[资源生命周期](#房间与媒体资源生命周期)。

### 2026-11-23：公网反向代理、HTTP 日志与接口验证

- Docker 部署支持公网 IPv4 + Caddy 内部测试 CA，以及自定义 HTTPS/WSS 端口；`--single-sfu` 可只启动 Control、SFU A 和代理，已有镜像直接复用。
- Caddy 为 IP 客户端设置 `default_sni`，解决无 SNI 且 Docker 内部地址与公网 IP 不同时的证书选择失败；80 端口跳转与准入返回的 WSS 地址均包含配置的公网 HTTPS 端口。
- 补齐镜像的 `libswscale` 构建/运行依赖；HTTP 后端检测 libwebsockets 自定义请求头枚举 API，兼容 Debian bookworm 的 4.1 版本。
- HTTP 适配器新增结构化生命周期、请求完成和中止日志，复用现有异步日志器；记录超时、提前断开、无效响应和响应预算不足等原因。
- 新增 `scripts/check_public_api.py`：以独立账号/房间检查公开 API 和 WSS，报告脱敏；结束测试房间并撤销会话，随机账号记录保留。
- 镜像导出包、构建目录、运行配置、密钥和测试产物不进入源码提交；镜像包同时从 Docker 构建上下文排除。

验证记录：HTTP 集成测试 13 项及账号、路由测试通过；部署配置和无 SNI 的 IP TLS 回归通过。
本轮公网接口测试覆盖 15 个公开 HTTP 方法/路径，97 次 HTTP 请求、13 次 WSS 请求和 12 项响应语义检查，合计 122 项通过。
公网接口检查跳过了 TLS 证书校验；不包含真实音视频、弱网、并发容量或跨节点故障验证。
当前 `/api/v1/metrics` 允许匿名读取，内部节点管理路由未暴露到 Caddy 公网入口。
部署文件职责、端口映射、配置修改生效方式和日志导出见 [Docker 部署说明](deploy/cluster/README.md)。

### 2026-11-23：移除缺失的独立 RR 控制器依赖

发送侧恢复使用 `NetworkController` 内置的 RR 回退策略，移除缺失源文件的构建和头文件引用。
每次反馈按网络质量调整目标：Excellent 增加 5%，Good 保持，Weak 降低 15%，Bad 降低 35%，并限制在配置范围内。
该基础策略依赖反馈频率，不包含按时间增加和 RTT 冷却窗口。
TWCC 目标优先并同步回退基准，结果继续输出给现有 Pacer；RR 不被当成有效链路容量用于订阅分配。

### 2026-11-20：NACK 缺包调度与下行批量重传

接收侧 NACK 改为按请求到期时间选择批次，避免连续丢包超过单批上限时，首批包的重复请求长期挤占其他缺包的首次请求。
首次请求与重试使用同一优先级口径，保留乱序等待、RTT 间隔、恢复期限和批次上限。
新增连续丢包、序号回绕及新缺包与旧重试竞争的回归测试；链路入口、默认参数和未完成场景见 [NACK 业务场景与代码阅读](docs/nack-recovery.md)。

下行反馈改为有界请求列表和合并通知，复用订阅发送轨道的媒体 Worker；默认最多积压 512 个序号，每个任务最多处理 64 个。
投递失败或任务被队列淘汰后可由反馈或 Tick 重新调度；退订、关闭及转发不连续时旧任务不能继续重传。
新增队列与实际 Worker 接线测试，保留缓存包龄、重复重传限制、暂停闸门和 TWCC 行为。
该改动控制积压与处理批次，每个订阅者仍保存完整 RTP 重传缓存；共享源包缓存与下行改写映射尚未实现，内存与吞吐收益尚未压测。
补齐缺包表溢出与序号大跳的恢复通知：整段缺口无法登记时放弃待修复包，更新序号基准，复用已有回调请求上行关键帧。
恢复通知共用频率限制，PLI 继续使用发布轨道共享额度；新增容量、回绕、限频与端点接线测试，以及溢出和未登记序号统计。
本机 macOS 上 `test_weak_network_manual` 与 `test_rtp_input` 两个 CTest 入口通过，合计 303 个内部用例；本轮未执行公网弱网测试。

### 2026-11-19：FFmpeg 源码构建与统一依赖接入

- 新增 `scripts/build_ffmpeg.py`，从仓库内 FFmpeg 9.0.1 源码构建动态库，支持基础组件、可选软件 codec 及 `ffmpeg` / `ffprobe` 工具。
- 新增 `PACKETIA_FFMPEG_ROOT`，统一选择编解码、容器与缩放库及其头文件；指定安装缺少所需包信息或库时拒绝混用系统安装，未指定时仍使用系统开发包。
- 补齐被忽略规则遗漏的上游 Makefile 和安装所需文件，保留上游算法；工作目录、安装目录和日志均位于已忽略的 `build/` 下。
- 录制测试在指定安装时只使用该安装的命令行工具，构建参数、增量编译记录及复测步骤见 [FFmpeg README](third/ffmpeg/README.md)。

本机 macOS ARM64 上，基础版及启用 x264、x265、vpx、dav1d 和命令行工具的版本均构建成功，
Packetia 主程序构建通过，并确认动态库来自指定安装。配置测试 5 项、录制 CTest 8 项通过；
转码 CTest 3 项通过，其中内部用例 30 项通过、8 项跳过，实际验证了 H264、HEVC、VP8、VP9 编码。
本次未启用 AV1 编码器，Linux 构建尚未实测；主程序构建环境未发现 libsrtp2，不能据此认定 WebRTC 媒体运行链路已验证。

### 2026-11-19：UDP 发送健壮性与控制 / 媒体故障隔离

| 改动 | 实际行为 |
| --- | --- |
| UDP 发送队列 | 默认 100 ms 队列期限；检查队列与 Socket 使用同一执行器；背压时丢包并继续处理后续包 |
| 队列生命周期与异常 | 取消、析构和排队任务失效均结算已接受包；有效性与完成回调异常不阻断后续发送，成功发送不会因完成回调异常被改记为失败 |
| UDP Socket | 创建时设置非阻塞和 `FD_CLOEXEC`，有效重复创建时释放旧 FD；检查地址有效性与 `SO_REUSEADDR` 设置结果 |
| 丢弃诊断 | 新增队列快照及 `/metrics`、`/api/v1/metrics` 中的 UDP 丢弃原因分类，区分入队拒绝、发送背压和最终丢弃 |
| 关键帧请求限流 | `OnTrackPli()` 接入发布端 RTT 间隔计算，限流器支持每次传入间隔；策略头文件改为 include guard，`Tick()` 仍为一秒重试 |
| 集群故障验证 | Control 停机并等待租约过期后，拒绝新入房 / 恢复和内部管理请求；已有成员信令和已建立媒体仍可运行，续租后重新开放准入 |
| 浏览器集群检查 | 使用实际账号与入房 JWT 验证停机前、租约过期后和 Control 重启后的音视频；前端支持未配置 TURN 的直接连接 |
| 架构阅读说明 | 补充控制服务与 SFU 的调用顺序、状态归属、租约语义、探针用途及后续业务回调边界 |

本机 macOS 验证记录：

| 范围 | 已完成验证 |
| --- | --- |
| 构建 | `Packetia`、`PacketiaControl`、`PacketiaSfu` 构建通过 |
| 网络、传输与运行指标 | 10 个相关 CTest 入口通过，覆盖 UDP 生命周期、队列超时 / 背压 / 并发取消、回调异常、WebRTC 及指标接口 |
| 集群 | `ClusterUnitTest`、`ClusterApiUnitTest`、`MeetingControlIntegrationTest` 共 3 个 CTest 入口通过 |
| 浏览器统计与日志汇总 | JavaScript 单元测试 11/11 通过 |
| 真实浏览器故障检查 | 合成摄像头 / 麦克风通过真实 ICE、DTLS/SRTP 和 SFU 转发；Control 停机及租约过期后，发布字节、音频接收字节与视频解码帧数增长，参与者和媒体会话 ID 保持不变 |

复测命令与操作边界见[控制服务与媒体服务的职责边界](docs/control-media-boundaries.md)。
可选浏览器测试使用 `scripts/test_meeting_control.py --media-node node`，
通过 `--media-report examples/webrtc-room/artifacts/cluster-outage-result.json` 保存计数报告；
测试自动启动临时 Control/SFU 和页面，无需提前启动演示开发服务器。
报告目录已被 Git 忽略，不保存登录凭证、JWT、恢复令牌或 SDP。

控制租约与媒体转发原本已有分离，本次补齐了回归测试与真实媒体验证；
未新增跨节点媒体迁移、Control 高可用或完整 Full ICE，也未完成 Linux、公网弱网、长稳和万人并发容量验证。

### 2026-11-18：媒体诊断与 TWCC 接入

| 改动 | 实际行为 |
| --- | --- |
| 服务端 QoS 诊断 | 串联网络反馈、控制决策、轨道分配、发送完成量、队列与探测事件 |
| RR-only 发送计数 | 无 TWCC 时也统计实际发送完成量，不虚构传输序号与 TWCC 历史 |
| 独立下行 TWCC 协商 | 发布端未协商 TWCC，订阅端仍可协商并启用下行反馈 |
| 浏览器与服务端日志关联 | 按房间及进程/节点/连接标识，生成本次测试的原始日志与汇总 |
| 严格浏览器检查 | `PACKETIA_EXPECT_TWCC=1` 要求反馈匹配历史、产生斜率和有效分配预算 |

本机 macOS 验证通过：传输/算法/日志 CTest 5/5 组、信令 CTest 6/6 组、JavaScript 测试 11/11，
以及严格 TWCC 浏览器质量检查。首次订阅的最后周期样本为 320 份 TWCC、1653 个匹配包，
重新订阅为 96 份 TWCC、662 个匹配包；未匹配回执项均为 0，两次订阅均有有效分配预算。
浏览器测试包含模拟摄像头/麦克风、真实 SFU 收发、编码上限调整、ICE restart 和 720p60 请求。
这些结果验证本机收发与算法输入链路，不代表已经验证弱网恢复探测或大规模集群容量。

测试产物位于已忽略的 `examples/webrtc-room/artifacts/`，包括 `quality-result.json`、
`quality-server-qos.jsonl` 和 `quality-server-summary.json`；每次运行会更新，不作为固定基准。
复测步骤见[传输实验室 README](examples/webrtc-room/README.md)。

## 处理组件与构建目标

组件各自在目录内声明源文件和依赖，应用入口由 `server/CMakeLists.txt` 组装。

| 目标 | 职责 |
| --- | --- |
| `packetia_processing_api` | 处理服务接口和公共类型，不链接处理后端 |
| `packetia_recording_service` | 录制、封装和文件读取 |
| `packetia_agent_worker` | Agent Worker 执行接口与本地实现 |
| `packetia_conference_mix_service` | 混流服务和任务运行 |
| `packetia_transcode_service` | 转码服务和任务运行 |
| `packetia_local_processing` | 默认本地组件组装 |
| `packetia_server_app` | 应用资源、网络服务及生命周期协调 |
| `Packetia` | 选择应用运行库与默认本地组装 |

主程序和应用集成测试共用 `packetia_server_app`，避免重复编译应用代码。
FFmpeg 由使用它的目标声明，接口、AI 和混流目标不链接 FFmpeg。
根项目配置阶段仍检查系统依赖；按组件构建可以只编译该组件及其依赖。

```sh
cmake --build build/dev --target packetia_agent_worker --parallel
cmake --build build/dev --target packetia_recording_service --parallel
cmake --build build/dev --target packetia_conference_mix_service --parallel
cmake --build build/dev --target packetia_transcode_service --parallel
```

`packetia_processing_api` 是接口目标，供 `target_link_libraries` 使用。
旧 `service` 名称保留为接口聚合目标，兼容 `target_link_libraries(... service)`，不再生成单一的 `libservice.a`。
`Packetia` 和 `test_server_app` 仍输出到构建目录根部。

### 替换组件实现

[MediaProcessingServices](service/processing/MediaProcessingServices.h) 持有录制、AI、混流、转码接口及两个输出路由。
应用可以通过 `ServerApp` 的第三个构造参数选择工厂：

```cpp
server::ServerApp app(config, {}, service::CreateLocalMediaProcessingServices);
```

自定义工厂可复用 [CreateLocalMediaProcessingServices](service/processing/MediaProcessingServices.cpp) 的结果，再替换某个组件。
工厂接收共享输入路由、配置存储和录像事件接收器，在应用构造时调用一次，返回完整且处于 `Created` 状态的服务。
两个输出路由必须彼此独立，且与输入路由分开；启动、动态开关、失败清理和重启由应用管理。

这些接口用于进程内控制。`EncodedFrameRouter` 和 `unique_ptr<IMixBackend>` 等本地对象不能直接跨进程传输；
后续远程任务 API 需要独立的数据协议和媒体连接。

## 录制与会议合成

原始流录制由 `RecordingService` 订阅编码帧路由，通过 `StartRecording(stream)` 和 `StopRecording(stream)` 控制指定发布流。录制器将 H.264/AAC 编码帧封装成 fMP4，输出到 `recording.directory`，默认是 `recordings/`。切片完成后通过 `SegmentCompleted` 事件提供文件路径。录制 SQLite 索引及查询接口已移除，旧配置中的 `recording.index_path` 为兼容读取保留。[录制接口](service/RecordService/IRecordingService.h) · [录制实现](service/RecordService/Mp4Recorder.cpp)

单进程 `Packetia` 支持在 WebRTC 房间里启停一路发布流的录制。启用 `services.recording`，并将 `stream_defaults.recording` 设为 `false`，即可按需开启录制。使用带 `roomAdmin` 权限的令牌入房后，从 `tracks` 响应取得 `publisher_id`，再通过房间 WebSocket 发送下列消息。

```json
{"type":"start_recording","publisher_id":"发布者 ID"}
{"type":"get_recording","recording_id":1}
{"type":"stop_recording","recording_id":1}
```

启动响应 `recording_started` 返回 `recording_id`。停止时用实际返回的 ID，`recording_stopped` 的 `files` 列出 `recording.directory` 下已完成的文件相对路径。`status` 为 `completed`、`empty` 或 `failed`。房间清空时会停止房间录制。浏览器发布的 H.264 视频可以直接录制，当前录制器的音频输入支持 AAC，WebRTC 的 Opus 音轨会被跳过。[房间录制信令](server/signaling/RoomSignalHandler.cpp) · [房间录制任务](service/RecordService/RoomRecordingManager.cpp)

`get_recording` 返回 `recording_status`，其中包含 `recording_id`、`status` 和已完成的 `files`。名额预留后是 `starting`，开始写入后是 `recording`。流空闲时进入 `waiting_for_media`，恢复写入后继续使用同一个 ID。停录触发 `stopping`，停录响应会等待封装完成。服务进程在内存中保留最近结束的 128 个任务，房间管理员可以继续查询本房间的最终状态。

集群房主通过 Control 的 `POST /api/v1/rooms/recordings/start` 按需开录，SFU 默认关闭自动录制。开录返回的 `recording_id` 用于 WebSocket 查询和停录。MP4 写入房间所属 SFU 的 `recording_directory`，默认是进程工作目录下的 `recordings/`。 [HTTP 开录接口](docs/api.md#http-recording-start)

会议合成服务默认关闭。启动时可用 `PACKETIA_CONFERENCE_MIX=1` 启用服务，再调用 `ServerApp::StartConference(config, backend)` 显式创建会议任务。`MixConfig.inputs` 指定各参会人的端点、轨道及发布流标识。任务从输入路由筛选轨道，在独立线程通过有界队列向 `IMixBackend` 交付帧，应用可通过 `MixedFrameRouter()` 获取合成输出路由。[应用入口](server/ServerApp.cpp) · [任务实现](service/ConferenceMixService/ConferenceMixer.cpp)

`IMixBackend` 的启动、帧处理、定时调用和停止在同一工作线程串行执行。实时解码、时间对齐、拼画面、混音和重编码仍需实际后端。合成录制还需要让录制服务订阅合成输出路由。启停顺序是先启动录制订阅再启动合成，结束时先停止合成并排空尾帧，再停止录制写入。[后端接口](service/ConferenceMixService/IMixBackend.h) · [默认组件组装](service/processing/MediaProcessingServices.cpp)

## 测试

完整默认测试需要先完成测试目标构建：

```sh
cmake --build build/dev --parallel
PACKETIA_LOG_MODE=console ctest --test-dir build/dev --output-on-failure
```

开启 `BUILD_TESTING` 后，用以下命令构建并运行从 [SRS v7.0-r0](https://github.com/ossrs/srs/tree/v7.0-r0/trunk/src/utest) 移植的 C++ GTest 用例（[MIT 许可](tests/srs/LICENSE)）。

```sh
cmake --build build/dev --target check_srs --parallel
```

[RTCP](tests/srs/test_rtcp.cpp)、[RTP](tests/srs/test_rtp.cpp) 和 [SDP](tests/srs/test_sdp.cpp) 测试直接使用源码中的报文和属性，覆盖复合包校验、接收回调、NACK、RTP 扩展和 SDP 往返。上游简化 TWCC 样本仅通过包头校验，完整解析应拒绝不完整的状态块。

[WebRTC 会话测试](network/Test/test_srs_webrtc.cpp) 向 Packetia 的 `WebRtcSession` 显式传入能力，检查源编码约束、协商失败回滚、上下行独立 PT 和 SSRC，以及 BUNDLE 音视频分流。
未指定源编码时只测试 Offer 顺序。传输、DTLS 和 SRTP 使用测试替身，覆盖范围不含房间预订阅、编解码、真实加密或端到端转发。

本次模块拆分的相关回归入口：

```sh
ctest --test-dir build/dev --output-on-failure \
  -R '^(server_app|server_launcher|server_config|startup_config|stream_services|ConferenceMixFramework|transcode_domain|video_transcoder|multicodec|webrtc_service|MeetingControlIntegrationTest)$'
```

发送侧质量控制、Pacer、日志与集群部署的回归入口：

```sh
cmake --build build/dev --target test_media_pacer test_webrtc_trendline test_weak_network_manual \
  test_rtp_input test_structured_logger test_webrtc_service PacketiaControl PacketiaSfu --parallel
PACKETIA_LOG_MODE=console ctest --test-dir build/dev --output-on-failure \
  -R '^(media_pacer|webrtc_trendline|test_weak_network_manual|test_rtp_input|StructuredLoggerTest|webrtc_twcc|webrtc_service|ClusterDeploymentConfigTest|MeetingControlIntegrationTest)$'
```

录像集成测试默认关闭，开启时需要 `ffmpeg` 命令行包含 libx264 和 AAC 编码能力：

```sh
cmake -S . -B build/dev -DPACKETIA_BUILD_RECORDING_TESTS=ON
cmake --build build/dev --parallel
ctest --test-dir build/dev --output-on-failure -R 'recording|mp4_reader'
```

测试范围、协议实验和历次验证记录保留在[技术参考](docs/reference.md#本轮验证)与[开发记录](docs/changelog.md)。
本地测试通过不等同于公网部署、容量压测或所有可选编解码后端均已验证。

## 后续拆分方向

按可独立验证的步骤推进：

1. 保持组件接口、依赖和生命周期清晰，支持替换实现。
2. 选择一种处理能力，建立可单独运行的处理进程。
3. 定义任务创建、取消和状态查询 API，并接通媒体订阅与输出发布。
4. 加入任务标识、幂等、超时、节点能力与负载调度，再完善故障恢复。

当前已完成组件接口、工厂注入和构建模块拆分。独立处理进程、远程任务协议和跨进程媒体传输属于后续工作。

## 详细文档

- [技术参考](docs/reference.md)：线程、网络、协议、媒体管理、控制面和详细验证记录。
- [开发记录](docs/changelog.md)：历史变更与对应验证范围。
- [运行指标](monitoring/README.md)：指标口径、采样和 HTTP 查询。
- [日志实现](log/logger.h)：结构化输出、节点身份、有界队列与轮转；[Docker 日志说明](deploy/cluster/README.md#http-核心日志)提供 HTTP 事件和导出步骤。
- [下行分配阅读指南](docs/downlink-allocation-livekit.md)：LiveKit 源码对照、分配阶段与预算移交算例。
- [WebRTC 趋势检测学习指南](docs/webrtc-trendline.md)：固定版本源码、移植边界与算法阅读顺序。
- [媒体质量诊断日志](docs/media-quality-diagnostics.md)：服务端采样、TWCC 协商、字段口径与实测记录。
- [传输实验室](examples/webrtc-room/README.md)：浏览器收发、质量面板与 TWCC 验证步骤。
- [集群部署](deploy/cluster/README.md)：Control/SFU 启动、Docker、公网入口与当前部署边界。
- [只有公网 IP 的浏览器测试](deploy/browser-test/README.md)：通过 SSH 访问测试页面和信令，音视频直连公网 UDP。
- [控制服务与媒体服务的职责边界](docs/control-media-boundaries.md)：状态归属、租约过期、探针语义与真实浏览器故障验证。
- [FFmpeg 源码构建](third/ffmpeg/README.md)：本地编译、codec 组件选择、统一 CMake 接入及录制 / 转码验证。
- [NACK 业务场景与代码阅读](docs/nack-recovery.md)：上行请求、下行重传、批次调度、恢复期限与当前边界。
- [RR 回退实现](media/quality/NetworkController.cpp)：内置比例调整、TWCC 目标接入与 Pacer 输出。
- [录像合成示例](service/RecordService/examples/README.md)：离线拼画面与混音实验。
- [解包与弱网测试](Common/Depacketizer/Test/README.md)：H264 接收与恢复实验。
