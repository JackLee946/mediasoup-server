/************************************************************************
* @Copyright: 2023-2024
* @FileName: auth_controller.hpp
* @Description: 手机号验证码登录的 REST 接口
*
*   GET  /api/auth/provider   客户端查询当前 provider 及客户端所需参数
*   POST /api/auth/send-code  { "phone": "+8613800138000" }
*        mock -> { "success": true, "provider": "mock", "expiresIn": 300,
*                  "debugCode": "123456" }     // debugCode 仅开发回显时出现
*        firebase -> { "success": false, "errorCode": "CLIENT_SIDE_REQUIRED",
*                      "apiKey": "...", "projectId": "..." }
*        （Firebase 的短信必须由客户端 SDK 发，此接口只回传客户端所需参数）
*
*   POST /api/auth/verify     { "phone": "...", "code": "..." }        // mock
*                             { "idToken": "...", "phone": "..." }     // firebase
*        -> { "success": true, "token": "...", "userId": "...",
*             "phone": "...", "provider": "...", "expiresIn": 86400 }
*
*   所有接口都带 CORS 头，浏览器端可直接调用。
* @Version: 1.0.0
*************************************************************************/

#pragma once

#include "oatpp/web/server/api/ApiController.hpp"
#include "oatpp/macro/codegen.hpp"
#include "oatpp/macro/component.hpp"
#include "auth/auth_service.hpp"
#include "srv_logger.h"

#include OATPP_CODEGEN_BEGIN(ApiController)

class AuthController : public oatpp::web::server::api::ApiController
{
public:
    AuthController(OATPP_COMPONENT(std::shared_ptr<ObjectMapper>, objectMapper))
    : oatpp::web::server::api::ApiController(objectMapper) {}

private:
    typedef AuthController __ControllerType;

    OATPP_COMPONENT(std::shared_ptr<srv::auth::AuthService>, _auth);

    // parseBody / errorBody 是纯工具，DeviceController 也要用，
    // 放在 public 区避免两份实现漂移。
public:
    /** 统一构造 JSON 响应并附上 CORS 头 */
    std::shared_ptr<OutgoingResponse> jsonResponse(const Status& status, const nlohmann::json& body)
    {
        auto response = createResponse(status, body.dump());
        response->putHeader(Header::CONTENT_TYPE, "application/json; charset=utf-8");
        response->putHeader("Access-Control-Allow-Origin", "*");
        response->putHeader("Access-Control-Allow-Headers", "Content-Type, Authorization");
        response->putHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
        return response;
    }

    static nlohmann::json errorBody(const std::string& code, const std::string& msg)
    {
        nlohmann::json j;
        j["success"]   = false;
        j["errorCode"] = code;
        j["message"]   = msg;
        return j;
    }

    /** 从请求 body 解析 JSON；失败时 err 非空 */
    static nlohmann::json parseBody(const oatpp::String& body, std::string& err)
    {
        if (!body || body->empty()) {
            err = "empty request body";
            return nlohmann::json::object();
        }
        try {
            return nlohmann::json::parse(*body);
        } catch (const std::exception& e) {
            err = std::string("invalid JSON: ") + e.what();
            return nlohmann::json::object();
        }
    }

public:
    // 浏览器预检
    ENDPOINT_ASYNC("OPTIONS", "/api/auth/*", Option)
    {
        ENDPOINT_ASYNC_INIT(Option)

        Action act() override
        {
            auto response = controller->createResponse(Status::CODE_204, "");
            response->putHeader("Access-Control-Allow-Origin", "*");
            response->putHeader("Access-Control-Allow-Headers", "Content-Type, Authorization");
            response->putHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
            response->putHeader("Access-Control-Max-Age", "86400");
            return _return(response);
        }
    };

    // ---- GET /api/auth/provider ----
    ENDPOINT_ASYNC("GET", "/api/auth/provider", ProviderInfo)
    {
        ENDPOINT_ASYNC_INIT(ProviderInfo)

        Action act() override
        {
            const auto& cfg = controller->_auth->config();
            nlohmann::json j;
            j["success"]       = true;
            j["enabled"]       = cfg.enabled;
            j["provider"]      = cfg.provider;
            j["enforceOnJoin"] = cfg.enforceOnJoin;
            if (cfg.isFirebase()) {
                // 客户端需要这些参数初始化 Firebase SDK
                j["apiKey"]    = cfg.firebase.apiKey;
                j["projectId"] = cfg.firebase.projectId;
            }
            return _return(controller->jsonResponse(Status::CODE_200, j));
        }
    };

