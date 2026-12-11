/************************************************************************
* @Copyright: 2023-2024
* @FileName:
* @Description: RTC-SFU
* @Version: 1.0.0
* @Author: Jackie Ou
* @CreateTime: 2023-11-1
*************************************************************************/

#ifndef _WIN32
#include <sys/unistd.h>
#include <sys/wait.h>
#endif
#include <iostream>
#include <atomic>
#include <string>
#include <cctype>
#include <cstdlib>
#include "engine.h"
#include "config.h"
#include "controller/statistics_controller.hpp"
#include "controller/rooms_controller.hpp"
#include "controller/auth_controller.hpp"
#include "controller/device_controller.hpp"
#include "controller/admin_controller.hpp"
#include "controller/static_files_controller.hpp"
#include "srv_logger.h"
#include "srv_crash_handler.h"
#include "app_component.hpp"
#include "oatpp/Environment.hpp"
#include "oatpp/network/Server.hpp"
#include "oatpp/web/server/HttpRouter.hpp"

#ifndef _WIN32
int32_t writePidFile(const std::string& pidFile)
{
    // -rw-r--r--
    // 644
    int mode = S_IRUSR | S_IWUSR |  S_IRGRP | S_IROTH;

    int fd;
    // open pid file
    if ((fd = ::open(pidFile.c_str(), O_WRONLY | O_CREAT, mode)) == -1) {
        SRV_LOGE("open pid file: %s", pidFile.c_str());
        return -1;
    }

    // require write lock
    struct flock lock;

    lock.l_type = F_WRLCK; // F_RDLCK, F_WRLCK, F_UNLCK
    lock.l_start = 0; // type offset, relative to l_whence
    lock.l_whence = SEEK_SET;  // SEEK_SET, SEEK_CUR, SEEK_END
    lock.l_len = 0;

    if (fcntl(fd, F_SETLK, &lock) == -1) {
        if (errno == EACCES || errno == EAGAIN) {
            ::close(fd);
            SRV_LOGE("sfu is already running");
            return -1;
        }
        SRV_LOGE("access to pid file: %s", pidFile.c_str());
        return -1;
    }

    // truncate file
    if (ftruncate(fd, 0) != 0) {
        SRV_LOGE("truncate pid file: %s", pidFile.c_str());
        return -1;
    }

    // write the pid
    std::string pid = std::to_string(getpid());
    if (write(fd, pid.c_str(), pid.length()) != (int)pid.length()) {
        SRV_LOGE("write pid: %s to file: %s", pid.c_str(), pidFile.c_str());
        return -1;
    }

    // auto close when fork child process.
    int val;
    if ((val = fcntl(fd, F_GETFD, 0)) < 0) {
        SRV_LOGE("fcntl fd: %d", fd);
        return -1;
    }
    val |= FD_CLOEXEC;
    if (fcntl(fd, F_SETFD, val) < 0) {
        SRV_LOGE("lock file: %s fd: %d", pidFile.c_str(), fd);
        return -1;
    }

    SRV_LOGD("write pid: %s to %s success!", pid.c_str(), pidFile.c_str());

    return 0;
}
#endif // !_WIN32

