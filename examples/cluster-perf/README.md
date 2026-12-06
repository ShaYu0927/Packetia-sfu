# 本地集群 WebRTC 测试

此测试仅供本机开发：测试服务监听 127.0.0.1，为每次启动创建一个房间和房主账号，为每个浏览器创建独立账号并加入房间。账号和房间写入集群控制服务的数据库，测试结束后不会自动删除。请使用开发数据目录，不要对生产集群运行。

## 启动

在项目根目录的第一个终端启动集群：

```sh
cmake --build build --target PacketiaControl PacketiaSfu -j"$(nproc)"
python3 scripts/run_cluster_local.py --build-dir build
```

第二个终端启动测试页面（需要 Node.js 18 或更新版本，以及控制服务开启本地注册）：

```sh
node examples/cluster-perf/server.mjs
```

打开 http://127.0.0.1:18000/，在两个浏览器中分别选择 Publisher 和 Viewer，点击 Join；Publisher 点击 Publish camera，Viewer 选择发布者并点击 Watch。确认两个连接的状态为 connected，Viewer 的帧数和字节数持续增长。浏览器需要允许摄像头和麦克风。页面启动时生成一个房间，两个浏览器自动使用同一个房间。按 Ctrl+C 关闭页面服务。

若控制服务不在默认地址，设置 `PACKETIA_CONTROL_URL`；页面端口可用 `PACKETIA_PERF_PORT` 修改。网页和默认集群均只支持本机访问。

## 使用 webrtcperf

保持集群和测试页面服务运行，在项目根目录的第三个终端运行：

```sh
mkdir -p build/webrtcperf
sudo docker run --rm -it --network host --shm-size=2g \
  -v "$PWD/build/webrtcperf:/results" \
  ghcr.io/vpalmisano/webrtcperf:latest \
  --url http://127.0.0.1:18000/ \
  --script-path http://127.0.0.1:18000/auto-join.js \
  --sessions 2 --tabs-per-session 1 --spawn-rate 1 \
  --run-duration 120 --video-path /app/video.mp4 \
  --stats-interval 10 --stats-path /results/stats.csv
```

Linux 的 host 网络让容器中的浏览器访问本机环回地址，确保 SFU 广播的 127.0.0.1 媒体地址可达。第 0 个页面发布，其他页面订阅；查看 `PERF: publisher started`、`PERF: viewer subscribed`、连接状态和接收数据。`PERF: setup failed` 表示没有成功入房或协商；不能仅凭进程退出或输出统计判断成功。结果文件通常由 root 创建。`--sessions` 可以逐步增加，但所有订阅者当前只订阅第一个发布者，且 SFU 和压测浏览器共享机器，容量结果会受到压测端资源影响。更改视频尺寸参数并不能覆盖示例页面固定的 640x360、20fps 采集请求。

本示例不启用 TURN，支持本机链路，不自动验证公网、跨机器或真实弱网。测试页面每次重启会创建新房间；测试中不要重启页面服务。
