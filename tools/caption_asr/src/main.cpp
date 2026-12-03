/************************************************************************
* @FileName: main.cpp
* @Desc    : caption_asr.exe — caption_asr_worker.py 的 C++ 原生实现
*
* stdin  : JSON 行  {cmd: config|add|remove|setLang|quit, ...}
* stdout : JSON 行  {peerId, displayName, text, isFinal, lang}
* stderr : 自由格式日志（sfu 重定向到 %TEMP%\caption_worker.log）
*
* 与 python 版协议/行为对齐：
*   - config {lang, asrUrl, ffmpeg, mock, engine?}
*   - setLang {lang}
*   - add {peerId, displayName, sdpPath}   无 sdpPath 时进入 mock
*   - remove {peerId}
*   - quit
* 引擎: mock | sensevoice（SenseVoice 切片 + silero VAD/能量 VAD + 标点 + 清洗）
* 兼容参数: --lang --room --mock --engine --asr-url --ffmpeg
*           --sensevoice-model --sherpa-punct --silero-vad --num-threads
*************************************************************************/

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#endif

#include <nlohmann/json.hpp>

#include "asr_engine.h"
#include "capture.h"
#include "log.h"
#include "text_clean.h"

using json = nlohmann::json;

namespace {

// ---------------------------------------------------------------- 工具

std::string envOr(const char* key, const std::string& fallback)
{
    if (const char* v = std::getenv(key)) {
        if (*v) return std::string(v);
    }
    return fallback;
}

bool envFlagTrue(const char* key)
{
    std::string v = envOr(key, "");
    return v == "1" || v == "true" || v == "TRUE" || v == "True";
}

// stdout 行输出（多线程串行化 + 二进制模式保证 \n 不被翻译）
std::mutex g_stdoutMutex;

bool writeStdoutLine(const std::string& line)
{
    std::lock_guard<std::mutex> lk(g_stdoutMutex);
    std::string out = line;
    if (out.empty() || out.back() != '\n')
        out.push_back('\n');
#ifdef _WIN32
    size_t off = 0;
    while (off < out.size()) {
        DWORD written = 0;
        if (!WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), out.data() + off,
                       static_cast<DWORD>(out.size() - off), &written, nullptr) ||
            written == 0)
            return false;
        off += written;
    }
    return true;
#else
    // 管道场景写入后立即 flush，保证 sfu 端按行及时读取
    return std::fwrite(out.data(), 1, out.size(), stdout) == out.size() &&
           std::fflush(stdout) == 0;
#endif
}

void emitCaption(const std::string& peerId, const std::string& displayName,
                 const std::string& text, bool isFinal, const std::string& lang)
{
    json j;
    j["peerId"] = peerId;
    j["displayName"] = displayName;
    j["text"] = text;
    j["isFinal"] = isFinal;
    j["lang"] = (lang == "auto") ? "zh" : lang;
    // replace：模型输出理论上为 UTF-8，防御性处理非法序列而非抛异常
    writeStdoutLine(j.dump(-1, ' ', false, json::error_handler_t::replace));
}

// ---------------------------------------------------------------- 识别队列

// 单路流的识别队列：采集线程持续投递切片，识别线程后台消费
// （容量与丢弃策略与 python 版 Queue(maxsize=8) 一致）
class RecognizerQueue
{
public:
    void setHandler(std::function<void(std::vector<float>&&)> fn) { fn_ = std::move(fn); }

    void start()
    {
        thread_ = std::thread([this]() { loop(); });
    }

    void push(std::vector<float>&& slice)
    {
        {
            std::lock_guard<std::mutex> lk(mutex_);
            if (queue_.size() >= kMaxSize) {
                cap::logf("sensevoice rec queue full; dropping slice");
                return;
            }
            queue_.push(std::move(slice));
        }
        cv_.notify_one();
    }

    void stop()
    {
        {
            std::lock_guard<std::mutex> lk(mutex_);
            stop_ = true;
        }
        cv_.notify_all();
        if (thread_.joinable())
            thread_.join();
    }

private:
    void loop()
    {
        for (;;) {
            std::vector<float> item;
            {
                std::unique_lock<std::mutex> lk(mutex_);
                cv_.wait(lk, [this]() { return stop_ || !queue_.empty(); });
                if (stop_ && queue_.empty())
                    return;
                item = std::move(queue_.front());
                queue_.pop();
            }
            if (fn_)
                fn_(std::move(item));
        }
    }

