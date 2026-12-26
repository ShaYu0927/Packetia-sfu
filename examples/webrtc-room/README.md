# Packetia 传输实验室

用于学习和验证 SFU 单层转发的简单前端。使用原生 JavaScript，无需前端编译步骤。
同一页面支持摄像头发布、多人订阅或同时收发，复用项目现有房间信令、ICE、DTLS/SRTP 与 TURN。

独立验证 `A → TURN → B` 中继可运行 `npm run check:turn-p2p`；
该测试不经过 SFU，检查双向音视频、二进制数据和 ICE restart 后的 relay 路径。
当前源码没有独立 TURN 程序入口，需要准备已有 TURN 服务或用 `PACKETIA_TURN_BINARY` 指定测试程序。
外部服务使用 `PACKETIA_TURN_URL`、`PACKETIA_TURN_USER`、`PACKETIA_TURN_PASSWORD` 配置；
部署准备条件见[可选 TURN 实验](../../deploy/cluster/README.md#可选-turn-实验)。

默认启动方式通过本地开发服务签发令牌，直连一个 `PacketiaRoomDemo`，不经过 `PacketiaControl`
的 `/api/v1/room-admissions`。浏览器质量测试验证单节点媒体与反馈链路，尚未覆盖集群房间调度
或单房间跨节点分发；集群现状与目标见[项目 README](../../README.md#集群现状与演进方向)。

已有 `packetia-cluster:local` 公网部署时，使用 `npm run start:cluster` 连接真正的 Control/SFU。
该入口通过 SSH 使用真实账号 API 和入房许可，不启动本机媒体后端；
服务器注册开关、隧道、UDP 端口与操作步骤见[集群公网浏览器测试](../../deploy/cluster/SSH-BROWSER-TEST.md)。

希望直接在浏览器访问公网 IP 时，使用[公网 HTTPS 测试入口](../../deploy/cluster/PUBLIC-BROWSER-TEST.md)：
页面运行在服务器，复用已有后端镜像，支持测试密码登录和 WSS；电脑信任测试证书后即可推流和观看。

## 启动

### 连接已部署的公网服务

在打开浏览器的那台电脑上运行，使用 Node.js 20 或更新版本：

```sh
cd examples/webrtc-room
npm run start:remote
```

打开 `http://127.0.0.1:18000`，填写公网 Control 的 HTTPS 根地址（包括实际端口，例如
`https://sfu.example.com:8443`）、已有房间 ID 和账号密码，然后点击 Join。Control 签发入房令牌并返回
SFU 的 WSS 地址，本机 Demo 负责连上公网 WSS 并转发浏览器信令。音视频仍通过 WebRTC 连接 SFU。
房间权限由服务器决定，接收窗口需要另一个有权加入同一房间的账号。

这个模式只启动服务于本机浏览器的前端，无需编译或运行本地 SFU。也可以用 `PACKETIA_CONTROL_URL`
提供初次打开的默认地址。页面记住最近使用的地址，账号会话只保存在当前窗口内。
如果公网部署使用内部 CA，浏览器需要信任 CA；启动前端的 Node.js 可通过 `NODE_EXTRA_CA_CERTS`
指定同一份 CA 证书。

### 使用本地 SFU

需要 Node.js 20+（推荐 22/24）、C++ 构建依赖，以及开启 WebSocket/libSRTP 的构建目录。
系统依赖和安装命令见[构建与依赖](../../README.md#构建与依赖)。

在仓库根目录构建 C++ 示例，然后启动前端：

```sh
cmake -S . -B build/webrtc-integration
cmake --build build/webrtc-integration --target PacketiaRoomDemo -j4
cd examples/webrtc-room
npm start
```

首次运行自动化浏览器检查前，在示例目录执行 `npm ci`。

打开 `http://127.0.0.1:18000`：

1. 第一个窗口使用房间 `demo`，选择 Publisher，点击 Join。
2. 选择分辨率、帧率和编码码率上限，点击 Publish camera，允许摄像头和麦克风。
3. 点击「打开接收窗口」。新窗口会带入当前房间，并选中 Viewer。点击 Join，看到发布者后点击 Watch。
4. 推流期间修改码率上限，点击“应用码率上限”，对照两端的实际码率和接收帧率。
5. 点击“导出 JSON”保存本窗口统计；想对照发送与接收，需要分别导出两个窗口。

分辨率和帧率在开始推流时请求，实际值以摄像头采集和逐轨统计为准。
修改分辨率/帧率需要停止并重新发布；重新发布后，接收端需停止订阅再 Watch。
推流端仍使用现有 H264/Opus 协商，没有添加 VP9/AV1、SVC 或服务器转码。
当前下行控制器默认上限为 2.5 Mbps，页面选择 8 Mbps 并不会提高服务器约束。

默认端口：HTTP 18000、WebSocket 18080、SFU UDP 19000、TURN UDP 13478。
端口占用时，可分别设置 `PACKETIA_DEMO_HTTP_PORT`、`PACKETIA_DEMO_WS_PORT`、
`PACKETIA_DEMO_MEDIA_PORT` 和 `PACKETIA_DEMO_TURN_PORT`。
其他构建产物通过 `PACKETIA_ROOM_DEMO_BINARY` 指定。
启动器默认仅监听本机并生成临时开发凭证；通过公网域名提供页面时，需要独立配置 HTTPS/WSS、鉴权及媒体可达地址。

只有公网 IPv4、尚无域名时，可使用 [SSH 转发与 Docker 媒体测试](../../deploy/browser-test/README.md)。
页面和信令经 SSH 到电脑的回环地址，媒体直接走服务器 UDP 19000。
该模式通过 `PACKETIA_DEMO_PUBLIC_IP` 指定媒体候选地址、`PACKETIA_DEMO_LISTEN_IP` 指定进程监听地址；
两者默认仍为 `127.0.0.1`。远程模式不提供本机 TURN，页面相应禁用强制 TURN 选项。

## Demo 运行日志

`npm start` 和 `npm run start:remote` 会把前端运行日志写到 `artifacts/demo.jsonl`，启动时在终端打印绝对路径。
可通过 `PACKETIA_DEMO_LOG_FILE` 修改位置。文件达到 5 MiB 后轮转为 `demo.jsonl.1`。
在示例目录中可实时查看：

```sh
tail -F artifacts/demo.jsonl
```

同一浏览器标签页用 `trace_id` 关联登录、入房、推流、观看和信令重连。公网连接还会记录 Control 请求的
HTTP 状态、网络错误代码和耗时，以及公网 WSS 转发的握手结果。日志只保留排查所需的状态字段，账号、密码、令牌、SDP、原始报文及房间 ID
不会写入。浏览器里的质量曲线和 JSON 导出仍用于分析实际媒体传输。

## 服务端诊断日志

启动器默认开启 `PACKETIA_QOS_LOG=1`，使用 JSON 格式，将日志写入
`artifacts/server-qos.jsonl`，同时输出控制台。文件达到 16 MiB 时轮转，保留 3 份备份。
`PACKETIA_LOG_MODE`、`PACKETIA_LOG_FORMAT`、`PACKETIA_LOG_FILE` 可覆盖默认设置。
设置 `PACKETIA_QOS_LOG=0` 可关闭媒体诊断事件；变更环境变量后需重启启动器。

```sh
npm run qos:summary
```

该命令汇总当前日志为 `artifacts/server-qos-summary.json`。
通过 `PACKETIA_QOS_TRACE_FILE` 指定日志文件，`PACKETIA_QOS_ROOM` 仅汇总一个房间。
按 `pid + node_id + transport_id` 关联记录，其中浏览器 `sessionId` 对应该进程的 `transport_id`。
当前只采样下行订阅连接，发布会话仅记录身份映射，因此发布会话样本数为 0 属于预期行为。

对比下行探测力度时，用相同的媒体源和下行限速跑两次。第一轮执行 `npm start`，第二轮重启时执行
`PACKETIA_QOS_PROBE_MAX_TOTAL_BPS=680000 npm start`。该值限制音频、视频和 padding 合计的探测计划码率。
视频带宽暂停后，将两轮的下行限速都恢复到 `700 kbps`，对比 `qos_probe_started` 的
`total_pacing_bps`、`qos_probe_result` 的结果、`qos_probe_execution` 的 `accounted_bytes`，
以及 `qos_track_state` 回到 `forwarding` 的时间和后续状态。

需要验证浏览器测试确实采集到服务端发送量、RTCP 反馈和分配日志时：

```sh
PACKETIA_EXPECT_QOS_LOG=1 npm run check:quality
```

验证 TWCC 完整输入链路时，使用更严格的检查：

```sh
PACKETIA_EXPECT_TWCC=1 npm run check:quality
```

它要求初次订阅和重新订阅都协商出非零扩展 ID，并实际收到可匹配发送历史的 TWCC，
产生回归斜率、有效带宽估计和分配预算。该选项包含上述服务端日志检查。

非默认 HTTP 端口仍通过 `PACKETIA_DEMO_URL` 指定。
测试会在 `quality-result.json` 中加入 `server_diagnostics`，并单独保存本房间的
`quality-server-qos.jsonl` 和 `quality-server-summary.json`。
完整字段、算法解释和 TWCC 协商链路见[服务端诊断说明](../../docs/media-quality-diagnostics.md)。

## 怎么读指标

| 指标 | 计算或来源 |
| --- | --- |
| 实际码率 | 单条 RTP 统计的字节增量 × 8000 / RTCStats 时间差（ms） |
| 包速率 | 包数增量 × 1000 / 时间差（ms） |
| 发送 / 接收帧率 | 编码 / 解码帧数增量 × 1000 / 时间差（ms），每轨独立展示 |
| 接收区间丢包率 | 丢包增量 /（接收包增量 + 丢包增量） |
| 抖动 | 接收端 `jitter` 从秒换算成毫秒 |
| 缓冲等待 | `jitterBufferDelay` 增量 / `jitterBufferEmittedCount` 增量，换算成毫秒 |
| ICE RTT | 订阅连接选中 candidate pair 的 `currentRoundTripTime`，换算成毫秒 |
| 冻结累计 | 浏览器报告的 `freezeCount`，未支持时显示 — |
| 编码限制 | 浏览器的 `qualityLimitationReason`，例如 cpu、bandwidth 或 none |

首个样本、计数器重置、SSRC 变化和缺失指标显示 —，导出为 `null`。
迟到包导致累计丢包数减少时，该区间不生成新的丢包率。
音频和视频分开统计；曲线只汇总视频码率，不累加多条视频的帧率。
采样约一秒一次，曲线显示最近 90 个样本，JSON 最多保留 600 个样本和 100 条事件。
后台标签页可能降低计时器频率，所以速率始终使用实际 RTCStats 时间差。
导出包括实际采集、接受的编码参数和逐轨统计，不包含 JWT、恢复令牌、TURN 密码或 SDP。

这些面板指标来自浏览器，不是服务器内部的 BWE 估计、Pacer 排队或探测状态；ICE RTT 也不是端到端播放时延。
`maxBitrate` 是编码器上限，不保证实际发送达到该值，也不能模拟网络拥塞。

## 自动验证

已部署公网 HTTPS 集群测试入口时，可在电脑上运行真实公网收发检查：

```sh
PACKETIA_PUBLIC_TEST_PASSWORD='服务器生成的测试访问密码' npm run check:public
```

需要先安装本目录依赖和 Chrome，并在电脑上信任测试 CA。CA 文件默认读取仓库根目录的
`ca.crt`，其他位置通过 `PACKETIA_PUBLIC_TEST_CA` 指定；默认服务器为
`https://45.76.105.146:18443`，其他入口通过 `PACKETIA_PUBLIC_TEST_URL` 指定。
开始前将手动测试页面中的 Publisher/Viewer 点击 Leave，释放两个固定测试身份。

该检查启动两个独立 Chrome 进程，使用模拟摄像头和音频，通过实际公网 SFU 收发。
默认每个主要阶段采样 20 次，约一秒一次，覆盖 360p30 的 900 → 300 → 1500 kbps
编码上限调整、订阅 ICE 重启和 720p60 采集请求，并记录实际输出而非将请求值当成结果。
`PACKETIA_PUBLIC_TEST_SECONDS` 可设为 5–120；重启后阶段最多采样 10 次。
编码上限调整不模拟网络限速，测试没有注入网络丢包或延迟，也不测多人并发容量。

每次运行在 `artifacts/public-transport-时间戳/` 下保存 `REPORT.md`、`summary.csv`、
原始 `result.json` 和接收画面截图，不覆盖原有本机报告。密码、入房令牌、Cookie 和完整 SDP
不写入这些产物；错误或中断会保留失败阶段数据。服务器 BWE/TWCC/Pacer 状态仍需配合服务端日志。

集群控制服务故障下的媒体连续性检查见
[控制服务与媒体服务的职责边界](../../docs/control-media-boundaries.md#可复现验证)。
它使用实际业务账号和入房许可，自动启动临时 Control/SFU，验证控制服务停机、
租约过期与恢复期间的音视频转发，无需提前运行本示例开发服务器。

在此目录执行：

```sh
npm test
npm run check:algorithms
```

- `npm test`：统计口径、时钟/计数器变化、丢包修正、音视频区分与参数校验。
- `check:algorithms`：构建并运行现有 C++ 的四组测试，包括 WebRTC 趋势对照、Pacer、
  带宽分配、拥塞反馈、恢复门槛、Padding/TWCC 探测与发送链路。
  通过 `PACKETIA_BUILD_DIR` 指定其他已配置且开启测试的构建目录；日志强制使用 console。

保持 `npm start` 运行，另开终端：

```sh
cd examples/webrtc-room
npm run check:quality
npm run check
```

浏览器检查需要安装 Google Chrome；质量检查显式将模拟摄像头设置为 60 fps。其他可执行路径使用 `PACKETIA_CHROME_EXECUTABLE`。
HTTP 端口被修改时，例如使用 18100：

```sh
PACKETIA_DEMO_URL=http://127.0.0.1:18100 npm run check:quality
```

- `check:quality`：两个独立浏览器进程使用模拟摄像头/麦克风，验证真实 SFU 转发、逐轨测量、
  900 → 300 → 1500 kbps 编码上限在线调整、ICE restart 后继续解码、720p60 请求及实际输出记录、
  JSON 下载和手机布局。高帧率阶段还要求模拟采集达到 50 fps 以上，且至少一个接收测量窗口达到 45 fps；
  人工使用真实摄像头时，以实际采集值为准。
- `check`：原有三浏览器双向音视频、TURN、信令恢复、独立停止/重建及资源释放检查。

产物在已忽略的 `artifacts/` 目录：

| 文件 | 内容 |
| --- | --- |
| `algorithms-result.json` / `algorithms-junit.xml` / `algorithms.log` | C++ 测试状态与详细输出 |
| `quality-result.json` | 各阶段发送/接收统计及断言结果 |
| `quality-receiver-export.json` | 自动下载的接收端质量报告 |
| `quality-desktop.png` / `quality-mobile.png` | 浏览器页面截图 |
| `duplex-result.json` | 原有三浏览器联调结果 |

C++ 测试验证可重复的算法行为。`check:quality` 和 `check` 验证本机真实收发及统计链路。

## 下行弱网实验

使用 `PACKETIA_SIMULCAST=1 npm run check:weak-network` 可在默认视频实验中发布两层 H.264。
按 SDP 顺序从低到高发送 q 和 f。未指定 RID 的订阅按带宽自动选层，指定 RID 的订阅固定该层。
实验检查限速时解码宽度降低、恢复后宽度回升和下行 SSRC 不变。服务端日志的
`qos_allocation` 和 `qos_track_state` 通过 `selected_rid` 标识当前选择的层。

在本地启动 `npm start`，再从本目录运行 `npm run check:weak-network`。测试启动两个独立的 Chrome 进程。
发布端使用 360p30 固定运动画面、模拟音频和 Chrome 编码码率提示，实际发流码率会随编码器变化。
订阅端的媒体 UDP 经过本机代理。代理对 SFU 到订阅端的报文按包含 IPv4 和 UDP 头部的字节数限速，
队列等待上限为 150 ms，溢出后丢包。订阅端发回的 RTCP 经代理直接转发，发布端直连 SFU。

| 阶段 | 下行带宽 | 时长 |
| --- | ---: | ---: |
| 基线 | 不限速 | 8 秒 |
| 瓶颈 | 120 kbps | 12 秒 |
| 部分恢复 | 700 kbps | 18 秒 |
| 解除限速 | 不限速 | 12 秒 |

如果启动时自定义了 `PACKETIA_DEMO_HTTP_PORT` 或 `PACKETIA_DEMO_MEDIA_PORT`，测试端使用相同设置。
启动端设置 `PACKETIA_LOG_FILE` 时，在测试端用 `PACKETIA_QOS_TRACE_FILE` 指向同一文件。评估探测上限时，
以 `PACKETIA_QOS_PROBE_MAX_TOTAL_BPS=680000 npm start` 重启，再重复同一实验。

每次运行在 `artifacts/weak-network-时间戳-进程号/` 保留 `result.json`、`server-qos.jsonl` 和 `server-summary.json`。
`result.json` 包含各阶段的实际吞吐、队列溢出、接收帧率、音频包有进展的采样窗口、视频状态和探测结果。
测试检查选中的 ICE 候选对、实际瓶颈丢包和有效 TWCC。每个阶段记录首次解码时间、有新解码帧的采样窗口数、
开始解码后的最长无新帧时长和阶段结束时的连续无新帧时长。`video_pauses_while_forwarding` 统计 SFU 从转发到暂停的次数。
视频恢复指标的采样粒度约为一秒。音频窗口按收到的 RTP 负载统计。实验覆盖本机单向容量变化与排队溢出。
在 700 kbps 和解除限速两个阶段，测试分别要求解码帧计数不回退、至少两个采样窗口有新帧，
并且首次检测到解码进展后，连续无新帧时长小于 2.5 秒（容许两个约一秒的空窗口及采样抖动）。
这些检查允许恢复前有等待时间，首个有新帧的窗口仍需单独对比。
每个阶段也报告 `video_layer_switches`、`video_recovery_attempts` 和 `video_recovery_keyframe_feedback`。
切层事件包含前后 RID、媒体代次和 Pacer 立即清除的旧包数。恢复事件记录等待关键帧的时长、
关键帧来源及发送路径接受的包数。Simulcast 实验要求每次预期切层都能找到同代次的关键帧入队记录。
TWCC 确认的关键帧单独显示，浏览器解码进展仍由浏览器采样验证。

追帧测量可运行 `PACKETIA_SIMULCAST=1 PACKETIA_VIDEO_AGE=1 npm run check:weak-network`。
测试在合成画面顶部写入带校验的毫秒时间码，接收端用 `requestVideoFrameCallback` 读取画面，
同时保存 `video-age-frames.json`（逐帧预计呈现时间和画面年龄）以及 `result.json` 中的
`receive.frame_age`（每秒采样时当前画面的年龄，冻结期间继续增长）。低层和高层使用同一时间码。
`summary.video_age` 区分首次检测到恢复后生成的画面、画面年龄 p50/p95/max、稳定追帧开始和确认时间。
稳定追帧定义为画面来自本阶段开始后，年龄不超过基线采样 p95 + 100 ms，
并在连续约一秒的窗口中持续有新画面、跨度至少 3 秒；它表示回到基线附近，不能视为绝对低延迟达标。
校验失败或缺失记录为未知，并统计 `rejected_timecodes`，不能当作零延迟。
`video_playout` 另列阶段内累计统计差分得到的平均抖动缓冲及目标/最低缓冲，不能与画面年龄等同。
该实验要求两个浏览器同机共用系统时钟，测量合成画面绘制到浏览器预计呈现的时间，
不包含真实摄像头采集和屏幕扫描输出。时间码会改变编码负载，比较优化方案时应在两侧都开启，
保持相同浏览器、编解码、码率和弱网档位；实际帧率以报告为准。

`qos_probe_result` 的 `reason` 给出探测中止的分支。`evidence_packets` 和 `evidence_lost_packets`
记录该判定所用的包数。跨度判定同时记录 `send_span_ms` 和 `receive_span_ms`。
集中报缺比例达到 20% 时，3 至 4 个 Padding 包报缺会等待 100 ms 的补报窗口。
报缺总数达到 5 个，或扣除待确认的 Padding 后仍有至少 3 个包且占比达到 20% 时，探测立即中止。
探测包首次被报告丢失后，发送历史会保留该包，等待正向回执或历史过期。迟到回执用于修正探测簇，
`qos_sample.corrected_probe_packets_total` 统计该连接累计修正的探测包。常规 BWE 的样本和时间戳沿用首次反馈。

`qos_sample.media_loss_rate_window` 按相邻采样的 `window_ms` 统计已确认的媒体包结果，
用 `media_lost_packets_window / (media_received_packets_window + media_lost_packets_window)` 计算。
这两个计数来自 TWCC，媒体包首次报缺后等待 100 ms 确认，Padding 由探测器单独统计。
首个样本、路径切换或采样区间内没有包结果时，丢包率为 `null`。`loss_rate` 记录控制器最近一次采用的丢包率。

### 视频丢包与抖动

启动本机 Demo 后，在本目录分别运行以下命令。每次使用独立房间，先采样 6 秒基线，
再注入 15 秒故障，最后观察 12 秒恢复。三个档位均不限速。

```sh
PACKETIA_WEAK_NETWORK_PROFILE=random-loss npm run check:weak-network
PACKETIA_WEAK_NETWORK_PROFILE=burst-loss npm run check:weak-network
PACKETIA_WEAK_NETWORK_PROFILE=jitter npm run check:weak-network
```

| 档位 | 订阅端视频原包处理方式 |
| --- | --- |
| random-loss | 每包以 3% 概率丢弃，实际比例随包数变化 |
| burst-loss | 每 100 个原包丢弃前 3 个 |
| jitter | 每包独立延迟 0 到 60 ms，允许乱序，不注入丢包 |

随机丢包和抖动均使用种子 42。代理按订阅端视频 SSRC 选择 RTP 包，跳过 Padding、音频和控制报文。
同一 SSRC、时间戳和序号的重复包直接放行，恢复阶段继续统计之前丢弃的包是否重传。
`video_impairment_totals` 是累计值，`injected_drops` 和队列溢出分开记录。
`retried_drops` 统计代理再次看到的已丢弃原包数，每个原包只计一次。浏览器端的 `video_nacks`
按阶段统计 NACK 消息，一条消息可以请求多个包。`video_rtx_negotiated` 检查 SDP 应答是否包含 RTX 映射。
浏览器没有提供重传接收计数时，`video_retransmitted_received` 保留为 `null`。

两个丢包档位要求观察到 NACK 和至少一个被丢弃原包的同序号重传。抖动档位检查原包均经过延迟处理且没有主动丢包。
三者都检查有效 TWCC、音频接收和恢复阶段的持续解码。结合 `min_bwe_target_bps`、
`final_bwe_target_bps` 和视频状态变化评估拥塞控制。重传计数本身无法证明每个包都被解码器使用。

### 音频抖动缓冲

```sh
PACKETIA_WEAK_NETWORK_PROFILE=audio npm run check:weak-network
PACKETIA_WEAK_NETWORK_PROFILE=audio PACKETIA_AUDIO_JITTER_BUFFER_TARGET_MS=20 npm run check:weak-network
```

音频模式用本机 UDP 代理按 20 ms 和 40 ms 周期成批交付下行报文，再恢复即时交付。各阶段持续 16 秒。
这是浏览器接收侧的周期性到包实验。GCF 用例的端到端结果需用对应的蜂窝测试配置和声学测量链路复测。
第二条命令给 Chrome 音频接收器设置 20 ms 缓冲目标提示。对比 `audio_playout` 的实际缓冲、
内部目标、最低缓冲、丢失补偿样本和加减速样本，检查延迟变化及其播放代价。

### 本机复测（2026-12-02，macOS）

- 视频实验在 120 kbps 阶段出现 17 个下行队列溢出丢包，视频暂停，12 个采样窗口均收到音频 RTP。
  升到 700 kbps 后队列没有溢出，一轮探测成功并估得约 240 kbps，18 秒内未恢复视频。
  全程处理了 9 个迟到的探测回执。
- 音频实验的一次默认配置与 20 ms 目标提示对照中，20 ms 批量到包阶段的实际缓冲均值约为 48 ms 和 57 ms，
  40 ms 批量到包阶段约为 40 ms 和 56 ms。缓冲目标提示保留为实验选项。

## 本次验证记录（2026-11-18，macOS）

- Node.js 24.22.2、Google Chrome、当前 `build/webrtc-integration` 构建。
- 前端统计及日志汇总测试：11/11 通过；含结构化日志的 C++ CTest：5/5 组通过。
- 双浏览器质量联调及原有三浏览器会议/TURN/恢复检查通过。
- 补齐下行 TWCC 协商后，6/6 组信令测试与 `PACKETIA_EXPECT_TWCC=1` 质量检查通过。
  新的 `quality-server-summary.json` 中两次订阅均为 TWCC 输入，分别记录 320/96 份反馈、
  1653/662 个匹配包，未匹配回执项均为 0，且有回归斜率与有效分配预算。
- 模拟源请求 360p30 时，实际采集 30 fps，接收解码均值约 30 fps。
- 模拟源请求 720p60 时，实际采集 60 fps，六个测量窗口的接收解码均值约 60 fps，
  接收视频码率均值约 349 kbps。
- 这证明了本机较低码率下的高帧率转发，未验证 8/20 Mbps、高并发或公网弱网容量。

本机默认 Homebrew Node 26 缺少 `libsimdjson.33.dylib`，测试改用已安装的 Node 24，
没有修改系统链接或安装依赖。遇到相同问题，可在当前终端使用：

```sh
export PATH="/opt/homebrew/opt/node@24/bin:$PATH"
```

验证期间默认媒体端口已占用，因此使用 HTTP 18100、WS 18180、媒体 UDP 19100、TURN UDP 13578。

## 阅读代码

```text
index.html / style.css   页面与布局
app.js                  房间信令、采集参数、编码上限和媒体连接
quality-stats.js         逐轨计数差分、单位换算、参数校验
quality-panel.js         表格、码率曲线、采样记录和 JSON 导出
dev-server.mjs          本地静态文件、开发 JWT 与 C++ 示例启动
check-quality.mjs       浏览器质量联调
check-algorithms.mjs    现有 C++ 算法测试入口
```
