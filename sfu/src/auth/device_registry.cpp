#include "auth/device_registry.hpp"

#include <chrono>

// sqlite3 只在这个编译单元里可见：它的头文件很大（64 万行级），
// 塞进其它源文件会显著拖慢编译，也容易和已有的宏冲突。
#include "sqlite3.h"

namespace srv {
namespace auth {

namespace {

int64_t toInt64(sqlite3_stmt* st, int col)
{
    return sqlite3_column_int64(st, col);
}

std::string toText(sqlite3_stmt* st, int col)
{
    const unsigned char* p = sqlite3_column_text(st, col);
    return p ? std::string(reinterpret_cast<const char*>(p)) : std::string();
}

} // namespace

DeviceRegistry::~DeviceRegistry()
{
    std::lock_guard<std::mutex> lk(_mutex);
    if (_db) {
        sqlite3_close(_db);
        _db = nullptr;
    }
}

int64_t DeviceRegistry::nowSec()
{
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

bool DeviceRegistry::open(const std::string& dbPath)
{
    std::lock_guard<std::mutex> lk(_mutex);
    if (_db) {
        return true;
    }

    // FULLMUTEX：注册表会被 HTTP 工作线程并发访问，让 sqlite 自己串行化，
    // 这里再加一层 std::mutex 是为了保护 _db 指针本身与建表流程。
    const int rc = sqlite3_open_v2(dbPath.c_str(), &_db,
                                   SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
                                   nullptr);
    if (rc != SQLITE_OK) {
        SRV_LOGE("[DeviceRegistry] sqlite3_open_v2 failed: %s (path=%s)",
                 _db ? sqlite3_errmsg(_db) : "unknown", dbPath.c_str());
        if (_db) {
            sqlite3_close(_db);
            _db = nullptr;
        }
        return false;
    }

    // WAL 让读写不互相阻塞；NORMAL 在崩溃时最多丢最后一个事务，
    // 对"设备列表"这种可重建的数据完全够用。
    exec("PRAGMA journal_mode=WAL;");
    exec("PRAGMA synchronous=NORMAL;");

    if (!createSchema()) {
        sqlite3_close(_db);
        _db = nullptr;
        return false;
    }

    SRV_LOGI("[DeviceRegistry] opened %s", dbPath.c_str());
    return true;
}

bool DeviceRegistry::exec(const char* sql)
{
    if (!_db) {
        return false;
    }
    char* err = nullptr;
    const int rc = sqlite3_exec(_db, sql, nullptr, nullptr, &err);
    if (rc != SQLITE_OK) {
        SRV_LOGE("[DeviceRegistry] exec failed: %s (sql=%s)", err ? err : "unknown", sql);
        if (err) {
            sqlite3_free(err);
        }
        return false;
    }
    return true;
}

bool DeviceRegistry::createSchema()
{
    return exec(
        "CREATE TABLE IF NOT EXISTS devices ("
        "  device_id   TEXT PRIMARY KEY,"
        "  phone       TEXT NOT NULL,"
        "  peer_code   TEXT NOT NULL,"
        "  device_name TEXT NOT NULL,"
        "  platform    TEXT NOT NULL,"
        "  last_seen   INTEGER NOT NULL,"
        "  last_ip     TEXT"
        ");")
        && exec("CREATE INDEX IF NOT EXISTS idx_devices_phone ON devices(phone);");
}

bool DeviceRegistry::upsert(const DeviceRecord& rec)
{
    std::lock_guard<std::mutex> lk(_mutex);
    if (!_db) {
        return false;
    }

    // 用 ON CONFLICT 而不是 INSERT OR REPLACE：后者会先删再插，
    // 触发外键/索引重建，而且语义上是"替换"不是"更新"。
    static const char* kSql =
        "INSERT INTO devices (device_id, phone, peer_code, device_name, platform, last_seen, last_ip)"
        " VALUES (?,?,?,?,?,?,?)"
        " ON CONFLICT(device_id) DO UPDATE SET"
        "   phone=excluded.phone,"
        "   peer_code=excluded.peer_code,"
        "   device_name=excluded.device_name,"
        "   platform=excluded.platform,"
        "   last_seen=excluded.last_seen,"
        "   last_ip=excluded.last_ip;";

    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(_db, kSql, -1, &st, nullptr) != SQLITE_OK) {
        SRV_LOGE("[DeviceRegistry] prepare upsert failed: %s", sqlite3_errmsg(_db));
        return false;
    }

    sqlite3_bind_text(st, 1, rec.deviceId.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, rec.phone.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 3, rec.peerCode.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 4, rec.deviceName.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 5, rec.platform.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 6, rec.lastSeen);
    sqlite3_bind_text(st, 7, rec.lastIp.c_str(), -1, SQLITE_TRANSIENT);

    const int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) {
        SRV_LOGE("[DeviceRegistry] upsert failed: %s", sqlite3_errmsg(_db));
        return false;
    }
    return true;
}

bool DeviceRegistry::touch(const std::string& deviceId, int64_t now)
{
    std::lock_guard<std::mutex> lk(_mutex);
    if (!_db) {
        return false;
    }

    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(_db, "UPDATE devices SET last_seen=? WHERE device_id=?;", -1, &st,
                           nullptr) != SQLITE_OK) {
        return false;
    }
    sqlite3_bind_int64(st, 1, now);
    sqlite3_bind_text(st, 2, deviceId.c_str(), -1, SQLITE_TRANSIENT);

