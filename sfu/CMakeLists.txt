cmake_minimum_required(VERSION 3.5)

set(PROJECT_NAME "sfu")

project(${PROJECT_NAME})
message("\n=========== ${PROJECT_NAME} Build Configuration ===========\n")
message(STATUS "PROJECT_INCLUDE_DIR : " ${PROJECT_INCLUDE_DIR})
message(STATUS "PROJECT_LIB_DIR : " ${PROJECT_LIB_DIR})

# C++ standard requirements.
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if (MSVC)
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} /std:c++17 /Zc:__cplusplus /utf-8")
elseif (NOT WIN32)
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -std=c++17")
endif ()

IF (WIN32)

ELSEIF (APPLE)

ELSEIF (UNIX)
  message(STATUS "This is BINARY dir " ${PROJECT_BINARY_DIR})
  message(STATUS "This is SOURCE dir " ${PROJECT_SOURCE_DIR})
  message(STATUS "Found LLVM ${LLVM_PACKAGE_VERSION}")
  message(STATUS "Using LLVMConfig.cmake in: ${LLVM_DIR}")
ENDIF ()

include_directories(src)

# SQLite amalgamation：单文件 C 源码，Windows / Linux 共用，不依赖系统库。
set(SQLITE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../deps/sqlite3)

set(sources
    src/app.cpp
    src/app_component.hpp
    src/controller/rooms_controller.hpp
    src/controller/statistics_controller.hpp
    src/controller/auth_controller.hpp
    src/controller/admin_controller.hpp
    src/controller/static_files_controller.hpp
    src/auth/auth_config.hpp
    src/auth/session_token.hpp
    src/auth/auth_provider.hpp
    src/auth/mock_auth_provider.hpp
    src/auth/firebase_auth_provider.hpp
    src/auth/auth_service.hpp
    src/auth/device_registry.hpp
    src/auth/device_registry.cpp
    src/rooms/peer.cpp
    src/rooms/peer.hpp
    src/rooms/room.cpp
    src/rooms/room.hpp
    src/rooms/lobby.cpp
    src/rooms/lobby.hpp
    src/rooms/video_sharing_controller.hpp
    src/rooms/video_sharing_controller.cpp
    src/rooms/video_producer_quality_controller.hpp
    src/rooms/video_producer_quality_controller.cpp
    src/rooms/caption_session.hpp
    src/rooms/caption_session.cpp
    src/utils/statistics.cpp
    src/utils/statistics.hpp
    src/utils/message.cpp
    src/utils/message.hpp
    src/dto/dtos.hpp
    src/dto/config.hpp
)

# On Windows, link OpenSSL's applink.c to bridge MSVCRT between the
# application and libssl/libcrypto DLLs. Without this, calls from
# libssl/libcrypto into stdio/IO helpers fail with
# "OPENSSL_Uplink: no OPENSSL_Applink".
if (WIN32)
    list(APPEND sources ${CMAKE_CURRENT_SOURCE_DIR}/../deps/openssl/ms/applink.c)
endif()

# sqlite3.c 是第三方 C 源码，单独关掉一批警告，避免污染构建输出。
set_source_files_properties(${SQLITE_DIR}/sqlite3.c PROPERTIES
    COMPILE_OPTIONS "$<$<C_COMPILER_ID:MSVC>:/W0>"
    COMPILE_OPTIONS "$<$<NOT:$<C_COMPILER_ID:MSVC>>:-w>")

# sqlite3.c 是 C 源码，和其他 C++ 源一起交给编译器按后缀处理。
list(APPEND sources ${SQLITE_DIR}/sqlite3.c)

add_executable(${PROJECT_NAME} ${sources} )

if (IS_BIG_ENDIAN)
    target_compile_definitions(${PROJECT_NAME} PRIVATE "MS_BIG_ENDIAN")
else()
    target_compile_definitions(${PROJECT_NAME} PRIVATE "MS_LITTLE_ENDIAN")
endif ()


if (CMAKE_SYSTEM_NAME MATCHES "Linux")
    target_compile_definitions(${PROJECT_NAME} 
        PRIVATE 
        _POSIX_C_SOURCE=200112
        _GNU_SOURCE
    )