    static constexpr size_t kMaxSize = 8;
    std::queue<std::vector<float>> queue_;
    std::mutex mutex_;
    std::condition_variable cv_;
    bool stop_ = false;
    std::thread thread_;
    std::function<void(std::vector<float>&&)> fn_;
};

// ---------------------------------------------------------------- 流会话

class Worker;

class StreamSession
{
public:
    StreamSession(Worker& w, const std::string& peerId, const std::string& displayName,
                  const std::string& sdpPath, const std::string& lang, bool mock)
        : worker_(w)
        , peerId_(peerId)
        , displayName_(displayName.empty() ? peerId : displayName)
        , sdpPath_(sdpPath)
        , lang_(lang)
        , mock_(mock)
    {
    }

    ~StreamSession() { stop(); }

    const std::string& peerId() const { return peerId_; }

    void setLang(const std::string& lang)
    {
        std::lock_guard<std::mutex> lk(langMutex_);
        lang_ = lang;
    }

    std::string lang()
    {
        std::lock_guard<std::mutex> lk(langMutex_);
        return lang_;
    }

    bool start(std::string& errMsg);
    void stop();

private:
    void runMockLoop();
    void runSenseVoice();

    Worker& worker_;
    std::string peerId_;
    std::string displayName_;
    std::string sdpPath_;
    std::mutex langMutex_;
    std::string lang_;
    bool mock_;

    RecognizerQueue recQueue_;
    std::unique_ptr<cap::RtpCapture> capture_;
    std::thread mockThread_;
    std::atomic<bool> stopping_{ false };
    bool started_ = false;
};

// ---------------------------------------------------------------- Worker

class Worker
{
public:
    std::string lang = "zh";
    bool mock = false;
    std::string engine = "funasr";
    std::string asrUrl;
    std::string ffmpeg = "ffmpeg";
    std::string sensevoiceDir;
    std::string punctDir;
    std::string vadModel;
    int numThreads = 4;

    // 引擎懒加载（多流共享；与 python Worker.get_sensevoice 一致）
    cap::SenseVoiceEngine* getSenseVoice()
    {
        if (!sensevoice_) {
            sensevoice_ = std::make_unique<cap::SenseVoiceEngine>();
            if (!sensevoice_->init(sensevoiceDir, punctDir, numThreads)) {
                sensevoice_.reset();
                return nullptr;
            }
        }
        return sensevoice_.get();
    }

    void handle(const json& msg)
    {
        std::string cmd = msg.value("cmd", "");
        if (cmd == "config") {
            if (msg.contains("lang"))
                lang = msg["lang"].get<std::string>();
            if (msg.contains("asrUrl"))
                asrUrl = msg["asrUrl"].get<std::string>();
            if (msg.contains("ffmpeg"))
                ffmpeg = msg["ffmpeg"].get<std::string>();
            if (msg.contains("mock"))
                mock = msg["mock"].get<bool>();
            if (msg.contains("engine") && !msg["engine"].get<std::string>().empty())
                engine = msg["engine"].get<std::string>();
            cap::logf("config lang=%s mock=%d engine=%s asr=%s",
                      lang.c_str(), mock ? 1 : 0, engine.c_str(), asrUrl.c_str());
        } else if (cmd == "setLang") {
            if (msg.contains("lang"))
                lang = msg["lang"].get<std::string>();
            std::lock_guard<std::mutex> lk(streamsMutex_);
            for (auto& kv : streams_)
                kv.second->setLang(lang);
            cap::logf("setLang %s", lang.c_str());
        } else if (cmd == "add") {
            std::string peerId = msg.value("peerId", "");
            if (peerId.empty())
                return;
            removePeer(peerId);

            std::string sdpPath = msg.value("sdpPath", "");
            std::string displayName = msg.value("displayName", "");
            bool streamMock = mock || sdpPath.empty();
            // C++ 版支持 mock | sensevoice；funasr/sherpa 流式不在范围内，
            // 配置了则回退 sensevoice（模型缺失时 StreamSession 再回退 mock）
            std::string streamEngine = engine;
            if (!streamMock && streamEngine != "sensevoice") {
                cap::logf("engine=%s not supported by C++ worker; fallback to sensevoice",
                          streamEngine.c_str());
                streamEngine = "sensevoice";
            }

            auto s = std::make_unique<StreamSession>(*this, peerId, displayName,
                                                     sdpPath, lang, streamMock);
            std::string err;
            if (!s->start(err)) {
                cap::logf("add peer=%s start failed: %s", peerId.c_str(), err.c_str());
                return;
            }
            std::lock_guard<std::mutex> lk(streamsMutex_);
            streams_[peerId] = std::move(s);
            cap::logf("add peer=%s mock=%d engine=%s", peerId.c_str(),
                      streamMock ? 1 : 0, streamEngine.c_str());
        } else if (cmd == "remove") {
            removePeer(msg.value("peerId", ""));
        } else if (cmd == "quit") {
            throw QuitException();
        }
    }

