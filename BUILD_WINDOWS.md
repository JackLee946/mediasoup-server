# Windows 构建与维护手册

> 适用仓库：`E:\git\RTC\mediasoup-server`
> 覆盖：主 SFU 解决方案（worker / controller / sfu）+ 语音转文字引擎（caption_asr）+ OpenSSL

---

## 1. 环境与依赖

| 组件 | 版本 / 路径 | 说明 |
|------|-------------|------|
| Visual Studio | 2019 Professional | 工具集 v142；生成器 `Visual Studio 16 2019` |
| CMake | ≥ 3.20（本机 3.26.2） | 主工程与 ASR 工程各一套 build 目录 |
| OpenSSL | **3.0.1**，`C:\Program Files\OpenSSL-Win64` | 只支持 3.x，见第 4 节 |
| Windows SDK | 10.x | VS 安装自带 |
| 模型目录 | `E:\git\sherpa-local\models` | `sensevoice`、`punctuation-zh-en`、`silero_vad.onnx` |
| ffmpeg | `D:\ffmpeg\ffmpeg.exe` | 仅联调/冒烟测试用，服务运行时不依赖 |
| Python venv | `E:\git\sherpa-local\.venv` | 仅 Python 版 worker 回退时使用 |

VS 安装路径固定为 `C:\Program Files (x86)\Microsoft Visual Studio\2019\Professional`。
本机 `vswhere` 实例注册损坏，配置时必须显式传 `CMAKE_GENERATOR_INSTANCE`。

---

## 2. 目录速览

```
mediasoup-server/
├─ CMakeLists.txt          主工程：deps/* + worker + controller + sfu
├─ vc2019/                 主工程生成目录（VS 解决方案）+ bin/Release 产物
├─ sfu/                    SFU 业务（房间/Peer/字幕会话），cert/ 下为证书
├─ worker/                 mediasoup worker（进程内运行）
├─ controller/             worker 通道、transport / producer / consumer 控制
├─ deps/                   第三方（libuv、libsrtp、usrsctp、oatpp、abseil、libwebrtc、openssl 头、json…）
├─ tools/caption_asr/      语音转文字引擎（已并入主解决方案的子工程）
│  ├─ src/                 main / capture / asr_engine / text_clean
│  └─ deps/                opus-1.5.2.tar.gz、sherpa-onnx-win-x64、sherpa-api
├─ install/                Linux 部署脚本与配置样例
└─ DEPLOY_LINUX.md         云端部署说明
```

---

## 3. 完整构建步骤

### 3.1 主解决方案 —— 配置

```powershell
cd E:\git\RTC\mediasoup-server
cmake -S . -B vc2019 -G "Visual Studio 16 2019" -A x64 `
  -DOPENSSL_ROOT_DIR="C:\Program Files\OpenSSL-Win64" `
  -DCMAKE_GENERATOR_INSTANCE="C:\Program Files (x86)\Microsoft Visual Studio\2019\Professional"
```

- 首次配置约 3~4 分钟（会做大量依赖探测），**务必等到输出 `Generating done` 与新 `vc2019\CMakeCache.txt` 生成后再编译**。
- 若改了依赖或 `CMakeLists.txt`，重复执行本命令即可（增量配置只需数秒）。

### 3.2 主解决方案 —— 编译

```powershell
& 'C:\Program Files (x86)\Microsoft Visual Studio\2019\Professional\MSBuild\Current\Bin\MSBuild.exe' `
  vc2019\mediasoup-server.sln /p:Configuration=Release /p:Platform=x64 /m /nodeReuse:false