ELSEif (CMAKE_SYSTEM_NAME MATCHES "FreeBSD")
    set(CMAKE_SHARED_LINKER_FLAGS "-Wl,--export-dynamic")
ELSEif (CMAKE_SYSTEM_NAME MATCHES "Windows")
    target_include_directories(${PROJECT_NAME}
    PRIVATE
    ../deps/getopt/src
)
ENDif (CMAKE_SYSTEM_NAME MATCHES "Linux")

if (UNIX)
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -pthread")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}  -g -gdwarf-2 -Wall -Wendif-labels -W -Wno-unused-parameter -Wall -Wextra -Wno-unused-parameter -std=c++17")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}  -fPIC")
ENDif ()
message(STATUS "CMAKE_CXX_FLAGS : " ${CMAKE_CXX_FLAGS})

if (APPLE)
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -pthread")
    set_property(TARGET ${PROJECT_NAME}
        PROPERTY XCODE_ATTRIBUTE_WARNING_CFLAGS
        -std=c++17
        PROPERTY XCODE_ATTRIBUTE_OTHER_CPLUSPLUSFLAGS
    )
ENDif ()

# Public (interface) headers from dependencies.
target_include_directories(${PROJECT_NAME} PUBLIC
  ${PROJECT_INCLUDE_DIR}
  ${WORKER_INCLUDE_DIR}
  ${CONTROLLER_INCLUDE_DIR}
  ${LIB_WEBRTC_INCLUDE_DIR}
  ${CMAKE_CURRENT_SOURCE_DIR}/../deps/json/single_include
  ${CMAKE_CURRENT_SOURCE_DIR}/../deps/libwebrtc/deps/abseil-cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/../deps/libsdptransform
  ${CMAKE_CURRENT_SOURCE_DIR}/../deps/asio/include
  ${CMAKE_CURRENT_SOURCE_DIR}/../release/include/fbs
  ${CMAKE_CURRENT_SOURCE_DIR}/../deps/stl
  ${CMAKE_CURRENT_SOURCE_DIR}/../deps/httplib
  ${CMAKE_CURRENT_SOURCE_DIR}/../deps/sqlite3
)

# cpp-httplib：登录需要向 Google 拉取 JWKS 公钥（https，所以必须开 OpenSSL 支持）。
#
# 它是 header-only 单文件（deps/httplib/httplib.h），无预编译库，Linux/macOS 同样适用。
# 宏只加在包含它的编译单元上（app.cpp），避免把 openssl 的完整头文件
# 灌进其余所有源文件 —— 那些文件已经在用另一套 OpenSSL，混用容易出问题。
set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/src/app.cpp
    PROPERTIES COMPILE_DEFINITIONS "CPPHTTPLIB_OPENSSL_SUPPORT")

