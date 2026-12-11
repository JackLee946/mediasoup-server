/************************************************************************
* @FileName: device_controller.hpp
* @Description: 同账号设备列表的 HTTP 接口
*
*   三个接口，全部要求请求头带 `Authorization: Bearer <token>`
*   （token 由 /api/auth/verify 签发）：
*
*     POST /api/devices/register   登录后上报/更新本机信息
*     POST /api/devices/heartbeat  定期刷新在线时间
*     GET  /api/devices/list       拉取同账号全部设备
*     POST /api/devices/remove     从账号移除一台设备
*
*   身份一律取自 token 里的 phone，**不接受请求体里的 phone** ——
*   否则任何人都能拿自己的 token 去查别人的设备列表。
*
*   注册顺序注意：与 AuthController 一样必须排在 RoomsController 之前，
*   后者有一条 GET /* 的 tail 通配会吞掉所有 GET 请求。
* @Version: 1.0.0
*************************************************************************/

#pragma once

#include "oatpp/web/server/api/ApiController.hpp"
#include "oatpp/macro/codegen.hpp"
#include "oatpp/macro/component.hpp"
#include "auth/auth_service.hpp"
#include "auth/device_registry.hpp"
#include "controller/auth_controller.hpp"
#include "json.hpp"
#include "srv_logger.h"

#include OATPP_CODEGEN_BEGIN(ApiController)

class DeviceController : public oatpp::web::server::api::ApiController
{
public:
    DeviceController(OATPP_COMPONENT(std::shared_ptr<ObjectMapper>, objectMapper))
    : oatpp::web::server::api::ApiController(objectMapper) {}

private:
    typedef DeviceController __ControllerType;

    OATPP_COMPONENT(std::shared_ptr<srv::auth::AuthService>, _auth);
    OATPP_COMPONENT(std::shared_ptr<srv::auth::DeviceRegistry>, _registry);

private:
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

    /**
     * 从 Authorization 头解析并校验 token，取出账号手机号。
     * 失败时返回空字符串，调用方直接回 401。
     */
    std::string phoneFromRequest(const std::shared_ptr<IncomingRequest>& request)
    {
        const auto auth = request->getHeader("Authorization");
        if (!auth) {
            return {};
        }
        const std::string raw = *auth;
        static const std::string kPrefix = "Bearer ";
        if (raw.size() <= kPrefix.size()
            || raw.compare(0, kPrefix.size(), kPrefix) != 0) {
            return {};
        }
        const std::string token = raw.substr(kPrefix.size());

        srv::auth::SessionPayload payload;
        std::string err;
        if (!_auth->tokenSigner().verify(token, payload, &err)) {
            SRV_LOGW("[Devices] token verify failed: %s", err.c_str());
            return {};
        }
        // mock provider 的 userId 就是 phone；firebase 下 userId 是 uid，
        // 这时用 payload.phone 作为账号键，保证设备按手机号归集。
        return payload.phone.empty() ? payload.userId : payload.phone;
    }

    std::string clientIp(const std::shared_ptr<IncomingRequest>& request)
    {
        const auto xff = request->getHeader("X-Forwarded-For");
        // oatpp::String 的 operator-> 返回 std::string*，所以判空/取内容要走 *xff。
        // 原来写 xff->getSize() / xff->c_str() 会编译失败：std::string 没有这两个成员。
        if (xff && !xff->empty()) {
            const std::string v = *xff;
            const auto comma = v.find(',');
            return comma == std::string::npos ? v : v.substr(0, comma);
        }
        const auto conn = request->getConnection();
        // oatpp 不直接暴露对端地址给 controller，这里留空；
        // 真正需要审计时在 app.cpp 的反向代理层注入 X-Forwarded-For。
        (void)conn;
        return {};
    }

public:
    // ---- POST /api/devices/register ----
    ENDPOINT_ASYNC("POST", "/api/devices/register", Register)
    {
        ENDPOINT_ASYNC_INIT(Register)

        Action act() override
        {
            return request->readBodyToStringAsync().callbackTo(&Register::onBody);
        }

        Action onBody(const oatpp::String& body)
        {
            std::string err;
            const auto j = AuthController::parseBody(body, err);
            if (!err.empty()) {
                return _return(controller->jsonResponse(
                    Status::CODE_400, errorBody("BAD_REQUEST", err)));
            }

            const std::string phone = controller->phoneFromRequest(request);
            if (phone.empty()) {
                return _return(controller->jsonResponse(
                    Status::CODE_401, errorBody("UNAUTHORIZED", "missing or invalid token")));
            }

            srv::auth::DeviceRecord rec;
            rec.deviceId   = j.value("deviceId", std::string());
            rec.peerCode   = j.value("peerCode", std::string());
            rec.deviceName = j.value("deviceName", std::string());
            rec.platform   = j.value("platform", std::string());
            rec.phone      = phone;   // 账号来自 token，不接受请求体覆盖
            rec.lastSeen   = srv::auth::DeviceRegistry::nowSec();
            rec.lastIp     = controller->clientIp(request);

            if (rec.deviceId.empty() || rec.peerCode.empty()) {
                return _return(controller->jsonResponse(
                    Status::CODE_400,
                    errorBody("INVALID_ARGUMENT", "deviceId and peerCode are required")));
            }

            if (!controller->_registry->upsert(rec)) {
                return _return(controller->jsonResponse(
                    Status::CODE_503, errorBody("STORAGE_ERROR", "device registry unavailable")));
            }

            nlohmann::json out;
            out["success"] = true;
            out["online"]  = true;
            out["lastSeen"] = rec.lastSeen;
            return _return(controller->jsonResponse(Status::CODE_200, out));
        }
    };