    void removePeer(const std::string& peerId)
    {
        std::unique_ptr<StreamSession> s;
        {
            std::lock_guard<std::mutex> lk(streamsMutex_);
            auto it = streams_.find(peerId);
            if (it == streams_.end())
                return;
            s = std::move(it->second);
            streams_.erase(it);
        }
        // 销毁在锁外：StreamSession 析构会 join 线程
        s->stop();
        s.reset();
        cap::logf("remove peer=%s", peerId.c_str());
    }

    void stopAll()
    {
        std::lock_guard<std::mutex> lk(streamsMutex_);
        streams_.clear(); // 析构内部 join；回调不再进入 Worker
    }

    struct QuitException {};

private:
    std::map<std::string, std::unique_ptr<StreamSession>> streams_;
    std::mutex streamsMutex_;
    std::unique_ptr<cap::SenseVoiceEngine> sensevoice_;
};

// ---------------------------------------------------------------- 流会话实现

bool StreamSession::start(std::string& errMsg)
{
    stopping_ = false;
    started_ = true;

    if (mock_) {
        mockThread_ = std::thread([this]() { runMockLoop(); });
        return true;
    }

    cap::SdpAudioInfo info;
    if (!cap::parseSdpFile(sdpPath_, info)) {
        errMsg = "parse sdp failed: " + sdpPath_;
        started_ = false;
        return false;
    }
    if (info.codec != "opus") {
        errMsg = "unsupported codec: " + info.codec + " (only opus)";
        started_ = false;
        return false;
    }

    cap::SenseVoiceEngine* engine = worker_.getSenseVoice();
    if (!engine) {
        // 模型缺失时回退 mock（python 版回退 sherpa，C++ 版无流式引擎）
        cap::logf("sensevoice init failed; peer=%s fallback to mock", peerId_.c_str());
        mock_ = true;
        mockThread_ = std::thread([this]() { runMockLoop(); });
        return true;
    }

    recQueue_.setHandler([this, engine](std::vector<float>&& slice) {
        std::string text = engine->recognize(slice);
        if (!text.empty())
            emitCaption(peerId_, displayName_, text, true, lang());
    });
    recQueue_.start();

    capture_ = std::make_unique<cap::RtpCapture>();
    if (!capture_->start(info, [this](std::vector<float>&& slice) { recQueue_.push(std::move(slice)); },
                         worker_.vadModel, errMsg)) {
        recQueue_.stop();
        capture_.reset();
        started_ = false;
        return false;
    }
    return true;
}

void StreamSession::stop()
{
    if (!started_)
        return;
    started_ = false;
    stopping_ = true;
    if (capture_)
        capture_->stop(); // recvLoop 退出前可能仍投递切片，先停采集
    recQueue_.stop();
    if (mockThread_.joinable()) {
        mockThread_.join();
        mockThread_ = {};
    }
    capture_.reset();
}

void StreamSession::runMockLoop()
{
    // 与 python _run_mock 一致：zh/en 样本交替，partial + final
    static const char* kSamplesZh[] = {
        "大家好，我正在开会",
        "请看一下共享屏幕",
        "我们下周一对一下进度",
    };
    static const char* kSamplesEn[] = {
        "Hello everyone, I am in the meeting",
        "Please take a look at the shared screen",
        "Let's sync on progress next Monday",
    };
    constexpr int kZhCount = 3;
    constexpr int kEnCount = 3;
    int i = 0;
    while (!stopping_.load()) {
        std::string curLang = lang();
        bool useEn = (curLang == "en") || (curLang == "auto" && (i % 2 == 1));
        const char* text = useEn ? kSamplesEn[i % kEnCount] : kSamplesZh[i % kZhCount];
        std::string s(text);
        // 按 UTF-8 边界取前半（python 版按字符切片，字节对半会截断多字节字符）
        size_t half = s.size() / 2;
        while (half > 0 && (static_cast<unsigned char>(s[half]) & 0xC0) == 0x80)
            --half;
        std::string first = s.substr(0, std::max<size_t>(1, half));

        std::string emitLang = useEn ? "en" : "zh";
        emitCaption(peerId_, displayName_, first, false, emitLang);
        std::this_thread::sleep_for(std::chrono::milliseconds(800));
        if (stopping_.load())
            break;
        emitCaption(peerId_, displayName_, s, true, emitLang);
        ++i;
        std::this_thread::sleep_for(std::chrono::milliseconds(2500));
    }
}

