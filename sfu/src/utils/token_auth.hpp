/************************************************************************
* @Copyright: 2023-2024
* @FileName: token_auth.hpp
* @Description: Token 鉴权 - HMAC-SHA256 验签 + 过期校验
* @Version: 1.0.0
*************************************************************************/

#pragma once

#include <string>
#include <chrono>
#include <optional>
#include "nlohmann/json.hpp"
#include "openssl/hmac.h"
#include "openssl/sha.h"
#include "openssl/evp.h"
#include "srv_logger.h"

// Base64URL 解码（无 padding 变种）
namespace TokenUtils {

static const std::string BASE64URL_CHARS =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

inline std::string base64url_decode(const std::string& input) {
    std::string out;
    std::vector<int> T(256, -1);
    for (int i = 0; i < 64; i++) T[(unsigned char)BASE64URL_CHARS[i]] = i;

    int val = 0, valb = -8;
    for (unsigned char c : input) {
        if (T[c] == -1) break;
        val = (val << 6) + T[c];
        valb += 6;
        if (valb >= 0) {
            out.push_back(char((val >> valb) & 0xFF));
            valb -= 8;
        }
    }
    return out;
}

inline std::string hmac_sha256_hex(const std::string& key, const std::string& data) {
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int digest_len = 0;
    HMAC(EVP_sha256(),
         key.c_str(), (int)key.size(),
         (const unsigned char*)data.c_str(), data.size(),
         digest, &digest_len);

    // 转 hex
    char hex[EVP_MAX_MD_SIZE * 2 + 1];
    for (unsigned int i = 0; i < digest_len; i++)
        snprintf(hex + i * 2, 3, "%02x", digest[i]);
    return std::string(hex, digest_len * 2);
}

} // namespace TokenUtils

// Token payload 结构
struct TokenPayload {
    std::string appId;
    std::string userId;
    std::string roomId;
    std::string role;       // "host" | "audience" | "admin"
    int64_t     exp = 0;    // Unix 时间戳（秒）
};

// 验证结果
enum class TokenError {
    OK,
    MALFORMED,          // 格式错误
    APP_NOT_FOUND,      // appId 不存在
    SIGNATURE_INVALID,  // 签名错误
    EXPIRED,            // 已过期
    ROOM_MISMATCH,      // roomId 不匹配
    PEER_MISMATCH,      // userId != peerId
};

class TokenAuth {
public:
    // appId -> appSecret 映射（从 config.json 加载）
    using AppSecretMap = std::unordered_map<std::string, std::string>;

    TokenAuth() = default;

    void setAppSecrets(const AppSecretMap& secrets) {
        _appSecrets = secrets;
    }

    // 主验证函数
    // token     : query 参数 ?token=xxx
    // queryRoom : query 参数 ?roomId=xxx
    // queryPeer : query 参数 ?peerId=xxx
    TokenError verify(const std::string& token,
                      const std::string& queryRoom,
                      const std::string& queryPeer,
                      TokenPayload& outPayload) const
    {
        // token 格式: <header_b64>.<payload_b64>.<signature_hex>
        auto dot1 = token.find('.');
        auto dot2 = token.rfind('.');
        if (dot1 == std::string::npos || dot2 == std::string::npos || dot1 == dot2) {
            return TokenError::MALFORMED;
        }

        std::string headerB64  = token.substr(0, dot1);
        std::string payloadB64 = token.substr(dot1 + 1, dot2 - dot1 - 1);
        std::string sigHex     = token.substr(dot2 + 1);

        // 解析 payload JSON
        std::string payloadJson;
        try {
            payloadJson = TokenUtils::base64url_decode(payloadB64);
            auto j = nlohmann::json::parse(payloadJson);
            outPayload.appId  = j.value("appId",  "");
            outPayload.userId = j.value("userId", "");
            outPayload.roomId = j.value("roomId", "");
            outPayload.role   = j.value("role",   "audience");
            outPayload.exp    = j.value("exp",    (int64_t)0);
        } catch (...) {
            return TokenError::MALFORMED;
        }

        // 查找 appSecret
        auto it = _appSecrets.find(outPayload.appId);
        if (it == _appSecrets.end()) {
            SRV_LOGW("[TokenAuth] appId not found: %s", outPayload.appId.c_str());
            return TokenError::APP_NOT_FOUND;
        }
        const std::string& appSecret = it->second;

        // 验签: HMAC-SHA256(header.payload, appSecret)
        std::string signInput = headerB64 + "." + payloadB64;
        std::string expected  = TokenUtils::hmac_sha256_hex(appSecret, signInput);
        if (sigHex != expected) {
            SRV_LOGW("[TokenAuth] signature invalid for appId: %s", outPayload.appId.c_str());
            return TokenError::SIGNATURE_INVALID;
        }

        // 过期校验
        auto now = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        if (outPayload.exp > 0 && now > outPayload.exp) {
            SRV_LOGW("[TokenAuth] token expired for userId: %s", outPayload.userId.c_str());
            return TokenError::EXPIRED;
        }

        // 双重比对
        if (outPayload.roomId != queryRoom) {
            SRV_LOGW("[TokenAuth] roomId mismatch: token=%s query=%s",
                     outPayload.roomId.c_str(), queryRoom.c_str());
            return TokenError::ROOM_MISMATCH;
        }
        if (outPayload.userId != queryPeer) {
            SRV_LOGW("[TokenAuth] userId/peerId mismatch: token=%s query=%s",
                     outPayload.userId.c_str(), queryPeer.c_str());
            return TokenError::PEER_MISMATCH;
        }

        return TokenError::OK;
    }

private:
    AppSecretMap _appSecrets;
};
