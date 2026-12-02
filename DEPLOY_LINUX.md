# Linux 云机部署指南

本文记录在腾讯云 Ubuntu 上从源码编译并启动 SFU 的完整流程，以及已知的坑。

## 一、前置条件

| 项 | 要求 |
|---|---|
| 系统 | Ubuntu 22.04 / 24.04 / 26.04（glibc >= 2.34） |
| 架构 | x86-64 |
| 内存 | 建议 2GB 以上（1.9GB 可跑，多人视频会吃紧） |
| 磁盘 | 建议 10GB 以上可用（源码编译需要约 5GB 临时空间） |

### 构建工具

```bash
sudo apt-get update
sudo apt-get install -y cmake ninja-build pkg-config libssl-dev zlib1g-dev g++ build-essential
```

验证：

```bash
cmake --version    # 需要 3.20+
g++ --version      # gcc 11+ 均可，gcc 15 已验证
```

### 腾讯云安全组（必须）

| 端口 | 协议 | 用途 |
|---|---|---|
| 4443 | TCP | 信令 WebSocket (wss) |
| 44447 | UDP + TCP | WebRTC Server |
| 40000-40999 | UDP + TCP | WebRTC 媒体端口段 |

机器内部 `ufw` 默认 inactive 即可，不需要额外配置。

## 二、准备目录

`release/` 是预编译的第三方静态库（webrtc / abseil / openssl 等），**不在 git 中**，
必须单独上传。目录体积约 640MB，但其中 `bin/ man/ share/ ssl/` 编译用不到，
只需 `include/ lib/ lib64/`。

上传后目录结构应如下：

```
mediasoup-server/
├── CMakeLists.txt
├── cmake/
├── controller/
├── sfu/
├── worker/
├── deps/            # 源码依赖（不含各 deps 下的 build/ 目录）
└── release/         # 预编译库
    ├── include/
    ├── lib/
    └── lib64/
```

> ⚠️ `deps/openssl` 只在 Win32 分支被引用，Linux 构建可以完全省略（约 526MB）。
> 各 `deps/*/build/` 目录同样是构建产物，可以全部排除。

## 三、编译

```bash
cd mediasoup-server
mkdir -p build && cd build

cmake -DCMAKE_INSTALL_PREFIX=$(dirname $PWD)/release \
      -DCMAKE_BUILD_TYPE=RELEASE \
      -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
      -DCMAKE_C_COMPILER=/usr/bin/gcc \
      -DCMAKE_CXX_COMPILER=/usr/bin/g++ \
      ..

make -j$(nproc)
```

产物：`build/bin/sfu`

### 为什么要 `CMAKE_POLICY_VERSION_MINIMUM=3.5`

根 CMakeLists 声明 `cmake_minimum_required(VERSION 3.5)`，cmake 4.x 已不再支持
低于 3.5 的策略版本，不加此参数会直接报错退出。

## 四、配置

`sfu` 固定读取**当前工作目录**下的 `./config.json`，不支持 `--conf` 参数。

配置中所有 IP 必须改成云机公网 IP。**注意有 4 处**，漏改任何一处都会导致启动即崩溃：

| 位置 | `ip` | `announcedAddress` |
|---|---|---|
| `domain` | — | 公网 IP |
| `https.listenIp` | `0.0.0.0` | — |
| `mediasoup.webRtcServerOptions.listenInfos[*]` | `0.0.0.0` | 公网 IP |
| `mediasoup.webRtcTransportOptions.listenInfos[*]` | `0.0.0.0` | 公网 IP |
| `mediasoup.plainTransportOptions.listenInfo` | `0.0.0.0` | 公网 IP |

`ip` 是监听地址（应为 `0.0.0.0`），`announcedAddress` 是告诉客户端连接的地址
（必须是公网 IP）。

> ⚠️ **最常见的崩溃原因**：`webRtcServerOptions` 里的 `ip` 还写着一个本机不存在的
> 内网地址，启动时会报：
> ```
> uv_udp_bind() failed [protocol:udp, ip:'192.168.1.10', port:44447]: address not available
> ```
> 随后进程 SIGABRT 退出。这个错误看起来像配置问题，但表现是崩溃，容易误判为代码 bug。

### TLS 证书

```bash
cd sfu/cert
openssl req -x509 -newkey rsa:2048 -nodes -keyout key.pem -out cert.pem -days 3650 \
  -subj "/CN=<公网IP>" \
  -addext "subjectAltName=IP:<公网IP>,DNS:localhost,IP:127.0.0.1"
```

`config.json` 中 `https.tls.cert/key` 与 `workerSettings.dtlsCertificateFile/dtlsPrivateKeyFile`
都要指向这两份文件。

自签证书需要客户端跳过校验，或把 `cert.pem` 导入客户端信任列表。

## 五、启动

```bash
cd mediasoup-server/sfu        # config.json 所在目录
../build/bin/sfu
```

默认日志写到当前目录 `sfu.log`，可用环境变量覆盖：

| 变量 | 默认值 | 说明 |
|---|---|---|
| `SRV_LOG_FILE` | `sfu.log` | 日志路径 |
| `SRV_LOG_LEVEL` | `INFO` | debug / info / warn / error |
| `SRV_LOG_MAX_BYTES` | 50MB | 单文件上限 |
| `SRV_LOG_BACKUPS` | 3 | 轮转保留份数 |

后台运行：

```bash
nohup ../build/bin/sfu > /tmp/sfu.out 2>&1 &
```

## 六、验证

### 端口

```bash
ss -tulnp | grep -E '4443|44447'
```

应看到 4443 TCP LISTEN、44447 TCP LISTEN、44447 UDP UNCONN。

### WebSocket 握手（从外部机器执行）

```bash
curl -sk -i --http1.1 \
  -H "Connection: Upgrade" -H "Upgrade: websocket" \
  -H "Sec-WebSocket-Version: 13" \
  -H "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==" \
  -H "Sec-WebSocket-Protocol: protoo" \
  "https://<公网IP>:4443/?roomId=1&peerId=test"
```

期望返回 `HTTP/1.1 101 Switching Protocols`。若超时说明安全组未放通；
若返回 301 说明 `domain` 配置与实际请求的主机名不一致。

## 七、已知编译问题

### 1. `hash function must be copy constructible` / `basic_string 不完整类型`

`sfu/src/rooms/video_producer_quality_controller.hpp` 只 include 了 `<mutex>`，
依赖旧版 libstdc++ 间接引入 `<string>`。gcc 13+ 不再隐式引入，需要显式添加：

```cpp
#include <string>
```

### 2. `No rule to make target '.../build/RELEASE/libwebrtc.a'`

Windows 下 `make` 把归档文件输出到 `build/RELEASE/`，Linux 的 Makefile 生成器
输出到 `build/bin/`。`sfu/CMakeLists.txt` 的 Linux 分支已改为自动探测
`bin` / `${CMAKE_BUILD_TYPE}` / `RELEASE` 三种可能路径。

### 3. `No CMAKE_CXX_COMPILER could be found`

只装了 `gcc` 没装 `g++`。安装 `g++` 即可。

## 八、客户端连接

客户端服务地址配置为：

```
wss://<公网IP>:4443
```

<details>
<summary>历史部署记录（49.234.199.218）</summary>

- 系统：Ubuntu 26.04 LTS / glibc 2.43 / gcc 15.2
- 规格：2 核 / 1.9GB
- 编译耗时：约 25 分钟（make -j2）
- 产物：`build/bin/sfu`，213MB（含调试符号）
- 启动后监听：4443 TCP、44447 TCP/UDP

</details>
