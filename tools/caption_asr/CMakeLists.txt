cmake_minimum_required(VERSION 3.20)
project(caption_asr LANGUAGES C CXX)

# caption_asr.exe — caption_asr_worker.py 的 C++ 原生实现（独立进程 ASR worker）
#
# 依赖:
#   - opus 1.5.2  : deps/opus-1.5.2.tar.gz（仓库内，CMake 自动解压静态编译）
#   - sherpa-onnx : deps/sherpa-onnx-win-x64/（预编译静态库，见下方错误提示下载）
#   - nlohmann/json: 复用仓库 deps/json/single_include
#
# 构建 (x64 Release，产物落 vc2019/bin/Release/):
#   cmake -S tools/caption_asr -B tools/caption_asr/build -A x64 ^
#         -DOUTPUT_DIR=E:/git/mediasoup-server/vc2019/bin/Release
#   cmake --build tools/caption_asr/build --config Release

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreadedDLL") # 与 sherpa-onnx 预编译包(MD)及 sfu 一致

# ---- 产物目录（默认仓库 vc2019/bin/Release）----
if(NOT DEFINED OUTPUT_DIR)
  set(OUTPUT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../vc2019/bin/Release")
endif()
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "$<1:${OUTPUT_DIR}>") # $<1:> 阻止 VS 追加配置子目录
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "$<1:${OUTPUT_DIR}>")

add_executable(caption_asr
  src/main.cpp
  src/capture.cpp
  src/asr_engine.cpp
  src/text_clean.cpp
)

if(MSVC)
  target_compile_options(caption_asr PRIVATE /utf-8 /W3 /permissive-)
  target_compile_definitions(caption_asr PRIVATE
    _CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

# ---- nlohmann/json（复用仓库单头文件）----
target_include_directories(caption_asr PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../deps/json/single_include")

# ---- opus 1.5.2（vendored 源码静态编译）----
set(OPUS_VER 1.5.2)
set(OPUS_SRC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/deps/opus-${OPUS_VER}")
if(NOT EXISTS "${OPUS_SRC_DIR}/CMakeLists.txt")
  if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/deps/opus-${OPUS_VER}.tar.gz")
    message(FATAL_ERROR "missing ${CMAKE_CURRENT_SOURCE_DIR}/deps/opus-${OPUS_VER}.tar.gz")
  endif()
  file(ARCHIVE_EXTRACT "${CMAKE_CURRENT_SOURCE_DIR}/deps/opus-${OPUS_VER}.tar.gz"
       DESTINATION "${CMAKE_CURRENT_SOURCE_DIR}/deps")
endif()
set(OPUS_BUILD_SHARED_LIBRARY OFF CACHE BOOL "" FORCE)
set(OPUS_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
set(OPUS_BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(OPUS_INSTALL_PKG_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
set(OPUS_INSTALL_CMAKE_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set_property(GLOBAL PROPERTY USE_FOLDERS ON)
add_subdirectory("${OPUS_SRC_DIR}" "opus-build" EXCLUDE_FROM_ALL)
# opus 1.5.2 源码头文件在 include/ 根下，暂存为 <opus/*.h> 安装布局供代码引用
set(OPUS_INC_STAGED "${CMAKE_CURRENT_BINARY_DIR}/opus-include")
file(COPY "${OPUS_SRC_DIR}/include/" DESTINATION "${OPUS_INC_STAGED}/opus"
     FILES_MATCHING PATTERN "*.h")
target_include_directories(caption_asr PRIVATE "${OPUS_INC_STAGED}")

# ---- sherpa-onnx 预编译 shared 库（DLL + 导入库）+ vendored C API 头 ----
# 下载: https://github.com/k2-fsa/sherpa-onnx/releases/download/v1.13.8/
#        sherpa-onnx-v1.13.8-win-x64-shared-MD-Release-no-tts-lib.tar.bz2
# 解压后将内部 lib/ 的 dll+lib 移入 ${SHERPA_LIB_DIR}（该包不含头文件；
# c-api.h 取自源码 tag v1.13.8，已 vendored 于 deps/sherpa-api/）
# 注意：不用 static 包——其 onnxruntime.lib 由 VS2022 工具集编译，
# __std_* 向量化算法符号与 VS2019 STL 不兼容（LNK2019）。
# shared 包仅暴露 C API（纯 C 边界），VS2019 链接导入库无 ABI 问题。
set(SHERPA_LIB_DIR "${CMAKE_CURRENT_SOURCE_DIR}/deps/sherpa-onnx-win-x64/lib")
set(SHERPA_API_DIR "${CMAKE_CURRENT_SOURCE_DIR}/deps/sherpa-api")

if(NOT EXISTS "${SHERPA_LIB_DIR}/sherpa-onnx-c-api.lib")
  message(FATAL_ERROR "missing ${SHERPA_LIB_DIR}/sherpa-onnx-c-api.lib (see download hint above)")
endif()

target_include_directories(caption_asr PRIVATE "${SHERPA_API_DIR}")
target_link_libraries(caption_asr PRIVATE opus ws2_32 "${SHERPA_LIB_DIR}/sherpa-onnx-c-api.lib")

# 运行期 DLL 拷到 exe 同目录
add_custom_command(TARGET caption_asr POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
    "${SHERPA_LIB_DIR}/sherpa-onnx-c-api.dll"
    "${SHERPA_LIB_DIR}/onnxruntime.dll"
    "${SHERPA_LIB_DIR}/onnxruntime_providers_shared.dll"
    "$<TARGET_FILE_DIR:caption_asr>")

# 静态 onnxruntime 需要的系统库（按需，多余链接无害）
if(MSVC)
  target_link_libraries(caption_asr PRIVATE
    advapi32 ole32 user32 bcrypt crypt32)
endif()
