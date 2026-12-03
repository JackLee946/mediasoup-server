/************************************************************************
* @FileName: caption_session.hpp
* @Description: Live captions — pipe each audio Producer to an ASR worker
*               (FunASR / mock), then broadcast results to caption subscribers.
*************************************************************************/
#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cstdio>
#include <sys/types.h>
#endif

namespace srv {
    class IProducerController;
    class IRouterController;
    class ITransportController;
}

namespace sfu {

struct CaptionResult {
    std::string peerId;
    std::string displayName;
    std::string text;
    bool isFinal{false};
    std::string lang;
};

struct CaptionStream {
    std::string peerId;
    std::string displayName;
    std::string producerId;
    int localPort{0};
    int rtcpPort{0};
    uint8_t payloadType{0};
    uint32_t clockRate{0};
    uint8_t channels{0};
    uint32_t ssrc{0};
    std::string mimeType;
    std::string sdpPath;
    std::shared_ptr<srv::ITransportController> plainTransport;
};

using CaptionResultCallback = std::function<void(const CaptionResult&)>;

class CaptionSession : public std::enable_shared_from_this<CaptionSession> {
public:
    CaptionSession(const std::shared_ptr<srv::IRouterController>& router,
                   const std::string& roomId);
    ~CaptionSession();

    bool enabled() const { return _enabled.load(); }
    std::string language() const;

    void setResultCallback(CaptionResultCallback cb);

    void addSubscriber(const std::string& peerId);
    void removeSubscriber(const std::string& peerId);
    bool hasSubscribers() const;
    std::unordered_set<std::string> subscribers() const;

    void setLanguage(const std::string& lang); // "zh" | "en" | "auto"

    bool start();
    void stop();

    bool addAudioProducer(const std::string& peerId,
                          const std::string& displayName,
                          const std::shared_ptr<srv::IProducerController>& producer);
    void removeProducer(const std::string& producerId);
    void removePeer(const std::string& peerId);

private:
    bool ensureWorkerLocked();
    void stopProcessLocked();
    void stopWorkerLocked();
    bool createPlainTransportForProducer(const std::shared_ptr<srv::IProducerController>& producer,
                                         CaptionStream& outStream);
    std::string writeSdpFile(const CaptionStream& s) const;
    bool writeWorkerJson(const std::string& jsonLine);
    void readerLoop();

private:
    std::shared_ptr<srv::IRouterController> _router;
    std::string _roomId;

    mutable std::mutex _mutex;
    std::atomic_bool _enabled{false};
    std::string _lang{"zh"};
    std::unordered_set<std::string> _subscribers;
    std::unordered_map<std::string, CaptionStream> _streamsByProducer;
    CaptionResultCallback _callback;

    std::thread _readerThread;
    std::atomic_bool _readerRunning{false};

#ifdef _WIN32
    HANDLE _proc{nullptr};
    HANDLE _stdinWrite{nullptr};
    HANDLE _stdoutRead{nullptr};
#else
    pid_t _workerPid{-1};
    int _stdinWrite{-1};
    int _stdoutRead{-1};
#endif

    static std::atomic<int> _nextPort;
    // ffmpeg 接收端口（SDP 声明 + connect 目标），须与 PlainTransport 的
    // listen 端口段（_nextPort）分离：worker 已绑定自己的 listen 端口，
    // 若把 ffmpeg 也指向同端口会形成自发自收，ffmpeg 永远收不到 RTP。
    static std::atomic<int> _nextOutPort;
};

} // namespace sfu