    // ---- POST /api/auth/send-code ----
    ENDPOINT_ASYNC("POST", "/api/auth/send-code", SendCode)
    {
        ENDPOINT_ASYNC_INIT(SendCode)

        Action act() override
        {
            return request->readBodyToStringAsync().callbackTo(&SendCode::onBody);
        }

        Action onBody(const oatpp::String& body)
        {
            std::string parseErr;
            const auto j = controller->parseBody(body, parseErr);
            if (!parseErr.empty()) {
                return _return(controller->jsonResponse(Status::CODE_400,
                    AuthController::errorBody("BAD_REQUEST", parseErr)));
            }
            return _return(controller->handleSendCode(j));
        }
    };

    // ---- POST /api/auth/verify ----
    ENDPOINT_ASYNC("POST", "/api/auth/verify", Verify)
    {
        ENDPOINT_ASYNC_INIT(Verify)

        Action act() override
        {
            return request->readBodyToStringAsync().callbackTo(&Verify::onBody);
        }

        Action onBody(const oatpp::String& body)
        {
            std::string parseErr;
            const auto j = controller->parseBody(body, parseErr);
            if (!parseErr.empty()) {
                return _return(controller->jsonResponse(Status::CODE_400,
                    AuthController::errorBody("BAD_REQUEST", parseErr)));
            }
            return _return(controller->handleVerify(j));
        }
    };

private:
    std::shared_ptr<OutgoingResponse> handleSendCode(const nlohmann::json& j)
    {
        const std::string phone = j.value("phone", std::string());
        if (phone.empty()) {
            return jsonResponse(Status::CODE_400,
                errorBody("INVALID_ARGUMENT", "phone is required"));
        }

        nlohmann::json extra = nlohmann::json::object();
        const auto r = _auth->sendCode(phone, extra);

        nlohmann::json out;
        out["success"] = r.ok;
        if (r.ok) {
            out["provider"] = r.provider;
            for (auto it = extra.begin(); it != extra.end(); ++it) {
                out[it.key()] = it.value();
            }
            return jsonResponse(Status::CODE_200, out);
        }

        // Firebase 分支不是错误，而是"必须客户端发码"，把参数带回去
        if (r.errorCode == "NOT_SUPPORTED") {
            out["errorCode"]      = "CLIENT_SIDE_REQUIRED";
            out["message"]        = r.errorMessage;
            out["clientSideSend"] = true;
            if (extra.contains("apiKey"))    out["apiKey"]    = extra["apiKey"];
            if (extra.contains("projectId")) out["projectId"] = extra["projectId"];
            return jsonResponse(Status::CODE_200, out);
        }

        out["errorCode"] = r.errorCode;
        out["message"]   = r.errorMessage;
        if (extra.contains("retryAfterSec")) out["retryAfterSec"] = extra["retryAfterSec"];

        const int code = (r.errorCode == "TOO_FREQUENT") ? 429 : 400;
        const char* desc = (code == 429) ? "Too Many Requests" : "Bad Request";
        return jsonResponse(Status(code, desc), out);
    }

    std::shared_ptr<OutgoingResponse> handleVerify(const nlohmann::json& j)
    {
        // Mock 传 code，Firebase 传 idToken，统一当作 input
        std::string input = j.value("idToken", std::string());
        if (input.empty()) input = j.value("code", std::string());
        const std::string phone  = j.value("phone", std::string());
        const std::string roomId = j.value("roomId", std::string());
        // RayDesk 这类客户端的 peerId 是自己生成的（ctrl_xxx / host_xxx），
        // 允许登录时就把 peerId 绑进 token，否则进房时 token 的 sub 对不上。
        const std::string peerId = j.value("peerId", std::string());

        if (input.empty()) {
            return jsonResponse(Status::CODE_400,
                errorBody("INVALID_ARGUMENT", "code or idToken is required"));
        }

        std::string token;
        const auto r = _auth->login(input, phone, roomId, token, peerId);

        if (!r.ok) {
            const bool badRequest =
                (r.errorCode == "INVALID_ARGUMENT" || r.errorCode == "INVALID_PHONE");
            const Status st = badRequest ? Status::CODE_400 : Status::CODE_401;
            return jsonResponse(st,
                errorBody(r.errorCode.empty() ? "AUTH_FAILED" : r.errorCode, r.errorMessage));
        }

        nlohmann::json out;
        out["success"]   = true;
        out["token"]     = token;
        out["userId"]    = r.userId;
        out["phone"]     = r.phone;
        out["provider"]  = r.provider;
        out["expiresIn"] = _auth->config().sessionTtlSec;
        if (!r.displayName.empty()) out["displayName"] = r.displayName;

        SRV_LOGI("[Auth] login ok provider=%s userId=%s",
                 r.provider.c_str(), r.userId.c_str());
        return jsonResponse(Status::CODE_200, out);
    }
};

#include OATPP_CODEGEN_END(ApiController)
