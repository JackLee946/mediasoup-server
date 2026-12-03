/************************************************************************
* @FileName: caption_session.cpp
*************************************************************************/

#include "caption_session.hpp"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <vector>

#ifndef _WIN32
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "nlohmann/json.hpp"
#include "srv_logger.h"
#include "interface/i_router_controller.h"
#include "interface/i_producer_controller.h"
#include "interface/i_consumer_controller.h"
#include "interface/i_transport_controller.h"
#include "plain_transport_controller.h"
#include "rtp_parameters.h"

namespace sfu {

namespace {

std::string envOr(const char* key, const std::string& fallback)
{
#ifdef _WIN32
    char* buf = nullptr;
    size_t len = 0;
    if (_dupenv_s(&buf, &len, key) == 0 && buf) {
        std::string v(buf);
        free(buf);
        if (!v.empty()) return v;
    }
#else
    if (const char* v = std::getenv(key)) {
        if (*v) return std::string(v);
    }
#endif
    return fallback;
}

std::string exeDirHint()
{
#ifdef _WIN32
    char path[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, path, MAX_PATH);
    std::filesystem::path p(path);
    return p.parent_path().string();
#else
    char path[4096] = {};
    ssize_t n = ::readlink("/proc/self/exe", path, sizeof(path) - 1);
    if (n > 0) {
        path[n] = '\0';
        return std::filesystem::path(path).parent_path().string();
    }
    return ".";
#endif
}

} // namespace

std::atomic<int> CaptionSession::_nextPort{ 32000 };
std::atomic<int> CaptionSession::_nextOutPort{ 42000 };

CaptionSession::CaptionSession(const std::shared_ptr<srv::IRouterController>& router,
                               const std::string& roomId)
    : _router(router)
    , _roomId(roomId)
{
}

CaptionSession::~CaptionSession()
{
    stop();
}

std::string CaptionSession::language() const
{
    std::lock_guard<std::mutex> lk(_mutex);
    return _lang;
}

void CaptionSession::setResultCallback(CaptionResultCallback cb)
{
    std::lock_guard<std::mutex> lk(_mutex);
    _callback = std::move(cb);
}

void CaptionSession::addSubscriber(const std::string& peerId)
{
    if (peerId.empty()) return;
    std::lock_guard<std::mutex> lk(_mutex);
    _subscribers.insert(peerId);
}

void CaptionSession::removeSubscriber(const std::string& peerId)
{
    std::lock_guard<std::mutex> lk(_mutex);
    _subscribers.erase(peerId);
}

bool CaptionSession::hasSubscribers() const
{
    std::lock_guard<std::mutex> lk(_mutex);
    return !_subscribers.empty();
}

std::unordered_set<std::string> CaptionSession::subscribers() const
{
    std::lock_guard<std::mutex> lk(_mutex);
    return _subscribers;
}

void CaptionSession::setLanguage(const std::string& lang)
{
    std::string normalized = lang.empty() ? "zh" : lang;
    if (normalized != "zh" && normalized != "en" && normalized != "auto")
        normalized = "zh";

    std::lock_guard<std::mutex> lk(_mutex);
    _lang = normalized;
    if (_enabled) {
        nlohmann::json j;
        j["cmd"] = "setLang";
        j["lang"] = _lang;
        writeWorkerJson(j.dump());
    }
}

bool CaptionSession::start()
{
    std::lock_guard<std::mutex> lk(_mutex);
    if (_enabled) return true;
    if (!ensureWorkerLocked()) {
        SRV_LOGE("CaptionSession[%s]: failed to start ASR worker", _roomId.c_str());
        return false;
    }
    _enabled = true;
    SRV_LOGI("CaptionSession[%s]: started lang=%s", _roomId.c_str(), _lang.c_str());
    return true;
}

void CaptionSession::stop()
{
    std::thread reader;
    {
        std::lock_guard<std::mutex> lk(_mutex);
        if (!_enabled && !_readerRunning) {
            stopWorkerLocked();
            return;
        }
        _enabled = false;
        writeWorkerJson(R"({"cmd":"quit"})");
        for (auto& kv : _streamsByProducer) {
            if (kv.second.plainTransport)
                kv.second.plainTransport->close();
        }
        _streamsByProducer.clear();

        // 通知读取线程退出并结束 worker 进程：进程退出后其 stdout 写端关闭，
        // 阻塞中的 ReadFile 会返回，循环检测到 _readerRunning=false 后退出。
        // 此时不能关闭 _stdoutRead（读取线程可能仍阻塞在该句柄的 ReadFile 上，
        // Windows 下关闭正在被同步 I/O 使用的句柄是未定义行为）。
        _readerRunning = false;
        stopProcessLocked();
        reader = std::move(_readerThread);
    }

    // join 必须在 _mutex 之外：readerLoop 需要短暂持有 _mutex 拷贝回调，
    // 回调内部还可能持有 Room::_captionMutex（调用方须先释放该锁再调用 stop）。
    if (reader.joinable())
        reader.join();

    {
        std::lock_guard<std::mutex> lk(_mutex);
        stopWorkerLocked();
    }
    SRV_LOGI("CaptionSession[%s]: stopped", _roomId.c_str());
}

bool CaptionSession::createPlainTransportForProducer(
    const std::shared_ptr<srv::IProducerController>& producer,
    CaptionStream& outStream)
{
    if (!_router || !producer) return false;

    SRV_LOGI("CaptionSession[%s]: attach producer=%s: begin",
             _roomId.c_str(), producer->id().c_str());

    int rtpPort = _nextPort.fetch_add(2);
    int rtcpPort = rtpPort + 1;
    // ffmpeg 接收端口：worker 由 connect() 推流到此，SDP 同步声明
    int outRtpPort = _nextOutPort.fetch_add(2);
    int outRtcpPort = outRtpPort + 1;

    auto options = std::make_shared<srv::PlainTransportOptions>();
    options->listenInfo.protocol = "udp";
    options->listenInfo.ip = "127.0.0.1";
    options->listenInfo.port = static_cast<uint16_t>(rtpPort);
    options->rtcpListenInfo.protocol = "udp";
    options->rtcpListenInfo.ip = "127.0.0.1";
    options->rtcpListenInfo.port = static_cast<uint16_t>(rtcpPort);
    options->rtcpMux = false;
    options->comedia = false;
    options->enableSrtp = false;

    std::shared_ptr<srv::ITransportController> transport;
    try {
        SRV_LOGI("CaptionSession[%s]: attach producer=%s: createPlainTransport",
                 _roomId.c_str(), producer->id().c_str());
        transport = _router->createPlainTransportController(options);
        SRV_LOGI("CaptionSession[%s]: attach producer=%s: createPlainTransport done",
                 _roomId.c_str(), producer->id().c_str());
    } catch (const std::exception& e) {
        SRV_LOGE("CaptionSession[%s]: createPlainTransport failed: %s", _roomId.c_str(), e.what());
        return false;
    }
    if (!transport) return false;

    auto cp = std::make_shared<srv::ConnectParams>();
    cp->ip = "127.0.0.1";
    cp->port = static_cast<uint16_t>(outRtpPort);
    cp->rtcpPort = static_cast<uint16_t>(outRtcpPort);
    try {
        SRV_LOGI("CaptionSession[%s]: attach producer=%s: connect",
                 _roomId.c_str(), producer->id().c_str());
        transport->connect(cp);
        SRV_LOGI("CaptionSession[%s]: attach producer=%s: connect done",
                 _roomId.c_str(), producer->id().c_str());
    } catch (const std::exception& e) {
        SRV_LOGE("CaptionSession[%s]: connect failed: %s", _roomId.c_str(), e.what());
        transport->close();
        return false;
    }

    auto co = std::make_shared<srv::ConsumerOptions>();
    co->producerId = producer->id();
    co->rtpCapabilities = _router->rtpCapabilities();
    co->paused = false;
    co->pipe = true;

    std::shared_ptr<srv::IConsumerController> consumer;
    try {
        SRV_LOGI("CaptionSession[%s]: attach producer=%s: consume(pipe)",
                 _roomId.c_str(), producer->id().c_str());
        consumer = transport->consume(co);
        SRV_LOGI("CaptionSession[%s]: attach producer=%s: consume done",
                 _roomId.c_str(), producer->id().c_str());
    } catch (const std::exception& e) {
        SRV_LOGE("CaptionSession[%s]: consume failed: %s", _roomId.c_str(), e.what());
        transport->close();
        return false;
    }
    if (!consumer) {
        transport->close();
        return false;
    }

    SRV_LOGI("CaptionSession[%s]: attach producer=%s: read rtpParameters",
             _roomId.c_str(), producer->id().c_str());
    const auto& rtp = consumer->rtpParameters();
    if (rtp.codecs.empty() || rtp.encodings.empty()) {
        transport->close();
        return false;
    }

    const auto& codec = rtp.codecs.front();
    const auto& encoding = rtp.encodings.front();

    outStream.producerId = producer->id();
    outStream.localPort = outRtpPort;
    outStream.rtcpPort = outRtcpPort;
    outStream.payloadType = codec.payloadType;
    outStream.clockRate = codec.clockRate;
    outStream.channels = (codec.channels > 0) ? codec.channels : 1;
    outStream.ssrc = encoding.ssrc;
    outStream.mimeType = codec.mimeType;
    outStream.plainTransport = transport;
    SRV_LOGI("CaptionSession[%s]: attach producer=%s: done (ssrc=%u, pt=%u)",
             _roomId.c_str(), producer->id().c_str(),
             static_cast<unsigned>(outStream.ssrc),
             static_cast<unsigned>(outStream.payloadType));
    return true;
}

std::string CaptionSession::writeSdpFile(const CaptionStream& s) const
{
    std::string codecName = s.mimeType;
    auto pos = codecName.find('/');
    if (pos != std::string::npos)
        codecName = codecName.substr(pos + 1);

    std::ostringstream sdp;
    sdp << "v=0\r\n"
        << "o=- 0 0 IN IP4 127.0.0.1\r\n"
        << "s=caption_" << s.peerId << "\r\n"
        << "c=IN IP4 127.0.0.1\r\n"
        << "t=0 0\r\n"
        << "m=audio " << s.localPort << " RTP/AVP " << (int)s.payloadType << "\r\n"
        << "a=rtcp:" << s.rtcpPort << " IN IP4 127.0.0.1\r\n"
        << "a=rtpmap:" << (int)s.payloadType << " " << codecName << "/"
        << s.clockRate << "/" << (int)s.channels << "\r\n"
        << "a=ssrc:" << s.ssrc << " cname:caption\r\n"
        << "a=recvonly\r\n";

    auto dir = std::filesystem::temp_directory_path() / "mediasoup_captions";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    auto path = (dir / (_roomId + "_" + s.producerId + ".sdp")).string();
    std::ofstream f(path, std::ios::binary);
    f << sdp.str();
    return path;
}

bool CaptionSession::addAudioProducer(const std::string& peerId,
                                      const std::string& displayName,
                                      const std::shared_ptr<srv::IProducerController>& producer)
{
    if (!producer || producer->kind() != "audio" || peerId.empty())
        return false;

    std::lock_guard<std::mutex> lk(_mutex);
    if (!_enabled)
        return false;
    if (_streamsByProducer.count(producer->id()))
        return true;

    CaptionStream stream;
    stream.peerId = peerId;
    stream.displayName = displayName.empty() ? peerId : displayName;
    if (!createPlainTransportForProducer(producer, stream))
        return false;
    stream.sdpPath = writeSdpFile(stream);

    nlohmann::json j;
    j["cmd"] = "add";
    j["peerId"] = stream.peerId;
    j["displayName"] = stream.displayName;
    j["sdpPath"] = stream.sdpPath;
    if (!writeWorkerJson(j.dump())) {
        if (stream.plainTransport)
            stream.plainTransport->close();
        return false;
    }

    _streamsByProducer[producer->id()] = std::move(stream);
    SRV_LOGI("CaptionSession[%s]: add audio peer=%s producer=%s",
             _roomId.c_str(), peerId.c_str(), producer->id().c_str());
    return true;
}

void CaptionSession::removeProducer(const std::string& producerId)
{
    std::lock_guard<std::mutex> lk(_mutex);
    auto it = _streamsByProducer.find(producerId);
    if (it == _streamsByProducer.end())
        return;

    nlohmann::json j;
    j["cmd"] = "remove";
    j["peerId"] = it->second.peerId;
    writeWorkerJson(j.dump());

    if (it->second.plainTransport)
        it->second.plainTransport->close();
    _streamsByProducer.erase(it);
}

void CaptionSession::removePeer(const std::string& peerId)
{
    std::vector<std::string> toRemove;
    {
        std::lock_guard<std::mutex> lk(_mutex);
        _subscribers.erase(peerId);
        for (const auto& kv : _streamsByProducer) {
            if (kv.second.peerId == peerId)
                toRemove.push_back(kv.first);
        }
    }
    for (const auto& pid : toRemove)
        removeProducer(pid);
}

bool CaptionSession::writeWorkerJson(const std::string& jsonLine)
{
    std::string line = jsonLine;
    if (line.empty() || line.back() != '\n')
        line.push_back('\n');

#ifdef _WIN32
    if (!_stdinWrite) return false;
    DWORD written = 0;
    return WriteFile(_stdinWrite, line.data(), static_cast<DWORD>(line.size()), &written, nullptr) != 0;
#else
    if (_stdinWrite < 0) return false;
    size_t off = 0;
    while (off < line.size()) {
        ssize_t n = ::write(_stdinWrite, line.data() + off, line.size() - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        off += static_cast<size_t>(n);
    }
    return true;
#endif
}

bool CaptionSession::ensureWorkerLocked()
{
#ifdef _WIN32
    if (_proc) return true;

    std::string python = envOr("CAPTION_PYTHON", "python");
    std::string script = envOr("CAPTION_WORKER",
        (std::filesystem::path(exeDirHint()) / ".." / "tools" / "caption_asr_worker.py").lexically_normal().string());
    // Also try repo-relative from sfu install/bin
    if (!std::filesystem::exists(script)) {
        auto alt = std::filesystem::path(exeDirHint()) / "tools" / "caption_asr_worker.py";
        if (std::filesystem::exists(alt))
            script = alt.string();
    }

    std::string asrUrl = envOr("CAPTION_ASR_URL", "ws://127.0.0.1:10095/");
    std::string ffmpeg = envOr("CAPTION_FFMPEG", "ffmpeg");
    std::string mock = envOr("CAPTION_MOCK", "1"); // default mock so VS builds work without FunASR

    // C++ 原生 worker 优先探测：caption_asr.exe 与 python 脚本同目录约定。
    // CAPTION_ASR_EXE 可显式指定 exe 路径；设为 "python" 强制走 python 脚本（回滚用）。
    std::string nativeExe;
    std::string asrExeOverride = envOr("CAPTION_ASR_EXE", "");
    if (!asrExeOverride.empty()) {
        if (asrExeOverride != "python" && asrExeOverride != "py" &&
            std::filesystem::exists(asrExeOverride))
            nativeExe = asrExeOverride;
    } else {
        auto c1 = (std::filesystem::path(exeDirHint()) / ".." / "tools" / "caption_asr.exe").lexically_normal();
        auto c2 = std::filesystem::path(exeDirHint()) / "tools" / "caption_asr.exe";
        if (std::filesystem::exists(c1))
            nativeExe = c1.string();
        else if (std::filesystem::exists(c2))
            nativeExe = c2.string();
    }

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE stdinRead = nullptr, stdoutWrite = nullptr;
    if (!CreatePipe(&stdinRead, &_stdinWrite, &sa, 0)) return false;
    if (!CreatePipe(&_stdoutRead, &stdoutWrite, &sa, 0)) {
        CloseHandle(stdinRead);
        CloseHandle(_stdinWrite);
        _stdinWrite = nullptr;
        return false;
    }
    SetHandleInformation(_stdinWrite, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(_stdoutRead, HANDLE_FLAG_INHERIT, 0);

    std::ostringstream cmd;
    if (!nativeExe.empty()) {
        // C++ 原生 worker：接受 --asr-url/--ffmpeg 但忽略，保持参数面一致
        cmd << "\"" << nativeExe << "\""
            << " --asr-url \"" << asrUrl << "\""
            << " --ffmpeg \"" << ffmpeg << "\""
            << " --lang " << _lang
            << " --room \"" << _roomId << "\"";
        if (mock == "1" || mock == "true" || mock == "TRUE")
            cmd << " --mock";
    } else {
        cmd << "\"" << python << "\" \"" << script << "\""
            << " --asr-url \"" << asrUrl << "\""
            << " --ffmpeg \"" << ffmpeg << "\""
            << " --lang " << _lang
            << " --room \"" << _roomId << "\"";
        if (mock == "1" || mock == "true" || mock == "TRUE")
            cmd << " --mock";
    }

    std::string cmdLine = cmd.str();
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = stdinRead;
    si.hStdOutput = stdoutWrite;
    // worker 的 stderr 落到独立文件（Traceback / 脚本内部 log 均可观测），
    // 不再继承 sfu 自身 stderr（GUI/服务态下该句柄可能无效导致脚本异常）
    HANDLE errFile = nullptr;
    {
        char tempDir[MAX_PATH] = {};
        if (GetTempPathA(MAX_PATH, tempDir) > 0) {
            std::string errLogPath = (std::filesystem::path(tempDir) / "caption_worker.log").string();
            SECURITY_ATTRIBUTES saErr{};
            saErr.nLength = sizeof(saErr);
            saErr.bInheritHandle = TRUE;
            errFile = CreateFileA(errLogPath.c_str(), FILE_APPEND_DATA,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE, &saErr,
                                  OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        }
        si.hStdError = errFile ? errFile : GetStdHandle(STD_ERROR_HANDLE);
    }

    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessA(
        nullptr,
        cmdLine.data(),
        nullptr,
        nullptr,
        TRUE,
        CREATE_NO_WINDOW,
        nullptr,
        nullptr,
        &si,
        &pi);

    CloseHandle(stdinRead);
    CloseHandle(stdoutWrite);
    if (errFile)
        CloseHandle(errFile);

    if (!ok) {
        SRV_LOGE("CaptionSession[%s]: CreateProcess failed err=%lu cmd=%s",
                 _roomId.c_str(), GetLastError(), cmdLine.c_str());
        CloseHandle(_stdinWrite);
        CloseHandle(_stdoutRead);
        _stdinWrite = nullptr;
        _stdoutRead = nullptr;
        return false;
    }

    CloseHandle(pi.hThread);
    _proc = pi.hProcess;
    SRV_LOGI("CaptionSession[%s]: ASR worker spawned pid=%lu cmd=%s",
             _roomId.c_str(), static_cast<unsigned long>(pi.dwProcessId), cmdLine.c_str());
    _readerRunning = true;
    _readerThread = std::thread([this]() { readerLoop(); });

    nlohmann::json cfg;
    cfg["cmd"] = "config";
    cfg["lang"] = _lang;
    cfg["asrUrl"] = asrUrl;
    cfg["ffmpeg"] = ffmpeg;
    cfg["mock"] = (mock == "1" || mock == "true" || mock == "TRUE");
    writeWorkerJson(cfg.dump());
    return true;
#else
    if (_workerPid > 0) return true;

    std::string asrUrl = envOr("CAPTION_ASR_URL", "ws://127.0.0.1:10095/");
    std::string ffmpeg = envOr("CAPTION_FFMPEG", "ffmpeg");
    std::string mock = envOr("CAPTION_MOCK", "1"); // 与 Windows 一致：默认假字幕，便于无模型环境跑通

    // worker 探测顺序：CAPTION_ASR_EXE → <exe目录>/../tools/caption_asr
    //                → <exe目录>/tools/caption_asr → <exe目录>/caption_asr
    std::string workerExe;
    std::string asrExeOverride = envOr("CAPTION_ASR_EXE", "");
    if (!asrExeOverride.empty() && std::filesystem::exists(asrExeOverride)) {
        workerExe = asrExeOverride;
    } else {
        const std::filesystem::path exeDir(exeDirHint());
        const std::filesystem::path candidates[] = {
            (exeDir / ".." / "tools" / "caption_asr").lexically_normal(),
            exeDir / "tools" / "caption_asr",
            exeDir / "caption_asr",
        };
        for (const auto& c : candidates) {
            if (std::filesystem::exists(c)) {
                workerExe = c.string();
                break;
            }
        }
    }
    if (workerExe.empty()) {
        SRV_LOGE("CaptionSession[%s]: caption_asr not found (set CAPTION_ASR_EXE)", _roomId.c_str());
        return false;
    }

    std::vector<std::string> args;
    args.push_back(workerExe);
    args.push_back("--asr-url");
    args.push_back(asrUrl);
    args.push_back("--ffmpeg");
    args.push_back(ffmpeg);
    args.push_back("--lang");
    args.push_back(_lang);
    args.push_back("--room");
    args.push_back(_roomId);
    const bool useMock = (mock == "1" || mock == "true" || mock == "TRUE");
    if (useMock)
        args.push_back("--mock");

    // worker 的 stderr 落独立文件，便于排查（与 Windows 的 caption_worker.log 对齐）
    std::string errLogPath;
    {
        std::error_code ec;
        auto dir = std::filesystem::temp_directory_path(ec);
        if (dir.empty())
            dir = std::filesystem::path("/tmp");
        errLogPath = (dir / ("caption_worker_" + _roomId + ".log")).string();
    }

    int inPipe[2] = { -1, -1 };  // sfu → worker stdin
    int outPipe[2] = { -1, -1 }; // worker stdout → sfu
    if (::pipe(inPipe) != 0) {
        SRV_LOGE("CaptionSession[%s]: pipe failed err=%d", _roomId.c_str(), errno);
        return false;
    }
    if (::pipe(outPipe) != 0) {
        SRV_LOGE("CaptionSession[%s]: pipe failed err=%d", _roomId.c_str(), errno);
        ::close(inPipe[0]);
        ::close(inPipe[1]);
        return false;
    }

    pid_t pid = ::fork();
    if (pid < 0) {
        SRV_LOGE("CaptionSession[%s]: fork failed err=%d", _roomId.c_str(), errno);
        ::close(inPipe[0]);
        ::close(inPipe[1]);
        ::close(outPipe[0]);
        ::close(outPipe[1]);
        return false;
    }
    if (pid == 0) {
        // 子进程：只做 dup2/close/execv（多线程 fork 后避免非异步信号安全调用）
        ::dup2(inPipe[0], STDIN_FILENO);
        ::dup2(outPipe[1], STDOUT_FILENO);
        int errFd = ::open(errLogPath.c_str(), O_CREAT | O_WRONLY | O_APPEND, 0644);
        if (errFd >= 0) {
            ::dup2(errFd, STDERR_FILENO);
            ::close(errFd);
        }
        ::close(inPipe[0]);
        ::close(inPipe[1]);
        ::close(outPipe[0]);
        ::close(outPipe[1]);
        std::vector<char*> argv;
        for (auto& a : args)
            argv.push_back(const_cast<char*>(a.c_str()));
        argv.push_back(nullptr);
        ::execv(workerExe.c_str(), argv.data());
        ::execvp(workerExe.c_str(), argv.data());
        _exit(127);
    }

    ::close(inPipe[0]);
    ::close(outPipe[1]);
    _stdinWrite = inPipe[1];
    _stdoutRead = outPipe[0];
    _workerPid = pid;
    SRV_LOGI("CaptionSession[%s]: ASR worker spawned pid=%d exe=%s",
             _roomId.c_str(), static_cast<int>(pid), workerExe.c_str());
    _readerRunning = true;
    _readerThread = std::thread([this]() { readerLoop(); });

    nlohmann::json cfg;
    cfg["cmd"] = "config";
    cfg["lang"] = _lang;
    cfg["asrUrl"] = asrUrl;
    cfg["ffmpeg"] = ffmpeg;
    cfg["mock"] = useMock;
    writeWorkerJson(cfg.dump());
    return true;
#endif
}

void CaptionSession::stopProcessLocked()
{
#ifdef _WIN32
    if (_stdinWrite) {
        CloseHandle(_stdinWrite);
        _stdinWrite = nullptr;
    }
    if (_proc) {
        TerminateProcess(_proc, 0);
        WaitForSingleObject(_proc, 2000);
        CloseHandle(_proc);
        _proc = nullptr;
    }
#else
    // 关闭 stdin 让 worker 读到 EOF 后自行退出；2s 未退则 SIGTERM
    if (_stdinWrite >= 0) {
        ::close(_stdinWrite);
        _stdinWrite = -1;
    }
    if (_workerPid > 0) {
        int status = 0;
        bool exited = false;
        for (int i = 0; i < 20; ++i) {
            pid_t r = ::waitpid(_workerPid, &status, WNOHANG);
            if (r == _workerPid || r < 0) {
                exited = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (!exited) {
            ::kill(_workerPid, SIGTERM);
            ::waitpid(_workerPid, &status, 0);
        }
        _workerPid = -1;
    }
#endif
}

void CaptionSession::stopWorkerLocked()
{
#ifdef _WIN32
    stopProcessLocked();
    // _stdoutRead 只能在读取线程 join 之后关闭（见 stop()）
    if (_stdoutRead) {
        CloseHandle(_stdoutRead);
        _stdoutRead = nullptr;
    }
#else
    stopProcessLocked();
    if (_stdoutRead >= 0) {
        ::close(_stdoutRead);
        _stdoutRead = -1;
    }
#endif
}

void CaptionSession::readerLoop()
{
    std::string buffer;
    char chunk[512];
    SRV_LOGI("CaptionSession[%s]: readerLoop start", _roomId.c_str());

    // 按行解析 worker 输出（平台无关）
    auto consumeLines = [this, &buffer]() {
        size_t pos;
        while ((pos = buffer.find('\n')) != std::string::npos) {
            std::string line = buffer.substr(0, pos);
            buffer.erase(0, pos + 1);
            if (line.empty()) continue;
            try {
                auto j = nlohmann::json::parse(line);
                CaptionResult r;
                r.peerId = j.value("peerId", "");
                r.displayName = j.value("displayName", r.peerId);
                r.text = j.value("text", "");
                r.isFinal = j.value("isFinal", false);
                r.lang = j.value("lang", "zh");
                if (r.peerId.empty() || r.text.empty())
                    continue;
                SRV_LOGI("CaptionSession[%s]: caption result peer=%s final=%d text=%s",
                         _roomId.c_str(), r.peerId.c_str(), r.isFinal ? 1 : 0, r.text.c_str());
                CaptionResultCallback cb;
                {
                    std::lock_guard<std::mutex> lk(_mutex);
                    cb = _callback;
                }
                if (cb)
                    cb(r);
            } catch (...) {
                SRV_LOGI("CaptionSession[%s]: readerLoop bad line: %s",
                         _roomId.c_str(), line.substr(0, 120).c_str());
            }
        }
    };

#ifdef _WIN32
    while (_readerRunning && _stdoutRead) {
        DWORD n = 0;
        if (!ReadFile(_stdoutRead, chunk, sizeof(chunk), &n, nullptr) || n == 0) {
            SRV_LOGI("CaptionSession[%s]: readerLoop ReadFile ended err=%lu running=%d",
                     _roomId.c_str(), GetLastError(), _readerRunning ? 1 : 0);
            break;
        }
        buffer.append(chunk, chunk + n);
        consumeLines();
    }
#else
    while (_readerRunning && _stdoutRead >= 0) {
        ssize_t n = ::read(_stdoutRead, chunk, sizeof(chunk));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            SRV_LOGI("CaptionSession[%s]: readerLoop read ended err=%d running=%d",
                     _roomId.c_str(), errno, _readerRunning ? 1 : 0);
            break;
        }
        buffer.append(chunk, chunk + static_cast<size_t>(n));
        consumeLines();
    }
#endif
    SRV_LOGI("CaptionSession[%s]: readerLoop exit (running=%d)", _roomId.c_str(), _readerRunning ? 1 : 0);
}

} // namespace sfu