```

- 产物：`vc2019\bin\Release\sfu.exe`（worker / controller 为静态库，不单独出 exe）。
- 首次全量编译较慢（含 libwebrtc、abseil 等），增量编译只重编改动文件。
- 加 `/nodeReuse:false` 避免残留 MSBuild 节点影响后续构建。

### 3.3 语音转文字引擎（已并入主解决方案）

`tools/caption_asr` 已通过根 `CMakeLists.txt` 的 `add_subdirectory(tools/caption_asr)`（`WIN32` 条件下）
并入主解决方案，**3.1 / 3.2 一步即可同时编出** `sfu.exe` 与 `caption_asr.exe`，无需单独配置。

> 单独编译（仅调试 ASR 时可选用，与主解决方案互不干扰）：
>
> ```powershell
> cmake -S tools/caption_asr -B tools/caption_asr/build -G "Visual Studio 16 2019" -A x64 `
>   -DCMAKE_GENERATOR_INSTANCE="C:\Program Files (x86)\Microsoft Visual Studio\2019\Professional" `
>   -DOUTPUT_DIR="E:/git/RTC/mediasoup-server/vc2019/bin/Release"
> cmake --build tools/caption_asr/build --config Release
> ```

产物与自动拷贝（CMakeLists POST_BUILD）：

| 文件 | 来源 |
|------|------|
| `caption_asr.exe` | 本工程 4 个 cpp |
| `sherpa-onnx-c-api.dll` | `deps/sherpa-onnx-win-x64/lib` |
| `onnxruntime.dll` | 同上 |
| `onnxruntime_providers_shared.dll` | 同上 |

依赖要点：

- **opus 1.5.2**：`deps/opus-1.5.2.tar.gz`，CMake 首次配置自动解压并静态编译（`OPUS_*` 全部关闭）。
- **sherpa-onnx**：使用 **shared MD 包 v1.13.8**（`sherpa-onnx-v1.13.8-win-x64-shared-MD-Release-no-tts`）。
  不要换 static 包：其 onnxruntime.lib 由 VS2022 工具集编译，`__std_*` 符号与 VS2019 STL 冲突（LNK2019）。
- **c-api.h**：包内不含头文件，vendored 于 `deps/sherpa-api`（对应 tag v1.13.8）。
- 编译选项：`/utf-8`、`MultithreadedDLL`（与预编译包 MD 一致）。

---

## 4. OpenSSL 说明（重点）

1. **只支持 OpenSSL 3.x**。使用 1.1.1 会因缺少 `EVP_PKEY_Q_keygen`、`SSL_get1_peer_certificate` 等 API 产生 LNK2019。
2. 头文件来自仓库：`deps/openssl/include` + `deps/openssl/generated-config/archs/VC-WIN64A/no-asm/include`；
   库来自系统安装 `C:\Program Files\OpenSSL-Win64`（根 `CMakeLists.txt` 第 106~130 行按此顺序探测：
   `lib/VC` → `lib` → `lib/VC/x64/MD` → `lib/VC/x64/MT`）。
3. `sfu/CMakeLists.txt` **有意链接** `deps/openssl/ms/applink.c`（第 58~63 行），用于桥接 MSVCRT 文件句柄。
   因此二进制中出现 `OPENSSL_Applink` 符号属正常现象，**不是** OpenSSL 1.1.1 混用。
4. `libsrtp` 必须 `ENABLE_OPENSSL=ON`，否则 SRTP 无法使用 AES_256_GCM / AES_128_GCM（DTLS-SRTP 首选套件）。
5. **运行期依赖 DLL**：`libssl-3-x64.dll`、`libcrypto-3-x64.dll`。
   本机它们在 `C:\Windows\SYSTEM32`；部署到其他机器时请放到 `sfu.exe` 同目录或加入 PATH，否则启动即失败。
6. 证书：`sfu/cert/test_cert.crt` / `test_key.pem`，`config.json` 中以**绝对路径**引用（含 `dtlsCertificateFile` /
   `dtlsPrivateKeyFile`）。证书过期会导致 DTLS 握手超时、客户端连不上；换目录迁移后需同步改路径。

---

## 5. 语音转文字模块（caption_asr）

### 5.1 链路

```
客户端麦克风 → WebRTC/Opus → SFU audio Producer
    → enableCaptions 信令 → Room 创建 CaptionSession
    → PlainTransport 把 RTP pipe 到本机 UDP 端口 + 写 SDP 文件
    → caption_asr.exe: 收 RTP → Opus 解码(16k 单声道) → silero VAD 切句
                        → SenseVoice 识别 → 中文标点 → stdout 输出 JSON 行
    → CaptionSession 广播 → 客户端字幕条