void run(const oatpp::base::CommandLineArguments& cmdArgs)
{
    /* Register Components in scope of run() method */
    AppComponent components(cmdArgs);

    /* Get router component */
    OATPP_COMPONENT(std::shared_ptr<oatpp::web::server::HttpRouter>, router);

    /*
     * 路由注册顺序有讲究：oatpp 的 Router::getRoute() 是按声明顺序线性遍历、
     * 返回第一个匹配项，而 RoomsController 的 "GET /*" 是 tail 通配，
     * 会吞掉一切 GET 路径。所以精确路径的控制器必须注册在它之前，
     * 否则 GET /api/auth/provider 会被当成 WebSocket 握手（返回 400）。
     *
     * 顺序约定：
     *   auth → device → statistics → admin → static(/admin/*) → rooms(GET /*)
     *
     * static 必须排在 statistics **之后**：统计接口的默认路径就是
     * "admin/stats.json"（见本文件 appConfig 的 statisticsUrl），
     * 若 static 在前，"GET /admin/*" 会把它一并吞掉。
     */
    {
        OATPP_COMPONENT(std::shared_ptr<srv::auth::AuthService>, authService);
        if (authService) {
            auto ac = std::make_shared<AuthController>();
            router->addController(ac);
        }
    }

    // 设备列表接口：同样必须排在 RoomsController 之前（见上面的注释）。
    {
        OATPP_COMPONENT(std::shared_ptr<srv::auth::DeviceRegistry>, deviceRegistry);
        if (deviceRegistry) {
            auto dc = std::make_shared<DeviceController>();
            router->addController(dc);
        }
    }

    auto sc = std::make_shared<StatisticsController>();
    router->addController(sc);

    // 后台管理 API 与静态页面（/api/admin/*、/admin/*）
    {
        OATPP_COMPONENT(std::shared_ptr<srv::auth::AdminConfig>, adminConfig);
        if (adminConfig && adminConfig->enabled) {
            auto ac = std::make_shared<AdminController>();
            router->addController(ac);

            auto fc = std::make_shared<StaticFilesController>();
            router->addController(fc);
        } else {
            SRV_LOGI("[Admin] disabled (admin.enabled=false) — /admin and /api/admin/* not served");
        }
    }

    /* Create RoomsController and add all of its endpoints to router */
    auto rc = std::make_shared<RoomsController>();
    router->addController(rc);

    /* Get connection handler component */
    OATPP_COMPONENT(std::shared_ptr<oatpp::network::ConnectionHandler>, connectionHandler, "http");

    /* Get connection provider component */
    OATPP_COMPONENT(std::shared_ptr<oatpp::network::ServerConnectionProvider>, connectionProvider);
    
    /* Create server which takes provided TCP connections and passes them to HTTP connection handler */
    oatpp::network::Server server(connectionProvider, connectionHandler);

    std::thread serverThread([&server]{
        server.run();
    });

    // std::thread pingThread([]{
    //     OATPP_COMPONENT(std::shared_ptr<Lobby>, lobby);
    //     lobby->runPingLoop(std::chrono::seconds(30));
    // });

    std::thread statThread([]{
        OATPP_COMPONENT(std::shared_ptr<Statistics>, statistics);
        statistics->runStatLoop();
    });

    // Firebase 公钥（JWKS）周期刷新：登录验签全靠本地公钥，
    // 这里按 auth.firebase.jwksRefreshSec 定期重拉，Google 轮换签名密钥后能自动跟上。
    // 死循环线程，随进程退出即可，故 detach。
    std::thread authTickThread([]{
        OATPP_COMPONENT(std::shared_ptr<srv::auth::AuthService>, authService);
        if (!authService || !authService->config().isFirebase())
            return;
        while (true) {
            std::this_thread::sleep_for(std::chrono::seconds(60));
            authService->tick();
        }
    });
    authTickThread.detach();

    OATPP_COMPONENT(oatpp::Object<ConfigDto>, appConfig);

    if (appConfig->useTLS) {
        OATPP_LOGi("canchat", "clients are expected to connect at https://%s:%d/", appConfig->host->c_str(), *appConfig->port);
    } else {
        OATPP_LOGi("canchat", "clients are expected to connect at http://%s:%d/", appConfig->host->c_str(), *appConfig->port);
    }

    OATPP_LOGi("canchat", "canonical base URL=%s", appConfig->getCanonicalBaseUrl()->c_str());
    OATPP_LOGi("canchat", "statistics URL=%s", appConfig->getStatsUrl()->c_str());

    std::thread workerThread([]{
        MSEngine->run();
    });
    
    serverThread.join();
    //pingThread.join();
    statThread.join();
    workerThread.join();
}

