#pragma once
/************************************************************************
* @FileName: recording_session.hpp
* @Description: 商业化扩展 - 服务端录制会话
*
* 设计（已对照 controller/ 下真实接口核实）：
*   1. 为每个待录制 Producer 在 PlainTransport 上创建 pipe Consumer
*      （ConsumerOptions.pipe = true，用 router 自身 rtpCapabilities）。
*   2. PlainTransport 监听 127.0.0.1 本地端口，comedia=false，enableSrtp=false。
*   3. 生成 SDP 文件（含 payloadType/clockRate/ssrc），通过
*      `-protocol_whitelist file,udp,rtp -i input.sdp` 驱动 FFmpeg。
*
* 已知局限：
*   - enableSrtp=false，仅适合本机回环录制场景。
*   - 多路视频混流用 hstack，超过 4 路建议改用 xstack。
*   - 多路视频 + 多路音频同时存在时 filter_complex 需手动合并，
*     见 buildFfmpegCommand 中的 TODO 注释。
*************************************************************************/

#include <string>
#include <vector>
#include <memory>
#include <mutex>
#include <cstdio>
#include <atomic>

namespace srv {
    class IProducerController;
    class IRouterController;
    class ITransportController;
}

namespace sfu {

struct RecordingResult {
    std::string fileUrl;
    int64_t     durationSec{0};
    bool        success{false};
    std::string error;
};

struct RecordingStream {
    std::string kind;
    std::string producerId;
    int         localPort{0};
    int         rtcpPort{0};
    uint8_t     payloadType{0};
    uint32_t    clockRate{0};
    uint8_t     channels{0};
    uint32_t    ssrc{0};
    std::string mimeType;
    std::shared_ptr<srv::ITransportController> plainTransport;
};

class RecordingSession : public std::enable_shared_from_this<RecordingSession> {
public:
    RecordingSession(const std::shared_ptr<srv::IRouterController>& router,
                      const std::string& roomId,
                      const std::string& layout,
                      const std::string& format,
                      const std::string& storagePath);

    ~RecordingSession();

    bool isRunning() const { return _running; }

    bool addProducer(const std::shared_ptr<srv::IProducerController>& producer);

    bool start();

    RecordingResult stop();

private:
    bool createPlainTransportForProducer(const std::shared_ptr<srv::IProducerController>& producer,
                                          RecordingStream& outStream);

    std::string buildSdpMediaSection(const RecordingStream& s) const;
    std::string writeSdpFile() const;
    std::string buildFfmpegCommand(const std::string& sdpPath) const;

private:
    std::shared_ptr<srv::IRouterController> _router;
    std::string _roomId;
    std::string _layout;
    std::string _format;
    std::string _storagePath;
    std::string _outputFile;
    std::string _sdpFile;

    int64_t _startTime{0};
    std::atomic_bool _running{false};
    FILE* _ffmpegPipe{nullptr};

    mutable std::mutex _streamsMutex;
    std::vector<RecordingStream> _streams;

    static std::atomic<int> _nextPort;
};

} // namespace sfu
