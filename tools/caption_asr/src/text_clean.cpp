/************************************************************************
* @FileName: text_clean.cpp
* @Desc    : 字幕文本清洗（与 python 版 sanitize_caption 行为一致）
*            - 连续句号压缩为单个
*            - 剥除首部标点/空白
*            - 纯标点（无实际文字）整体丢弃
* 采用手写 UTF-8 码点扫描，避免 std::regex 对多字节字符的 locale 陷阱
*************************************************************************/

#include "text_clean.h"

namespace cap {

namespace {

// 返回 s[i] 起始的 UTF-8 码点字节长度（非法前缀按 1 处理）
inline size_t cpLenAt(const std::string& s, size_t i)
{
    unsigned char c = static_cast<unsigned char>(s[i]);
    if (c < 0x80) return 1;
    if ((c >> 5) == 0x6 && i + 1 < s.size()) return 2;
    if ((c >> 4) == 0xE && i + 2 < s.size()) return 3;
    if ((c >> 3) == 0x1E && i + 3 < s.size()) return 4;
    return 1;
}

// 常用标点/空白码点（UTF-8）——对应 python 正则 ^[\s。，、！？!?,.．·…—\-~～]+$
const char* const kPunctCps[] = {
    "\xEF\xBC\x8C", // ，
    "\xE3\x80\x82", // 。
    "\xE3\x80\x81", // 、
    "\xEF\xBC\x81", // ！
    "\xEF\xBC\x9F", // ？
    "\xEF\xBC\x8E", // ．
    "\xC2\xB7",     // ·
    "\xE2\x80\xA6", // …
    "\xE2\x80\x94", // —
    "\xEF\xBD\x9E", // ～
};

bool isPunctCp(const std::string& s, size_t i, size_t len)
{
    for (const char* p : kPunctCps) {
        size_t pl = (p[0] & 0x80) == 0 ? 1 : ((p[0] & 0xE0) == 0xC0 ? 2 : ((p[0] & 0xF0) == 0xE0 ? 3 : 4));
        if (pl == len && s.compare(i, len, p, pl) == 0)
            return true;
    }
    // ASCII 标点
    if (len == 1) {
        char c = s[i];
        if (c == '!' || c == '?' || c == ',' || c == '.' || c == '-' || c == '~')
            return true;
    }
    return false;
}

inline bool isSpaceCp(const std::string& s, size_t i, size_t len)
{
    if (len == 1) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
    }
    if (len == 3 && static_cast<unsigned char>(s[i]) == 0xE3 &&
        static_cast<unsigned char>(s[i + 1]) == 0x80 &&
        static_cast<unsigned char>(s[i + 2]) == 0x80)
        return true; // 全角空格 U+3000
    return false;
}

// 判断 s[i..i+len) 是否为句号 '。'
inline bool isIdeoFullStop(const std::string& s, size_t i)
{
    return i + 2 < s.size() &&
           static_cast<unsigned char>(s[i]) == 0xE3 &&
           static_cast<unsigned char>(s[i + 1]) == 0x80 &&
           static_cast<unsigned char>(s[i + 2]) == 0x82;
}

} // namespace

bool hasCjk(const std::string& utf8)
{
    for (size_t i = 0; i < utf8.size();) {
        size_t len = cpLenAt(utf8, i);
        if (len == 3) {
            unsigned char c1 = static_cast<unsigned char>(utf8[i]);
            unsigned char c2 = static_cast<unsigned char>(utf8[i + 1]);
            // U+2E80–U+9FFF（含 CJK 部首/汉字）与 U+3000–U+303F（CJK 标点）
            if (c1 == 0xE2 && c2 >= 0xBA) return true;
            if (c1 == 0xE3 && c2 <= 0xBF) return true;
            if (c1 >= 0xE4 && c1 <= 0xE9) return true; // U+4000–U+9FFF 主汉字区
        }
        i += len;
    }
    return false;
}

std::string sanitizeCaption(const std::string& text)
{
    if (text.empty()) return "";

    // 1) 连续句号压缩
    std::string step1;
    step1.reserve(text.size());
    for (size_t i = 0; i < text.size();) {
        size_t len = cpLenAt(text, i);
        if (isIdeoFullStop(text, i)) {
            step1.append("\xE3\x80\x82");
            i += 3;
            while (i < text.size() && isIdeoFullStop(text, i))
                i += 3;
        } else {
            step1.append(text, i, len);
            i += len;
        }
    }

    // 2) 剥除首部空白/标点
    size_t start = 0;
    while (start < step1.size()) {
        size_t len = cpLenAt(step1, start);
        if (isSpaceCp(step1, start, len) || isPunctCp(step1, start, len))
            start += len;
        else
            break;
    }

    // 3) 剥除尾部空白
    size_t end = step1.size();
    while (end > start) {
        // 从尾部回退一个码点
        size_t back = 1;
        while (back < end - start && (static_cast<unsigned char>(step1[end - back]) & 0xC0) == 0x80)
            ++back;
        size_t pos = end - back;
        size_t len = cpLenAt(step1, pos);
        if (isSpaceCp(step1, pos, len))
            end = pos;
        else
            break;
    }

    std::string out = step1.substr(start, end - start);
    if (out.empty()) return "";

    // 4) 纯标点/空白整体丢弃
    bool onlyPunct = true;
    for (size_t i = 0; i < out.size();) {
        size_t len = cpLenAt(out, i);
        if (!(isSpaceCp(out, i, len) || isPunctCp(out, i, len))) {
            onlyPunct = false;
            break;
        }
        i += len;
    }
    if (onlyPunct) return "";

    return out;
}

} // namespace cap
