/************************************************************************
* @FileName: asr_engine.cpp
* @Desc    : sherpa-onnx SenseVoice 离线识别 + ct_transformer 标点
*            （C API 实现：预编译包仅含静态库，c-api.h 单头自包含）
* 对应 python 版 SenseVoiceEngine：
*   model.int8.onnx 优先，缺则 model.onnx；tokens.txt 必需
*   标点模型 punctuation-zh-en/model.onnx 可选（缺失仅打日志）
*   use_itn=True、language 留空（自动语种检测，与 python 行为一致）
*************************************************************************/

#include "asr_engine.h"

#include <cstring>
#include <filesystem>

#include "log.h"
#include "text_clean.h"

namespace fs = std::filesystem;

namespace cap {

namespace {

bool fileExists(const fs::path& p)
{
    std::error_code ec;
    return fs::exists(p, ec) && fs::is_regular_file(p, ec);
}

} // namespace

SenseVoiceEngine::~SenseVoiceEngine()
{
    if (punct_)
        SherpaOnnxDestroyOfflinePunctuation(punct_);
    if (rec_)
        SherpaOnnxDestroyOfflineRecognizer(rec_);
}

bool SenseVoiceEngine::init(const std::string& modelDir, const std::string& punctDir,
                            int numThreads)
{
    fs::path model = fs::path(modelDir) / "model.int8.onnx";
    if (!fileExists(model))
        model = fs::path(modelDir) / "model.onnx";
    fs::path tokens = fs::path(modelDir) / "tokens.txt";
    if (!fileExists(model) || !fileExists(tokens)) {
        logf("sensevoice model not found under %s", modelDir.c_str());
        return false;
    }

    std::string modelPath = model.string();
    std::string tokensPath = tokens.string();

    SherpaOnnxOfflineRecognizerConfig cfg;
    memset(&cfg, 0, sizeof(cfg)); // C API 要求零初始化
    cfg.model_config.tokens = tokensPath.c_str();
    cfg.model_config.num_threads = numThreads;
    cfg.model_config.debug = 0;
    cfg.model_config.provider = "cpu";
    cfg.model_config.sense_voice.model = modelPath.c_str();
    cfg.model_config.sense_voice.language = ""; // 自动语种（与 python 一致）
    cfg.model_config.sense_voice.use_itn = 1;

    rec_ = SherpaOnnxCreateOfflineRecognizer(&cfg);
    if (!rec_) {
        logf("SherpaOnnxCreateOfflineRecognizer failed (model=%s)", modelPath.c_str());
        return false;
    }

    // 标点模型（可选；C API 失败返回 NULL，不抛异常）
    if (!punctDir.empty()) {
        fs::path punctModel = fs::path(punctDir) / "model.onnx";
        if (fileExists(punctModel)) {
            punctPath_ = punctModel.string();
            SherpaOnnxOfflinePunctuationConfig pcfg;
            memset(&pcfg, 0, sizeof(pcfg));
            pcfg.model.ct_transformer = punctPath_.c_str();
            pcfg.model.num_threads = 1;
            pcfg.model.debug = 0;
            pcfg.model.provider = "cpu";
            punct_ = SherpaOnnxCreateOfflinePunctuation(&pcfg);
            if (!punct_)
                logf("punctuation model load failed; captions will have no punctuation");
        } else {
            logf("punctuation model not found: %s; captions will have no punctuation",
                 punctModel.string().c_str());
        }
    }

    logf("sensevoice engine ready threads=%d punct=%d model=%s",
         numThreads, punct_ ? 1 : 0, modelPath.c_str());
    return true;
}

std::string SenseVoiceEngine::recognize(const std::vector<float>& pcm16k)
{
    if (!rec_ || pcm16k.empty())
        return "";

    std::lock_guard<std::mutex> lk(mutex_);

    const SherpaOnnxOfflineStream* stream = SherpaOnnxCreateOfflineStream(rec_);
    if (!stream)
        return "";
    SherpaOnnxAcceptWaveformOffline(stream, 16000, pcm16k.data(),
                                    static_cast<int32_t>(pcm16k.size()));
    SherpaOnnxDecodeOfflineStream(rec_, stream);

    std::string text;
    const SherpaOnnxOfflineRecognizerResult* result = SherpaOnnxGetOfflineStreamResult(stream);
    if (result && result->text)
        text = result->text;
    if (result)
        SherpaOnnxDestroyOfflineRecognizerResult(result);
    SherpaOnnxDestroyOfflineStream(stream);

    text = sanitizeCaption(text);
    if (text.empty())
        return "";

    if (punct_ && hasCjk(text)) {
        // C API 返回新分配字符串，用完必须 FreeText
        if (const char* p = SherpaOfflinePunctuationAddPunct(punct_, text.c_str())) {
            text = p;
            SherpaOfflinePunctuationFreeText(p);
        }
        text = sanitizeCaption(text); // 标点模型输出再清洗一遍（与 python 一致）
    }
    return text;
}

} // namespace cap
