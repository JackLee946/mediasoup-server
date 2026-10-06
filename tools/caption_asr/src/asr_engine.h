/************************************************************************
* @FileName: asr_engine.h
* @Desc    : SenseVoice 引擎封装（sherpa-onnx OfflineRecognizer
*            + OfflinePunctuation 标点 + sanitize 清洗）
*            多路流共享一个实例，recognize 内部串行化
*************************************************************************/

#pragma once

#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "sherpa-onnx/c-api/c-api.h"

namespace cap {

class SenseVoiceEngine
{
public:
    SenseVoiceEngine() = default;
    ~SenseVoiceEngine();
    SenseVoiceEngine(const SenseVoiceEngine&) = delete;
    SenseVoiceEngine& operator=(const SenseVoiceEngine&) = delete;

    // 模型目录缺失/加载失败返回 false
    bool init(const std::string& modelDir, const std::string& punctDir, int numThreads);

    // 阻塞识别一段 16k mono float PCM。
    // 返回清洗+标点后的最终文本；空串表示纯噪声丢弃。
    std::string recognize(const std::vector<float>& pcm16k);

private:
    // C API 指针直接作为成员（c-api.h 完整类型，避免 pimpl 不完整类型问题）
    const SherpaOnnxOfflineRecognizer* rec_ = nullptr;
    const SherpaOnnxOfflinePunctuation* punct_ = nullptr;
    std::string punctPath_; // 标点模型路径（C 结构体 const char* 生命周期需要）
    std::mutex mutex_;      // DecodeStream 串行化
};

} // namespace cap