    // ---- POST /api/devices/heartbeat ----
    ENDPOINT_ASYNC("POST", "/api/devices/heartbeat", Heartbeat)
    {
        ENDPOINT_ASYNC_INIT(Heartbeat)

        Action act() override
        {
            return request->readBodyToStringAsync().callbackTo(&Heartbeat::onBody);
        }

        Action onBody(const oatpp::String& body)
        {
            std::string err;
            const auto j = AuthController::parseBody(body, err);
            if (!err.empty()) {
                return _return(controller->jsonResponse(
                    Status::CODE_400, errorBody("BAD_REQUEST", err)));
            }

            const std::string phone = controller->phoneFromRequest(request);
            if (phone.empty()) {
                return _return(controller->jsonResponse(
                    Status::CODE_401, errorBody("UNAUTHORIZED", "missing or invalid token")));
            }

            const std::string deviceId = j.value("deviceId", std::string());
            if (deviceId.empty()) {
                return _return(controller->jsonResponse(
                    Status::CODE_400, errorBody("INVALID_ARGUMENT", "deviceId is required")));
            }

            const int64_t now = srv::auth::DeviceRegistry::nowSec();
            if (!controller->_registry->touch(deviceId, now)) {
                // 设备不在表里：让客户端重新 register，而不是静默成功。
                // 常见于服务端换了数据库文件、或设备被从账号移除过。
                return _return(controller->jsonResponse(
                    Status::CODE_404, errorBody("DEVICE_NOT_FOUND", "re-register required")));
            }

            nlohmann::json out;
            out["success"] = true;
            out["lastSeen"] = now;
            return _return(controller->jsonResponse(Status::CODE_200, out));
        }
    };

    // ---- GET /api/devices/list ----
    ENDPOINT_ASYNC("GET", "/api/devices/list", List)
    {
        ENDPOINT_ASYNC_INIT(List)

        Action act() override
        {
            const std::string phone = controller->phoneFromRequest(request);
            if (phone.empty()) {
                return _return(controller->jsonResponse(
                    Status::CODE_401, errorBody("UNAUTHORIZED", "missing or invalid token")));
            }

            const int64_t now = srv::auth::DeviceRegistry::nowSec();
            const auto devices = controller->_registry->listByPhone(phone, now);

            nlohmann::json arr = nlohmann::json::array();
            int onlineCount = 0;
            for (const auto& d : devices) {
                nlohmann::json item;
                item["deviceId"]   = d.deviceId;
                item["peerCode"]   = d.peerCode;
                item["deviceName"] = d.deviceName;
                item["platform"]   = d.platform;
                item["online"]     = d.online;
                item["lastSeen"]   = d.lastSeen;
                // 相对秒数比时间戳对客户端更友好，省得每个界面自己做时区换算
                item["lastSeenAgoSec"] = d.lastSeen > 0 ? (now - d.lastSeen) : -1;
                arr.push_back(std::move(item));
                if (d.online) {
                    ++onlineCount;
                }
            }

            nlohmann::json out;
            out["success"] = true;
            out["phone"]   = phone;
            out["devices"] = arr;
            out["onlineWindowSec"] = srv::auth::kOnlineWindowSec;
            out["onlineCount"] = onlineCount;
            return _return(controller->jsonResponse(Status::CODE_200, out));
        }
    };

    // ---- POST /api/devices/remove ----
    ENDPOINT_ASYNC("POST", "/api/devices/remove", Remove)
    {
        ENDPOINT_ASYNC_INIT(Remove)

        Action act() override
        {
            return request->readBodyToStringAsync().callbackTo(&Remove::onBody);
        }

        Action onBody(const oatpp::String& body)
        {
            std::string err;
            const auto j = AuthController::parseBody(body, err);
            if (!err.empty()) {
                return _return(controller->jsonResponse(
                    Status::CODE_400, errorBody("BAD_REQUEST", err)));
            }

            const std::string phone = controller->phoneFromRequest(request);
            if (phone.empty()) {
                return _return(controller->jsonResponse(
                    Status::CODE_401, errorBody("UNAUTHORIZED", "missing or invalid token")));
            }

            const std::string deviceId = j.value("deviceId", std::string());
            if (deviceId.empty()) {
                return _return(controller->jsonResponse(
                    Status::CODE_400, errorBody("INVALID_ARGUMENT", "deviceId is required")));
            }

            const bool ok = controller->_registry->remove(deviceId, phone);
            nlohmann::json out;
            out["success"] = ok;
            if (!ok) {
                out["errorCode"] = "DEVICE_NOT_FOUND";
                out["message"]   = "no such device under this account";
            }
            return _return(controller->jsonResponse(
                ok ? Status::CODE_200 : Status::CODE_404, out));
        }
    };
};

#include OATPP_CODEGEN_END(ApiController)