if (WIN32)
target_link_libraries(${PROJECT_NAME}
    webrtc
    worker
    controller
    oatpp-websocket
    oatpp
    oatpp-openssl
    uv_a
    srtp2
    usrsctp
    getopt
    absl::strings
    absl::optional
    absl::flat_hash_map
    absl::hash
    ${PROJECT_OPENSSL_LIBS}
    ws2_32
    crypt32
    iphlpapi
    userenv
)
elseif (APPLE)
target_link_libraries(${PROJECT_NAME}
    libwebrtc.a
    libworker.a
    libcontroller.a
    # ${PROJECT_LIB_DIR}/liburing.a
    ${PROJECT_LIB_DIR}/oatpp-1.4.0/liboatpp-websocket.a
    ${PROJECT_LIB_DIR}/oatpp-1.4.0/liboatpp.a
    ${PROJECT_LIB_DIR}/oatpp-1.4.0/liboatpp-openssl.a
    ${PROJECT_LIB_DIR}/libuv.a
    ${PROJECT_LIB_DIR}/libssl.a
    ${PROJECT_LIB_DIR}/libcrypto.a
    ${PROJECT_LIB_DIR}/libsrtp2.a
    ${PROJECT_LIB_DIR}/libusrsctp.a
    ${PROJECT_LIB_DIR}/libabsl_strings.a
    ${PROJECT_LIB_DIR}/libabsl_bad_optional_access.a
    ${PROJECT_LIB_DIR}/libabsl_bad_variant_access.a
    ${PROJECT_LIB_DIR}/libabsl_hashtablez_sampler.a
    ${PROJECT_LIB_DIR}/libabsl_raw_hash_set.a
    ${PROJECT_LIB_DIR}/libabsl_hash.a
    ${PROJECT_LIB_DIR}/libabsl_city.a
    ${PROJECT_LIB_DIR}/libabsl_low_level_hash.a
    ${PROJECT_LIB_DIR}/libabsl_throw_delegate.a
    ${PROJECT_LIB_DIR}/libabsl_strings_internal.a
    ${PROJECT_LIB_DIR}/libabsl_raw_logging_internal.a
    ${PROJECT_LIB_DIR}/libabsl_string_view.a
    # ${PROJECT_LIB_DIR}/libsdptransform.a
    dl
)
else ()
# Linux/web 分支：本工程产出的三个静态库路径。
# Windows 下 make 输出到 build/RELEASE/（CMAKE_BUILD_TYPE），而 Linux 的
# Makefile 生成器把归档文件放到 build/bin/。这里自动探测，避免写死某一个平台。
foreach(_cand "bin" "${CMAKE_BUILD_TYPE}" "RELEASE")
    if(NOT _cand)
        continue()
    endif()
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../build/${_cand}/libwebrtc.a")
        set(KOOM_BUILD_LIB_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../build/${_cand}")
        break()
    endif()
endforeach()
if(NOT KOOM_BUILD_LIB_DIR)
    # 探测失败时退回 bin，让链接阶段报出清晰的路径错误
    set(KOOM_BUILD_LIB_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../build/bin")
endif()
message(STATUS "sfu: worker/controller/libwebrtc from ${KOOM_BUILD_LIB_DIR}")

target_link_libraries(${PROJECT_NAME}
    -Wl,--start-group
    ${KOOM_BUILD_LIB_DIR}/libwebrtc.a
    ${KOOM_BUILD_LIB_DIR}/libworker.a
    ${KOOM_BUILD_LIB_DIR}/libcontroller.a
    ${PROJECT_LIB_DIR}/liburing.a
    ${PROJECT_LIB_DIR}/oatpp-1.4.0/liboatpp-websocket.a
    ${PROJECT_LIB_DIR}/oatpp-1.4.0/liboatpp.a
    ${PROJECT_LIB_DIR}/oatpp-1.4.0/liboatpp-openssl.a
    ${PROJECT_LIB_DIR}/libuv.a
    ${PROJECT_LIB_DIR}/libssl.a
    ${PROJECT_LIB_DIR}/libcrypto.a
    ${PROJECT_LIB_DIR}/libsrtp2.a
    ${PROJECT_LIB_DIR}/libusrsctp.a
    ${PROJECT_LIB_DIR}/libabsl_strings.a
    ${PROJECT_LIB_DIR}/libabsl_bad_optional_access.a
    ${PROJECT_LIB_DIR}/libabsl_bad_variant_access.a
    ${PROJECT_LIB_DIR}/libabsl_hashtablez_sampler.a
    ${PROJECT_LIB_DIR}/libabsl_raw_hash_set.a
    ${PROJECT_LIB_DIR}/libabsl_hash.a
    ${PROJECT_LIB_DIR}/libabsl_city.a
    ${PROJECT_LIB_DIR}/libabsl_low_level_hash.a
    ${PROJECT_LIB_DIR}/libabsl_throw_delegate.a
    ${PROJECT_LIB_DIR}/libabsl_strings_internal.a
    ${PROJECT_LIB_DIR}/libabsl_raw_logging_internal.a
    ${PROJECT_LIB_DIR}/libabsl_string_view.a
    # ${PROJECT_LIB_DIR}/libsdptransform.a
    dl
    -Wl,--end-group
)
endif ()

#install(TARGETS ${PROJECT_NAME} DESTINATION bin)
install(TARGETS ${PROJECT_NAME} DESTINATION ${CMAKE_CURRENT_SOURCE_DIR}/../install/bin)

