/************************************************************************
* @FileName: device_registry.hpp
* @Description: 同账号多设备列表 —— SQLite 持久化的设备注册表
*
*   解决的问题：向日葵那类客户端，同一个手机号在不同电脑上登录后，
*   每台机器都能看到该账号下的全部设备。SFU 原本没有用户表，登录只到
*   "验证手机号"为止，不持久化任何账号/设备信息，所以做不出这个列表。
*
*   数据模型（刻意保持极简）：
*
*     devices(device_id PK, phone, peer_code, device_name, platform,
*             last_seen, last_ip)
*
*   - device_id 由客户端首次运行时生成并持久化（UUID），代表"这台机器"，
*     与 peerId 无关 —— peerId 每次会话都会变（host_<code>#<nonce>），
*     不能拿来当设备标识。
*   - phone 是归属账号。同一台机器换账号登录会更新 phone，等同于
*     "这台设备切换到了另一个账号"，旧账号里自然就看不到了。
*   - 在线判定纯看 last_seen：90 秒内有心跳即在线。不依赖 SFU 房间状态，
*     因为设备可能登录了但并没有在待命（也可能同时待命多个会话）。
*
*   存储用 SQLite amalgamation（deps/sqlite3），Windows/Linux 共用，
*   不依赖系统安装的 sqlite。
* @Version: 1.0.0
*************************************************************************/

#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "srv_logger.h"

struct sqlite3;

namespace srv {
namespace auth {

/** 一条设备记录。字段与 HTTP 响应一一对应。 */
struct DeviceRecord
{
    std::string deviceId;
    std::string phone;
    std::string peerCode;
    std::string deviceName;
    std::string platform;
    int64_t     lastSeen = 0;   ///< unix 秒
    std::string lastIp;
    bool        online = false; ///< 派生字段：lastSeen 在阈值内
};

/**
 * 在线判定的时间窗。客户端心跳间隔建议 30 秒，这里给 3 倍余量，
 * 避免一次网络抖动就把设备误判为离线。
 */
constexpr int64_t kOnlineWindowSec = 90;

class DeviceRegistry
{
public:
    DeviceRegistry() = default;
    ~DeviceRegistry();

    DeviceRegistry(const DeviceRegistry&) = delete;
    DeviceRegistry& operator=(const DeviceRegistry&) = delete;

    /**
     * 打开（或创建）数据库文件。失败时 log 并返回 false —— 调用方应当
     * 让注册表接口返回 503 而不是崩溃：设备列表是附加功能，不能因为它
     * 让整个 SFU 起不来。
     */
    bool open(const std::string& dbPath);

    bool isOpen() const { return _db != nullptr; }

    /**
     * 注册或更新一台设备。同一个 device_id 重复注册即更新（幂等），
     * 所以客户端可以放心地在每次登录、每次重连时调用。
     */
    bool upsert(const DeviceRecord& rec);

    /** 更新心跳时间。设备不存在时返回 false（提示客户端需要重新注册）。 */
    bool touch(const std::string& deviceId, int64_t now);

    /** 按账号列出全部设备，在线的排在前面，其次按 last_seen 倒序。 */
    std::vector<DeviceRecord> listByPhone(const std::string& phone, int64_t now);

    /** 删除一台设备（客户端"从账号移除这台设备"用）。 */
    bool remove(const std::string& deviceId, const std::string& phone);

    /** 当前 unix 秒。 */
    static int64_t nowSec();

private:
    bool exec(const char* sql);
    bool createSchema();

    sqlite3* _db = nullptr;
    mutable std::mutex _mutex;
};

} // namespace auth
} // namespace srv