// ---------------------------------------------------------------- main

} // namespace

int main(int argc, char** argv)
{
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif

    // ---- 参数（与 python argparse 兼容，未知参数忽略）----
    // 模型默认根目录（可用 CAPTION_SENSEVOICE_MODEL / CAPTION_SHERPA_PUNCT /
    // CAPTION_SILERO_VAD 单独覆盖）
#ifdef _WIN32
    constexpr const char* kDefaultModelRoot = "E:\\git\\sherpa-local\\models";
#else
    constexpr const char* kDefaultModelRoot = "./models";
#endif
    std::string lang = "zh";
    std::string room;
    std::string engineArg = envOr("CAPTION_ENGINE", "funasr");
    std::string sensevoiceDir = envOr("CAPTION_SENSEVOICE_MODEL",
                                      std::string(kDefaultModelRoot) + "/sensevoice");
    std::string punctDir = envOr("CAPTION_SHERPA_PUNCT",
                                 std::string(kDefaultModelRoot) + "/punctuation-zh-en");
    // silero VAD 模型：存在则启用神经网络切分；"none" 关闭（回退能量 RMS）
    std::string vadModel = envOr("CAPTION_SILERO_VAD",
                                 std::string(kDefaultModelRoot) + "/silero_vad.onnx");
    int numThreads = std::atoi(envOr("CAPTION_NUM_THREADS", "4").c_str());
    if (numThreads <= 0)
        numThreads = 4;
    bool mockArg = false;

    auto toLower = [](std::string s) {
        for (auto& c : s)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    };
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> std::string {
            return (i + 1 < argc) ? argv[++i] : "";
        };
        if (a == "--mock")
            mockArg = true;
        else if (a == "--lang")
            lang = next();
        else if (a == "--room")
            room = next();
        else if (a == "--engine")
            engineArg = next();
        else if (a == "--asr-url")
            next();
        else if (a == "--ffmpeg")
            next();
        else if (a == "--sensevoice-model")
            sensevoiceDir = next();
        else if (a == "--sherpa-model")
            next();
        else if (a == "--sherpa-punct")
            punctDir = next();
        else if (a == "--silero-vad")
            vadModel = next();
        else if (a == "--num-threads")
            numThreads = std::atoi(next().c_str());
    }
    if (numThreads <= 0)
        numThreads = 4;
    if (lang != "zh" && lang != "en" && lang != "auto")
        lang = "zh";

    Worker w;
    w.lang = lang;
    w.mock = mockArg || envFlagTrue("CAPTION_MOCK");
    w.engine = engineArg.empty() ? "funasr" : toLower(engineArg);
    if (vadModel == "none" || vadModel == "off")
        vadModel.clear();

    w.sensevoiceDir = sensevoiceDir;
    w.punctDir = punctDir;
    w.vadModel = vadModel;
    w.numThreads = numThreads;

    cap::logf("ready room=%s lang=%s mock=%d", room.c_str(), w.lang.c_str(), w.mock ? 1 : 0);

    // ---- stdin JSON 行循环 ----
    std::string line;
    bool quit = false;
    while (!quit && std::getline(std::cin, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' '))
            line.pop_back();
        if (line.empty())
            continue;
        json msg;
        try {
            msg = json::parse(line);
        } catch (const std::exception& e) {
            cap::logf("bad json: %s", e.what());
            continue;
        }
        try {
            w.handle(msg);
        } catch (const Worker::QuitException&) {
            quit = true;
        } catch (const std::exception& e) {
            cap::logf("handle error: %s", e.what());
        }
    }

    w.stopAll();
    cap::logf("exit");
    return 0;
}
