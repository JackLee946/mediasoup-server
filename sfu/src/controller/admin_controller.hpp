/************************************************************************
* @Copyright: 2023-2024
* @FileName: admin_controller.hpp
* @Description: 管理 REST API（房间管理、用量查询、Peer 踢出）
*               仅允许 Admin Token 访问，与业务 Token 分开
* @Version: 1.0.0
*************************************************************************/

#pragma once

#include "oatpp/web/server/api/ApiController.hpp"
#include "oatpp/macro/codegen.hpp"
#include "oatpp/macro/component.hpp"
#include "dto/dtos.hpp"
#include "dto/config.hpp"
#include "utils/statistics.hpp"
#include "rooms/lobby.hpp"
#include "srv_logger.h"

#include OATPP_CODEGEN_BEGIN(ApiController)

class AdminController : public oatpp::web::server::api::ApiController
{
public:
    AdminController(OATPP_COMPONENT(std::shared_ptr<ObjectMapper>, objectMapper))
    : oatpp::web::server::api::ApiController(objectMapper) {}

private:
    typedef AdminController __ControllerType;

    OATPP_COMPONENT(oatpp::Object<ConfigDto>,    _appConfig);
    OATPP_COMPONENT(std::shared_ptr<Statistics>, _statistics);
    OATPP_COMPONENT(std::shared_ptr<Lobby>,      _lobby);

    // Admin Token 鉴权（简单 Bearer 检查，与业务 Token 独立）
    bool verifyAdminToken(const std::shared_ptr<IncomingRequest>& req) const {
        auto auth = req->getHeader("Authorization");
        if (!auth) return false;
        std::string val = auth->std_str();
        const std::string prefix = "Bearer ";
        if (val.rfind(prefix, 0) != 0) return false;
        std::string token = val.substr(prefix.size());
        // 从环境变量 ADMIN_TOKEN 读取（生产环境建议用 config.json）
        const char* adminToken = std::getenv("ADMIN_TOKEN");
        if (!adminToken) return false;
        return token == std::string(adminToken);
    }

public:
    // ---- GET /api/rooms ----
    // 列出所有活跃 Room
    ENDPOINT_ASYNC("GET", "/api/rooms", listRooms)
    {
        ENDPOINT_ASYNC_INIT(listRooms)

        Action act() override {
            if (!controller->verifyAdminToken(request)) {
                return _return(controller->createResponse(Status::CODE_401, "Unauthorized"));
            }

            auto rooms = oatpp::List<oatpp::Object<RoomInfoDto>>::createShared();
            // Lobby 暴露活跃 roomId 列表
            auto roomIds = controller->_lobby->getRoomIds();
            for (const auto& rid : roomIds) {
                auto info = RoomInfoDto::createShared();
                info->roomId    = rid.c_str();
                info->peerCount = (uint32_t)controller->_lobby->getRoomPeerCount(rid);
                info->recording = false; // TODO: 接入录制状态
                rooms->push_back(info);
            }

            OATPP_COMPONENT(std::shared_ptr<oatpp::data::mapping::ObjectMapper>, mapper);
            return _return(controller->createDtoResponse(Status::CODE_200, rooms));
        }
    };

    // ---- DELETE /api/rooms/{roomId}/peers/{peerId} ----
    // 踢出指定 Peer
    ENDPOINT_ASYNC("DELETE", "/api/rooms/{roomId}/peers/{peerId}", kickPeer)
    {
        ENDPOINT_ASYNC_INIT(kickPeer)

        Action act() override {
            if (!controller->verifyAdminToken(request)) {
                return _return(controller->createResponse(Status::CODE_401, "Unauthorized"));
            }

            auto roomId = request->getPathVariable("roomId");
            auto peerId = request->getPathVariable("peerId");

            bool ok = controller->_lobby->kickPeer(roomId->std_str(), peerId->std_str(), "kicked by admin");
            if (!ok) {
                return _return(controller->createResponse(Status::CODE_404, "Peer not found"));
            }

            SRV_LOGI("[Admin] kicked peerId=%s from roomId=%s", peerId->c_str(), roomId->c_str());
            return _return(controller->createResponse(Status::CODE_200, "OK"));
        }
    };

    // ---- DELETE /api/rooms/{roomId} ----
    // 关闭整个 Room
    ENDPOINT_ASYNC("DELETE", "/api/rooms/{roomId}", closeRoom)
    {
        ENDPOINT_ASYNC_INIT(closeRoom)

        Action act() override {
            if (!controller->verifyAdminToken(request)) {
                return _return(controller->createResponse(Status::CODE_401, "Unauthorized"));
            }

            auto roomId = request->getPathVariable("roomId");
            bool ok = controller->_lobby->closeRoom(roomId->std_str());
            if (!ok) {
                return _return(controller->createResponse(Status::CODE_404, "Room not found"));
            }

            SRV_LOGI("[Admin] closed roomId=%s", roomId->c_str());
            return _return(controller->createResponse(Status::CODE_200, "OK"));
        }
    };

    // ---- GET /api/stats?appId=&from=&to= ----
    // 查询指定 appId 在时间段 [from, to] 的用量，返回 JSON
    ENDPOINT_ASYNC("GET", "/api/stats", getStats)
    {
        ENDPOINT_ASYNC_INIT(getStats)

        Action act() override {
            if (!controller->verifyAdminToken(request)) {
                return _return(controller->createResponse(Status::CODE_401, "Unauthorized"));
            }

            auto appId  = request->getQueryParameter("appId", "");
            auto fromStr = request->getQueryParameter("from",  "0");
            auto toStr   = request->getQueryParameter("to",   "9999999999");

            int64_t from = std::stoll(fromStr->std_str());
            int64_t to   = std::stoll(toStr->std_str());

            auto stats = controller->_statistics->queryStats(appId->std_str(), from, to);
            return _return(controller->createDtoResponse(Status::CODE_200, stats));
        }
    };

    // ---- GET /api/health ----
    // 健康检查（无需鉴权）
    ENDPOINT_ASYNC("GET", "/api/health", health)
    {
        ENDPOINT_ASYNC_INIT(health)
        Action act() override {
            return _return(controller->createResponse(Status::CODE_200, "OK"));
        }
    };
};

#include OATPP_CODEGEN_END(ApiController)
