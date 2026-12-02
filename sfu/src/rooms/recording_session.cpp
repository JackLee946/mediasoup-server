/************************************************************************
* @FileName: recording_session.cpp
* @Description: 商业化扩展 - 服务端录制会话实现
*************************************************************************/

#include "recording_session.hpp"

#include <filesystem>
#include <fstream>
#include <sstream>
#include <ctime>

#include "srv_logger.h"
#include "interface/i_router_controller.h"
#include "interface/i_producer_controller.h"
#include "interface/i_consumer_controller.h"
#include "interface/i_transport_controller.h"
#include "plain_transport_controller.h"
#include "rtp_parameters.h"

namespace sfu {

std::atomic<int> RecordingSession::_nextPort{ 30000 };

RecordingSession::RecordingSession(const std::shared_ptr<srv::IRouterController>& router,
                                    const std::string& roomId,
                                    const std::string& layout,
                                    const std::string& format,
                                    const std::string& storagePath)
    : _router(router)
    , _roomId(roomId)
    , _layout(layout)
    , _format(format)
    , _storagePath(storagePath)
{}

RecordingSession::~RecordingSession()
{
    if (_running) stop();
}

bool RecordingSession::createPlainTransportForProducer(
    const std::shared_ptr<srv::IProducerController>& producer,
    RecordingStream& outStream)
{
    if (!_router || !producer) return false;

    // 端口分配：每路流占用 RTP + RTCP 两个端口
    // 端口段 30000-31999 应在 config.json 中配置，与 WebRTC 端口段错开
    int rtpPort  = _nextPort.fetch_add(2);
    int rtcpPort = rtpPort + 1;

    auto options = std::make_shared<srv::PlainTransportOptions>();
    options->listenInfo.protocol          = "udp";
    options->listenInfo.ip                = "127.0.0.1";
    options->listenInfo.port              = static_cast<uint16_t>(rtpPort);
    options->rtcpListenInfo.protocol      = "udp";
    options->rtcpListenInfo.ip            = "127.0.0.1";
    options->rtcpListenInfo.port          = static_cast<uint16_t>(rtcpPort);
    options->rtcpMux                      = false;
    options->comedia                      = false;
    options->enableSrtp                   = false;

    std::shared_ptr<srv::ITransportController> transport;
    try {
        transport = _router->createPlainTransportController(options);
    } catch (const std::exception& e) {
        SRV_LOGE("RecordingSession[%s]: createPlainTransport failed: %s", _roomId.c_str(), e.what());
        return false;
    }
    if (!transport) {
        SRV_LOGE("RecordingSession[%s]: createPlainTransport returned null", _roomId.c_str());
        return false;
    }

    // connect: 将远端指向自身（FFmpeg 侦听这两个端口读取 RTP）
    auto cp = std::make_shared<srv::ConnectParams>();
    cp->ip       = "127.0.0.1";
    cp->port     = static_cast<uint16_t>(rtpPort);
    cp->rtcpPort = static_cast<uint16_t>(rtcpPort);
    try {
        transport->connect(cp);
    } catch (const std::exception& e) {
        SRV_LOGE("RecordingSession[%s]: plainTransport->connect failed: %s", _roomId.c_str(), e.what());
        transport->close();
        return false;
    }

    // pipe consume：消费 Producer 全部 RTP 流
    auto co = std::make_shared<srv::ConsumerOptions>();
    co->producerId       = producer->id();
    co->rtpCapabilities  = _router->rtpCapabilities();
    co->paused           = false;
    co->pipe             = true;

    std::shared_ptr<srv::IConsumerController> consumer;
    try {
        consumer = transport->consume(co);
    } catch (const std::exception& e) {
        SRV_LOGE("RecordingSession[%s]: consume failed: %s", _roomId.c_str(), e.what());
        transport->close();
        return false;
    }
    if (!consumer) {
        SRV_LOGE("RecordingSession[%s]: consume returned null", _roomId.c_str());
        transport->close();
        return false;
    }

    const auto& rtp = consumer->rtpParameters();
    if (rtp.codecs.empty() || rtp.encodings.empty()) {
        SRV_LOGE("RecordingSession[%s]: consumer rtpParameters empty", _roomId.c_str());
        transport->close();
        return false;
    }

    const auto& codec    = rtp.codecs.front();
    const auto& encoding = rtp.encodings.front();

    outStream.kind         = producer->kind();
    outStream.producerId   = producer->id();
    outStream.localPort    = rtpPort;
    outStream.rtcpPort     = rtcpPort;
    outStream.payloadType  = codec.payloadType;
    outStream.clockRate    = codec.clockRate;
    outStream.channels     = (codec.channels > 0) ? codec.channels : 1;
    outStream.ssrc         = encoding.ssrc;
    outStream.mimeType     = codec.mimeType;
    outStream.plainTransport = transport;

    SRV_LOGI("RecordingSession[%s]: piped producer %s -> 127.0.0.1:%d/%d mime=%s pt=%d ssrc=%u",
             _roomId.c_str(), producer->id().c_str(),
             rtpPort, rtcpPort, codec.mimeType.c_str(),
             (int)codec.payloadType, encoding.ssrc);
    return true;
}

bool RecordingSession::addProducer(const std::shared_ptr<srv::IProducerController>& producer)
{
    if (!producer) return false;
    RecordingStream stream;
    if (!createPlainTransportForProducer(producer, stream)) return false;
    std::lock_guard<std::mutex> lk(_streamsMutex);
    _streams.push_back(std::move(stream));
    return true;
}

std::string RecordingSession::buildSdpMediaSection(const RecordingStream& s) const
{
    // 从 "video/VP8" 截取 "VP8"
    std::string codecName = s.mimeType;
    auto pos = codecName.find('/');
    if (pos != std::string::npos) codecName = codecName.substr(pos + 1);

    std::ostringstream oss;
    oss << "m=" << s.kind << " " << s.localPort << " RTP/AVP " << (int)s.payloadType << "\r\n";
    oss << "c=IN IP4 127.0.0.1\r\n";
    oss << "a=rtcp:" << s.rtcpPort << " IN IP4 127.0.0.1\r\n";
    if (s.kind == "audio") {
        oss << "a=rtpmap:" << (int)s.payloadType << " "
            << codecName << "/" << s.clockRate << "/" << (int)s.channels << "\r\n";
    } else {
        oss << "a=rtpmap:" << (int)s.payloadType << " "
            << codecName << "/" << s.clockRate << "\r\n";
    }
    oss << "a=ssrc:" << s.ssrc << " cname:recording\r\n";
    oss << "a=recvonly\r\n";
    return oss.str();
}

std::string RecordingSession::writeSdpFile() const
{
    std::ostringstream sdp;
    sdp << "v=0\r\n";
    sdp << "o=- 0 0 IN IP4 127.0.0.1\r\n";
    sdp << "s=" << _roomId << "_recording\r\n";
    sdp << "c=IN IP4 127.0.0.1\r\n";
    sdp << "t=0 0\r\n";
    {
        std::lock_guard<std::mutex> lk(_streamsMutex);
        for (const auto& s : _streams) {
            sdp << buildSdpMediaSection(s);
        }
    }
    std::string path = _storagePath + "/" + _roomId + "_" + std::to_string(_startTime) + ".sdp";
    std::ofstream f(path, std::ios::binary);
    f << sdp.str();
    return path;
}

std::string RecordingSession::buildFfmpegCommand(const std::string& sdpPath) const
{
    std::lock_guard<std::mutex> lk(_streamsMutex);

    std::vector<int> vidIdx, audIdx;
    int total = static_cast<int>(_streams.size());
    for (int i = 0; i < total; ++i) {
        if (_streams[i].kind == "video") vidIdx.push_back(i);
        else                              audIdx.push_back(i);
    }

    int vc = static_cast<int>(vidIdx.size());
    int ac = static_cast<int>(audIdx.size());

    // SDP 中 m= 行按 _streams 顺序排列，FFmpeg 按流序号引用
    // 需将全局流序号转换为各自媒体类型的序号（0:v:0, 0:v:1 / 0:a:0, 0:a:1）
    // 由于 SDP 单文件方式，视频流序号=在所有流中排第几个视频，音频同理

    std::string fc;     // filter_complex
    std::string maps;   // -map 参数

    bool needVFilter = (vc >= 2 && _layout == "grid");
    bool needAFilter = (ac >= 2);

    if (needVFilter || needAFilter) {
        fc = " -filter_complex \"";
        if (needVFilter) {
            for (int k = 0; k < vc; ++k) fc += "[0:v:" + std::to_string(k) + "]";
            fc += "hstack=inputs=" + std::to_string(vc) + "[vout]";
        }
        if (needAFilter) {
            if (needVFilter) fc += ";";
            for (int k = 0; k < ac; ++k) fc += "[0:a:" + std::to_string(k) + "]";
            fc += "amix=inputs=" + std::to_string(ac) + "[aout]";
        }
        fc += "\"";
        if (needVFilter) maps += " -map \"[vout]\"";
        else if (vc == 1) maps += " -map 0:v:0";
        if (needAFilter) maps += " -map \"[aout]\"";
        else if (ac == 1) maps += " -map 0:a:0";
    } else {
        if (vc >= 1) maps += " -map 0:v:0";
        if (ac >= 1) maps += " -map 0:a:0";
    }

    std::string codec = (_format == "webm")
        ? " -c:v libvpx-vp9 -b:v 0 -crf 30 -c:a libopus"
        : " -c:v libx264 -preset veryfast -pix_fmt yuv420p -c:a aac -b:a 128k";

    std::ostringstream cmd;
    cmd << "ffmpeg -y -protocol_whitelist file,udp,rtp"
        << " -i \"" << sdpPath << "\""
        << fc << maps << codec
        << " -movflags +faststart"
        << " \"" << _outputFile << "\""
        << " 2>&1";

    return cmd.str();
}

bool RecordingSession::start()
{
    {
        std::lock_guard<std::mutex> lk(_streamsMutex);
        if (_streams.empty()) {
            SRV_LOGE("RecordingSession[%s]: no streams added", _roomId.c_str());
            return false;
        }
    }

    std::error_code ec;
    std::filesystem::create_directories(_storagePath, ec);
    if (ec) {
        SRV_LOGE("RecordingSession[%s]: mkdir failed: %s", _roomId.c_str(), ec.message().c_str());
        return false;
    }

    _startTime  = static_cast<int64_t>(std::time(nullptr));
    _outputFile = _storagePath + "/" + _roomId + "_" + std::to_string(_startTime) + "." + _format;
    _sdpFile    = writeSdpFile();

    auto cmd = buildFfmpegCommand(_sdpFile);
    SRV_LOGI("RecordingSession[%s]: %s", _roomId.c_str(), cmd.c_str());

#ifdef _WIN32
    _ffmpegPipe = _popen(cmd.c_str(), "r");
#else
    _ffmpegPipe = popen(cmd.c_str(), "r");
#endif

    if (!_ffmpegPipe) {
        SRV_LOGE("RecordingSession[%s]: popen failed", _roomId.c_str());
        return false;
    }

    _running = true;
    return true;
}

RecordingResult RecordingSession::stop()
{
    RecordingResult result;
    if (!_running) { result.error = "not running"; return result; }

    _running = false;
    result.durationSec = static_cast<int64_t>(std::time(nullptr)) - _startTime;

    if (_ffmpegPipe) {
#ifdef _WIN32
        _pclose(_ffmpegPipe);
#else
        pclose(_ffmpegPipe);
#endif
        _ffmpegPipe = nullptr;
    }

    {
        std::lock_guard<std::mutex> lk(_streamsMutex);
        for (auto& s : _streams) {
            if (s.plainTransport) s.plainTransport->close();
        }
        _streams.clear();
    }

    result.success = true;
    result.fileUrl = "/recordings/" + _roomId + "_"
                   + std::to_string(_startTime) + "." + _format;

    SRV_LOGI("RecordingSession[%s]: stopped url=%s duration=%llds",
             _roomId.c_str(), result.fileUrl.c_str(), (long long)result.durationSec);
    return result;
}

} // namespace sfu
