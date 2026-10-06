/************************************************************************
* @FileName: text_clean.h
* @Desc    : 字幕文本清洗（与 python 版 sanitize_caption 行为一致）
*************************************************************************/

#pragma once

#include <string>

namespace cap {

// 文本中是否包含 CJK 字符（决定是否需要标点模型处理）
bool hasCjk(const std::string& utf8);

// 清洗识别文本：压缩连续句号、剥掉首部标点、丢弃纯标点噪声输出。
// 返回空串表示整段应丢弃。
std::string sanitizeCaption(const std::string& text);

} // namespace cap