    const int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) {
        return false;
    }
    // changes()==0 说明这台设备不在表里（换了数据库 / 被移除过），
    // 让调用方回一个明确错误，客户端据此重新 register。
    return sqlite3_changes(_db) > 0;
}

std::vector<DeviceRecord> DeviceRegistry::listByPhone(const std::string& phone, int64_t now)
{
    std::lock_guard<std::mutex> lk(_mutex);
    std::vector<DeviceRecord> out;
    if (!_db) {
        return out;
    }

    // 在线的排前面：SQLite 里直接按表达式排序，省一次内存重排。
    const int64_t onlineSince = now - kOnlineWindowSec;
    static const char* kSql =
        "SELECT device_id, phone, peer_code, device_name, platform, last_seen, last_ip"
        " FROM devices WHERE phone=?"
        " ORDER BY (last_seen >= ?) DESC, last_seen DESC;";

    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(_db, kSql, -1, &st, nullptr) != SQLITE_OK) {
        SRV_LOGE("[DeviceRegistry] prepare list failed: %s", sqlite3_errmsg(_db));
        return out;
    }
    sqlite3_bind_text(st, 1, phone.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 2, onlineSince);

    while (sqlite3_step(st) == SQLITE_ROW) {
        DeviceRecord r;
        r.deviceId   = toText(st, 0);
        r.phone      = toText(st, 1);
        r.peerCode   = toText(st, 2);
        r.deviceName = toText(st, 3);
        r.platform   = toText(st, 4);
        r.lastSeen   = toInt64(st, 5);
        r.lastIp     = toText(st, 6);
        r.online     = (r.lastSeen >= onlineSince);
        out.push_back(std::move(r));
    }
    sqlite3_finalize(st);
    return out;
}

bool DeviceRegistry::remove(const std::string& deviceId, const std::string& phone)
{
    std::lock_guard<std::mutex> lk(_mutex);
    if (!_db) {
        return false;
    }

    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(_db, "DELETE FROM devices WHERE device_id=? AND phone=?;", -1, &st,
                           nullptr) != SQLITE_OK) {
        return false;
    }
    sqlite3_bind_text(st, 1, deviceId.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, phone.c_str(), -1, SQLITE_TRANSIENT);

    const int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    return rc == SQLITE_DONE && sqlite3_changes(_db) > 0;
}

} // namespace auth
} // namespace srv