int main(int argc, const char * argv[])
{
    bool runAsDeamon = false;
    
    oatpp::base::CommandLineArguments cmdArgs(argc, argv);
    
    if (cmdArgs.hasArgument("--deamon")) {
        SRV_LOGE("run as deamon");
        runAsDeamon = true;
    }
    
#ifndef _WIN32
    if (runAsDeamon) {
        int32_t pid = fork();

        if(pid < 0) {
            SRV_LOGE("fork father process");
            return -1;
        }

        // grandpa
        if(pid > 0) {
            int status = 0;
            waitpid(pid, &status, 0);
            SRV_LOGD("grandpa process exit.");
            exit(0);
        }

        // father
        pid = fork();

        if(pid < 0) {
            SRV_LOGE("fork child process");
            return -1;
        }

        if(pid > 0) {
            SRV_LOGD("father process exit");
            exit(0);
        }

        // son
        SRV_LOGD("son(daemon) process running.");

        writePidFile("/usr/local/sfu/bin/sfu.pid");
    }
#else
    // Daemon mode not supported on Windows; --deamon flag is ignored
    if (runAsDeamon) {
        SRV_LOGE("daemon mode is not supported on Windows, ignoring --deamon flag");
    }
#endif // !_WIN32
    
    //MSEngine->init("/home/ubuntu/dev/mediasoup-server/install/conf/config.json");
    
    //MSEngine->init("/Users/jackie.ou/Desktop/Research/dev/mediasoup-server/install/conf/config.json");
    
    // if (!cmdArgs.hasArgument("--conf")) {
    //     SRV_LOGE("configuration file must be provided.\neg: ./sfu --conf path/config.json");
    //     return -1;
    // }
    // std::string configFile = cmdArgs.getNamedArgumentValue("--conf", "");
    std::string configFile = "./config.json";

    // Initialize file logger as early as possible so subsequent SRV_LOGx calls
    // are captured. Defaults: ./sfu.log, INFO level, 50 MB rotation, 3 backups.
    // Override with env vars: SRV_LOG_FILE, SRV_LOG_LEVEL, SRV_LOG_MAX_BYTES,
    // SRV_LOG_BACKUPS.
    {
        const char* envPath = std::getenv("SRV_LOG_FILE");
        const char* envLevel = std::getenv("SRV_LOG_LEVEL");
        const char* envMaxBytes = std::getenv("SRV_LOG_MAX_BYTES");
        const char* envBackups = std::getenv("SRV_LOG_BACKUPS");

        std::string logPath = envPath ? envPath : "sfu.log";

        srv::SrvLogLevel logLevel = srv::SrvLogLevel::INFO;
        if (envLevel) {
            std::string lv = envLevel;
            for (auto& c : lv) { c = static_cast<char>(::tolower(c)); }
            if (lv == "debug") logLevel = srv::SrvLogLevel::DEBUG;
            else if (lv == "info")  logLevel = srv::SrvLogLevel::INFO;
            else if (lv == "warn" || lv == "warning") logLevel = srv::SrvLogLevel::WARN;
            else if (lv == "error" || lv == "err") logLevel = srv::SrvLogLevel::ERR;
            else if (lv == "none" || lv == "off") logLevel = srv::SrvLogLevel::NONE;
        }

        std::size_t maxBytes = 50ull * 1024 * 1024;
        if (envMaxBytes) {
            try { maxBytes = static_cast<std::size_t>(std::stoull(envMaxBytes)); }
            catch (...) { /* keep default */ }
        }

        int backups = 3;
        if (envBackups) {
            try { backups = std::stoi(envBackups); }
            catch (...) { /* keep default */ }
        }

        if (!srv::srv_logger_init(logPath.c_str(), logLevel, maxBytes, backups)) {
            std::fprintf(stderr, "warning: failed to initialize file logger at %s, "
                                  "continuing with stderr only\n", logPath.c_str());
        }
    }

    // Install native crash handlers (SEH/CRT/purecall/signals) so unexpected
    // fatal errors leave a FATAL log entry and a .dmp next to the executable
    // instead of dying silently.
    srv::installCrashHandlers();

    MSEngine->init(configFile);

    oatpp::Environment::init();

    run(cmdArgs);

    MSEngine->destroy();

    oatpp::Environment::destroy();

    srv::srv_logger_close();

    return 0;
}
