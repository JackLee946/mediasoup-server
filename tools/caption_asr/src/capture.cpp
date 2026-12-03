/************************************************************************
* @FileName: capture.cpp
* @Desc    : SDP 解析 / RTP 接收 / opus 解码 / 能量 VAD 切分
*
* VAD 参数与 python 版 caption_asr_worker._run_sensevoice 完全一致：
*   SLICE_MAX=6.0   连续说话最长切片
*   SILENCE_CUT=0.40 说话结束的静音判定
*   MIN_SPEECH=0.20 有效语音最短时长（短于丢弃）
*   RMS_THR=0.008   有声/静音能量阈值
*   MAX_IDLE_DROP=1.0 纯静音超过此值丢弃缓冲
*************************************************************************/

#include "capture.h"

#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>

#include <opus/opus.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
#else
#include <arpa/inet.h>
#include <cerrno>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

#include "log.h"
#include "sherpa-onnx/c-api/c-api.h"

namespace cap {

namespace {

// ---- VAD 常量（与 python 版一致）----
constexpr double kSliceMax    = 6.0;
constexpr double kSilenceCut  = 0.40;
constexpr double kMinSpeech   = 0.20;
constexpr double kRmsThr      = 0.008;
constexpr double kMaxIdleDrop = 1.0;

constexpr int kOutSampleRate = 16000;
constexpr int kOutChannels   = 1;
// opus 单包最长 120ms（请求 16k 时理论最大输出 1920 样本，留足余量）
constexpr int kPcmBufSamples = 5760;

} // namespace

bool parseSdpFile(const std::string& path, SdpAudioInfo& out)
{
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        logf("open sdp failed: %s", path.c_str());
        return false;
    }
    std::string line;
    while (std::getline(f, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n'))
            line.pop_back();
        if (line.rfind("m=audio ", 0) == 0) {
            out.rtcpPort = 0;
            out.rtpPort = std::atoi(line.c_str() + 8);
        } else if (line.rfind("a=rtcp:", 0) == 0) {
            out.rtcpPort = std::atoi(line.c_str() + 7);
        } else if (line.rfind("a=rtpmap:", 0) == 0) {
            // a=rtpmap:<pt> <codec>/<clock>[/<ch>]
            const char* p = line.c_str() + 9;
            out.payloadType = std::atoi(p);
            const char* sp = std::strchr(p, ' ');
            if (sp) {
                const char* cs = sp + 1;
                const char* slash = std::strchr(cs, '/');
                if (slash) {
                    out.codec.assign(cs, slash - cs);
                    out.clockRate = std::atoi(slash + 1);
                    const char* slash2 = std::strchr(slash + 1, '/');
                    if (slash2)
                        out.channels = std::atoi(slash2 + 1);
                } else {
                    out.codec = cs;
                }
            }
        } else if (line.rfind("a=ssrc:", 0) == 0) {
            out.ssrc = static_cast<uint32_t>(std::strtoull(line.c_str() + 7, nullptr, 10));
        }
    }
    if (out.rtpPort <= 0 || out.payloadType < 0) {
        logf("sdp missing m=audio port or rtpmap pt: %s", path.c_str());
        return false;
    }
    if (out.codec.empty())
        out.codec = "opus";
    // 大小写归一
    for (auto& c : out.codec)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return true;
}

namespace {

struct RtpView
{
    const uint8_t* payload = nullptr;
    size_t payloadLen = 0;
    uint8_t pt = 0;
    uint16_t seq = 0;
    uint32_t ssrc = 0;
    uint32_t timestamp = 0;
    bool valid = false;
};

// RFC 3550 固定头 + CSRC + 扩展跳过 + padding 裁剪
RtpView parseRtp(const uint8_t* p, size_t n)
{
    RtpView v;
    if (n < 12) return v;
    if ((p[0] >> 6) != 2) return v; // version
    bool pad = (p[0] >> 5) & 1;
    bool ext = (p[0] >> 4) & 1;
    size_t cc = p[0] & 0x0F;
    v.pt = p[1] & 0x7F;
    v.seq = static_cast<uint16_t>((p[2] << 8) | p[3]);
    v.timestamp = (static_cast<uint32_t>(p[4]) << 24) | (static_cast<uint32_t>(p[5]) << 16) |
                  (static_cast<uint32_t>(p[6]) << 8) | p[7];
    v.ssrc = (static_cast<uint32_t>(p[8]) << 24) | (static_cast<uint32_t>(p[9]) << 16) |
             (static_cast<uint32_t>(p[10]) << 8) | p[11];

    size_t off = 12 + 4 * cc;
    if (ext) {
        if (n < off + 4) return v;
        size_t extLen = (static_cast<size_t>(p[off + 2]) << 8) | p[off + 3]; // 32bit words
        off += 4 + 4 * extLen;
    }
    if (n < off) return v;
    size_t len = n - off;
    if (pad) {
        if (len == 0 || p[n - 1] > len) return v;
        len -= p[n - 1];
    }
    v.payload = p + off;
    v.payloadLen = len;
    v.valid = true;
    return v;
}

} // namespace

bool RtpCapture::start(const SdpAudioInfo& info, SliceHandler onSlice,
                       const std::string& vadModel, std::string& errMsg)
{
    info_ = info;
    onSlice_ = std::move(onSlice);

#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        errMsg = "WSAStartup failed";
        return false;
    }
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) {
        errMsg = "socket failed err=" + std::to_string(WSAGetLastError());
        WSACleanup();
        return false;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(info_.rtpPort));
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        errMsg = "bind " + std::to_string(info_.rtpPort) + " failed err=" + std::to_string(WSAGetLastError());
        closesocket(s);
        WSACleanup();
        return false;
    }
    // 500ms 超时轮询停止标志
    DWORD tmo = 500;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tmo), sizeof(tmo));
    // 收包缓冲加大，避免识别高峰期丢包
    DWORD rcvBuf = 512 * 1024;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcvBuf), sizeof(rcvBuf));
    socket_ = static_cast<uintptr_t>(s);