```

### 5.2 进程协议（stdin / stdout）

- 输入（每行 JSON）：`config{lang,asrUrl,ffmpeg,mock,engine}` / `add{peerId,displayName,sdpPath}` /
  `remove{peerId}` / `setLang{lang}` / `quit`
- 输出（每行 JSON）：`{peerId, displayName, text, isFinal, lang}`
- stderr：自由格式日志，sfu 会重定向到 `%TEMP%\caption_worker.log`

### 5.3 环境变量

| 变量 | 默认值 | 说明 |
|------|--------|------|
| `CAPTION_MOCK` | **`1`** | **默认是假字幕**；真实识别必须设为 `0` |
| `CAPTION_ENGINE` | `funasr` | C++ worker 仅支持 mock / sensevoice，其他值自动回退 sensevoice |
| `CAPTION_ASR_EXE` | 自动探测 | 指向 `caption_asr.exe`；设为 `python` 强制走 Python 脚本（回滚用） |
| `CAPTION_SENSEVOICE_MODEL` | `E:\git\sherpa-local\models\sensevoice` | 含 `model.int8.onnx` + `tokens.txt` |
| `CAPTION_SHERPA_PUNCT` | `E:\git\sherpa-local\models\punctuation-zh-en` | 中文标点模型（可选） |
| `CAPTION_SILERO_VAD` | `E:\git\sherpa-local\models\silero_vad.onnx` | 设为 `none` 关闭，回退能量 VAD |
| `CAPTION_NUM_THREADS` | `4` | 识别线程数 |
| `CAPTION_PYTHON` / `CAPTION_WORKER` | `python` / 相对路径 | 仅 Python 版 worker 使用 |

### 5.4 行为要点

- SenseVoice `language=""` **自动语种**（中/英/粤/日/韩）；`lang` 字段只是客户端请求的标记，不影响识别。
- 标点只对**含中文**的文本追加；英文保持无标点（避免全角标点）。
- 回退 mock 的三种情况：`CAPTION_MOCK=1`、`add` 未带 `sdpPath`、模型加载失败（日志会打印 `fallback to mock`）。
- `isFinal:false` 为说话中的临时结果，`true` 为句子定稿。

---

## 6. 运行与验证

### 6.1 启动（真实识别）

```powershell
# 只需设置一次（用户级，重启后仍生效）
setx CAPTION_MOCK 0
setx CAPTION_ENGINE sensevoice

# 工作目录必须是 vc2019\bin\Release（config.json、证书按此解析）
cd E:\git\RTC\mediasoup-server\vc2019\bin\Release
.\sfu.exe
```

### 6.2 验证项

```powershell
# TLS 探活（预期 CONNECTION ESTABLISHED / TLSv1.3）
& 'C:\Program Files\OpenSSL-Win64\bin\openssl.exe' s_client -connect 127.0.0.1:4443 -brief

# 字幕 worker 日志（客户端开字幕后查看：应为 mock=0、sensevoice engine ready、rtp capture start）
Get-Content "$env:TEMP\caption_worker.log" -Tail 20
```

客户端开字幕的响应中会回带 `lang`；服务端日志出现 `enableCaptions peer=... lang=...` 即信令成功。

---

## 7. 常见问题（踩过的坑）

| 现象 | 原因 | 处理 |
|------|------|------|
| `CL.exe` 报 `Permission denied` / `*.tlog 正由另一进程使用` | 两个 MSBuild 并发编译同一目录 | 结束所有 `MSBuild/cl/link` 后重新编译 |
| `LNK1104: 无法打开文件 sfu.exe` | 服务正在运行，占用了输出文件 | 先停止 `sfu.exe` 再编译 |
| 编译时 CMake 重跑并显示 `Building for: Visual Studio 17 2022`，工程错乱 | 配置还没结束就启动编译（ZERO_CHECK 并发重跑） | 重新执行 3.1 配置，等待 `Generating done` 后再编译 |
| 命令行/Agent 启动的 sfu 几秒后消失 | 进程随父终端任务树被清理 | 用 `Invoke-CimMethod Win32_Process Create` 脱离进程树启动 |
| 字幕内容是固定几句话 | `CAPTION_MOCK` 默认 `1` | `setx CAPTION_MOCK 0` 后重启 sfu |
| 客户端连不上 / DTLS 超时 | 证书过期或 `config.json` 里证书路径指向旧目录 | 重新生成证书并修正路径 |
| 迁移目录后编译出现 LNK2019（OpenSSL 符号） | 误用了 1.1.1 | 用系统 OpenSSL 3.0.1（`OPENSSL_ROOT_DIR`） |
| ASR 引擎链接报 `__std_*` 未解析 | 用了 sherpa-onnx static 包 | 换 shared MD 包 |
| 运行 sfu 提示缺少 `libssl-3-x64.dll` | 目标机无 OpenSSL 运行时 | 拷 DLL 到 exe 同目录或加入 PATH |

---

## 8. 快速重建清单

```powershell
cd E:\git\RTC\mediasoup-server

# 1) 主工程（含 caption_asr 子工程，一次编出 sfu.exe + caption_asr.exe）
cmake -S . -B vc2019 -G "Visual Studio 16 2019" -A x64 `
  -DOPENSSL_ROOT_DIR="C:\Program Files\OpenSSL-Win64" `
  -DCMAKE_GENERATOR_INSTANCE="C:\Program Files (x86)\Microsoft Visual Studio\2019\Professional"
& 'C:\Program Files (x86)\Microsoft Visual Studio\2019\Professional\MSBuild\Current\Bin\MSBuild.exe' `
  vc2019\mediasoup-server.sln /p:Configuration=Release /p:Platform=x64 /m /nodeReuse:false

# 2) 运行（编译前若服务在跑，会因文件占用报 LNK1104，先停掉）
setx CAPTION_MOCK 0
cd vc2019\bin\Release
.\sfu.exe
```
