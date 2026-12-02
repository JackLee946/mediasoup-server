/************************************************************************
* @FileName: capture.h
* @Desc    : RTP 接收（WinSock）+ opus 解码(16k mono) + VAD 切分
*            替代 python 版的 PyAV/ffmpeg 采集链路
*            切分优先 silero VAD（神经网絡抗噪），模型缺失回退能量 RMS
*************************************************************************/

#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <thread>
#include <vector>

namespace cap {

struct SdpAudioInfo
{
    int rtpPort     = 0;      // m=audio 端口（本地监听）
    int rtcpPort    = 0;      // a=rtcp 端口（不需要，仅记录）
    int payloadType = -1;     // rtpmap 动态 pt
    int clockRate   = 48000;
    int channels    = 2;
    uint32_t ssrc   = 0;
    std::string codec;        // 例: opus
};

// 解析 CaptionSession::writeSdpFile 生成的极简 SDP；失败返回 false
bool parseSdpFile(const std::string& path, SdpAudioInfo& out);

// 一路 peer 的采集会话：UDP 收 RTP → opus 解码 → VAD 切分 → 回调投递切片
class RtpCapture
{
public:
    using SliceHandler = std::function<void(std::vector<float>&& pcm16k)>;

    RtpCapture() = default;
    ~RtpCapture() { stop(); }

    RtpCapture(const RtpCapture&) = delete;
    RtpCapture& operator=(const RtpCapture&) = delete;

    // vadModel: silero_vad.onnx 路径；文件存在则启用 silero VAD 切分，
    // 否则回退能量 RMS 切分（与 python 版行为一致）
    bool start(const SdpAudioInfo& info, SliceHandler onSlice,
               const std::string& vadModel, std::string& errMsg);
    void stop();

private:
    void recvLoop();
    void drainVadSegments();

    SdpAudioInfo info_;
    SliceHandler onSlice_;
    std::atomic<bool> stopping_{ false };
    std::thread thread_;
    uintptr_t socket_ = ~0ull; // SOCKET
    void* vad_ = nullptr;      // SherpaOnnxVoiceActivityDetector（不透明指针）
};

} // namespace cap