#else
    int s = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) {
        errMsg = "socket failed err=" + std::to_string(errno);
        return false;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(info_.rtpPort));
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        errMsg = "bind " + std::to_string(info_.rtpPort) + " failed err=" + std::to_string(errno);
        ::close(s);
        return false;
    }
    // 500ms 超时轮询停止标志
    timeval tmo{};
    tmo.tv_sec = 0;
    tmo.tv_usec = 500 * 1000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tmo, sizeof(tmo));
    // 收包缓冲加大，避免识别高峰期丢包
    int rcvBuf = 512 * 1024;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, &rcvBuf, sizeof(rcvBuf));
    socket_ = static_cast<uintptr_t>(s);
#endif

    // silero VAD 模型存在则启用神经网络切分（抗噪）；否则回退能量 RMS
    if (!vadModel.empty()) {
        std::error_code ec;
        if (std::filesystem::is_regular_file(vadModel, ec)) {
            SherpaOnnxVadModelConfig cfg;
            memset(&cfg, 0, sizeof(cfg));
            cfg.silero_vad.model = vadModel.c_str();
            cfg.silero_vad.threshold = 0.5f;
            cfg.silero_vad.min_silence_duration = static_cast<float>(kSilenceCut); // 0.40 与 python 版一致
            cfg.silero_vad.min_speech_duration = static_cast<float>(kMinSpeech);   // 0.20
            cfg.silero_vad.max_speech_duration = static_cast<float>(kSliceMax);    // 6.0
            cfg.silero_vad.window_size = 512;
            cfg.sample_rate = kOutSampleRate;
            cfg.num_threads = 1;
            cfg.provider = "cpu";
            cfg.debug = 0;
            vad_ = const_cast<void*>(reinterpret_cast<const void*>(
                SherpaOnnxCreateVoiceActivityDetector(&cfg, 30.0f)));
            if (!vad_)
                logf("silero vad create failed; fallback to energy vad");
            else
                logf("silero vad enabled model=%s", vadModel.c_str());
        } else {
            logf("vad model not found (%s); fallback to energy vad", vadModel.c_str());
        }
    }

    thread_ = std::thread([this]() { recvLoop(); });
    logf("rtp capture start port=%d pt=%d codec=%s/%d/%d ssrc=%u",
         info_.rtpPort, info_.payloadType, info_.codec.c_str(),
         info_.clockRate, info_.channels, static_cast<unsigned>(info_.ssrc));
    return true;
}

void RtpCapture::stop()
{
    if (stopping_.exchange(true))
        return;
    if (thread_.joinable())
        thread_.join();
    if (vad_) {
        SherpaOnnxDestroyVoiceActivityDetector(
            reinterpret_cast<const SherpaOnnxVoiceActivityDetector*>(vad_));
        vad_ = nullptr;
    }
#ifdef _WIN32
    if (socket_ != ~0ull) {
        closesocket(static_cast<SOCKET>(socket_));
        socket_ = ~0ull;
        WSACleanup();
    }
#else
    if (socket_ != static_cast<uintptr_t>(~0ull)) {
        ::close(static_cast<int>(socket_));
        socket_ = static_cast<uintptr_t>(~0ull);
    }
#endif
}

void RtpCapture::drainVadSegments()
{
    if (!vad_ || !onSlice_)
        return;
    auto* vad = reinterpret_cast<const SherpaOnnxVoiceActivityDetector*>(vad_);
    while (!SherpaOnnxVoiceActivityDetectorEmpty(vad)) {
        const SherpaOnnxSpeechSegment* seg = SherpaOnnxVoiceActivityDetectorFront(vad);
        if (!seg)
            break;
        // <0.1s 丢弃，与 python 版一致
        if (seg->samples && seg->n >= 1600) {
            std::vector<float> slice(seg->samples, seg->samples + seg->n);
            onSlice_(std::move(slice));
        }
        SherpaOnnxDestroySpeechSegment(seg);
        SherpaOnnxVoiceActivityDetectorPop(vad);
    }
}

void RtpCapture::recvLoop()
{
    OpusDecoder* dec = opus_decoder_create(kOutSampleRate, kOutChannels, nullptr);
    if (!dec) {
        logf("opus_decoder_create failed");
        return;
    }
    // 解码器请求 16k/mono：libopus 内部完成下混与重采样

    std::vector<float> buf;      // 当前切片缓冲（16k mono float）
    double elapsed = 0.0;
    double speechSecs = 0.0;
    double silenceSecs = 0.0;
    bool hasSpeech = false;

    std::vector<int16_t> pcm(kPcmBufSamples);
    std::vector<uint8_t> pkt(4096);

    auto submit = [&]() {
        if (buf.size() < 1600) { // <0.1s 与 python 一致
            buf.clear();
            return;
        }
        if (!onSlice_) {
            buf.clear();
            return;
        }
        onSlice_(std::move(buf));
        buf.clear();
    };

    sockaddr_in from{};
    while (!stopping_.load(std::memory_order_relaxed)) {
        int n = 0;
#ifdef _WIN32
        int fromLen = sizeof(from);
        n = recvfrom(static_cast<SOCKET>(socket_), reinterpret_cast<char*>(pkt.data()),
                     static_cast<int>(pkt.size()), 0, reinterpret_cast<sockaddr*>(&from), &fromLen);
        if (n <= 0) {
            int err = WSAGetLastError();
            if (err == WSAETIMEDOUT || err == WSAEWOULDBLOCK)
                continue;
            logf("recvfrom failed err=%d", err);
            break;
        }
#else
        socklen_t fromLen = sizeof(from);
        ssize_t got = ::recvfrom(static_cast<int>(socket_), pkt.data(), pkt.size(), 0,
                                 reinterpret_cast<sockaddr*>(&from), &fromLen);
        if (got < 0) {
            // SO_RCVTIMEO 超时或信号中断：继续轮询停止标志
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
                continue;
            logf("recvfrom failed err=%d", errno);
            break;
        }
        n = static_cast<int>(got);
#endif
        if (n < 12)
            continue;

        RtpView r = parseRtp(pkt.data(), static_cast<size_t>(n));
        if (!r.valid || r.payloadLen == 0)
            continue;
        if (info_.payloadType >= 0 && r.pt != static_cast<uint8_t>(info_.payloadType))
            continue;
        if (info_.ssrc != 0 && r.ssrc != info_.ssrc)
            continue;

        int samples = opus_decode(dec, r.payload, static_cast<opus_int32>(r.payloadLen),
                                  pcm.data(), kPcmBufSamples, 0);
        if (samples <= 0) {
            logf("opus_decode failed %d (payload %zu)", samples, r.payloadLen);
            continue;
        }

        if (vad_) {
            // silero VAD 切分：喂入解码样本（内部按 512 样本窗口推理）
            std::vector<float> chunk(static_cast<size_t>(samples));
            for (int i = 0; i < samples; ++i)
                chunk[static_cast<size_t>(i)] =
                    static_cast<float>(pcm[static_cast<size_t>(i)]) / 32768.0f;
            SherpaOnnxVoiceActivityDetectorAcceptWaveform(
                reinterpret_cast<const SherpaOnnxVoiceActivityDetector*>(vad_),
                chunk.data(), samples);
            drainVadSegments();
            continue;
        }

        double dur = samples / static_cast<double>(kOutSampleRate);

        // RMS 能量（与 python 一致：s/32768 后求均方根）
        double sum = 0.0;
        for (int i = 0; i < samples; ++i) {
            double s = pcm[static_cast<size_t>(i)] / 32768.0;
            sum += s * s;
            buf.push_back(static_cast<float>(s));
        }
        double rms = std::sqrt(sum / samples);
        elapsed += dur;
        if (rms > kRmsThr) {
            speechSecs += dur;
            silenceSecs = 0.0;
            hasSpeech = true;
        } else {
            silenceSecs += dur;
        }

        if (!hasSpeech) {
            if (elapsed >= kMaxIdleDrop) {
                buf.clear();
                elapsed = 0.0;
            }
            continue;
        }
        if (silenceSecs >= kSilenceCut) {
            if (speechSecs >= kMinSpeech)
                submit();
            else
                buf.clear();
            elapsed = 0.0;
            speechSecs = 0.0;
            silenceSecs = 0.0;
            hasSpeech = false;
        } else if (elapsed >= kSliceMax) {
            submit();
            elapsed = 0.0;
            speechSecs = 0.0;
            silenceSecs = 0.0;
            hasSpeech = false;
        }
    }

    // 退出时丢弃未完成的缓冲（与 python stop 行为一致）
    opus_decoder_destroy(dec);
    logf("rtp capture exit port=%d", info_.rtpPort);
}

} // namespace cap
