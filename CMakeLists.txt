# CMake 最低版本 3.16，确保 target_link_libraries 等现代特性可用
cmake_minimum_required(VERSION 3.16)

set(APP_NAME rk3568_inspection_terminal)
project(${APP_NAME} VERSION 1.0.0 LANGUAGES CXX)

# 平台检查：本项目仅构建于 Linux（目标 RK3568/aarch64），macOS 等不在支持范围
if(NOT UNIX OR APPLE)
    message(FATAL_ERROR "This project is Linux-only (targeting RK3568/aarch64).")
endif()

# C++17：结构化绑定、if constexpr 等特性简化代码，且 RK3568 交叉编译工具链均支持
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)  # 禁用 GNU 扩展，提高可移植性

# 默认 Release 构建以获得最高性能；Debug 模式通过 -DCMAKE_BUILD_TYPE=Debug 切换
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# 可选功能开关：MQTT 云端上传，可按需裁剪
option(ENABLE_MQTT "Enable Mosquitto MQTT uploader" ON)
option(ENABLE_REMOTE_MANAGEMENT
       "Enable unfinished Remote OTA and management module"
       OFF)
option(ENABLE_MODEL_OTA
       "Compile the model OTA feature gate (requires remote management)"
       OFF)

if(ENABLE_MODEL_OTA AND NOT ENABLE_REMOTE_MANAGEMENT)
    message(FATAL_ERROR
        "ENABLE_MODEL_OTA requires ENABLE_REMOTE_MANAGEMENT=ON")
endif()

# pthread 是基础依赖，找不到则终止
find_package(Threads REQUIRED)

# --- 第三方库路径定义 ---
# 所有预编译库统一放在 lib/ 下，方便管理交叉编译依赖
set(PROJECT_ROOT ${CMAKE_CURRENT_SOURCE_DIR})
set(THIRD_PARTY_ROOT ${PROJECT_ROOT}/lib)
set(DEBIAN11_EXTRA_PATH ${THIRD_PARTY_ROOT}/debian11-extra)

# FFmpeg：RTSP 拉流与 H.264 软编解码（硬件编解码由 MPP 负责）
set(FFMPEG_PATH ${THIRD_PARTY_ROOT}/ffmpeg-debian11 CACHE PATH "Target FFmpeg installation")
# Rockchip 三件套：MPP 硬编解码 / RGA 2D 加速 / RKNN NPU 推理
set(MPP_PATH ${THIRD_PARTY_ROOT}/mpp)
set(RGA_PATH ${THIRD_PARTY_ROOT}/rga)
set(RKNN_PATH ${THIRD_PARTY_ROOT}/rknn)
# OpenCV：仅用 core + imgproc 两个模块（cv::Mat 基础 + 图像处理）
set(OPENCV_PATH ${THIRD_PARTY_ROOT}/opencv-debian11 CACHE PATH "Target OpenCV installation")

set(FFMPEG_LIB_DIR ${FFMPEG_PATH}/lib)
set(MPP_LIB_DIR ${MPP_PATH}/lib)
set(RGA_LIB_DIR ${RGA_PATH}/lib)
set(RKNN_LIB_DIR ${RKNN_PATH}/lib)
set(OPENCV_LIB_DIR ${OPENCV_PATH}/lib/aarch64-linux-gnu)

set(LOCAL_LIBRARY_DIRS
    ${FFMPEG_LIB_DIR}
    ${MPP_LIB_DIR}
    ${RGA_LIB_DIR}
    ${RKNN_LIB_DIR}
    ${OPENCV_LIB_DIR}
)

set(LOCAL_INCLUDE_DIRS
    ${PROJECT_ROOT}/include
    ${FFMPEG_PATH}/include
    ${MPP_PATH}/include
    ${RGA_PATH}/include
    ${RKNN_PATH}/include
    ${OPENCV_PATH}/include
)

# 仅将实际存在的头文件目录加入最终列表，避免无效路径干扰编译
foreach(inc_dir IN LISTS LOCAL_INCLUDE_DIRS)
    if(EXISTS ${inc_dir})
        list(APPEND APP_INCLUDE_DIRS ${inc_dir})
    endif()
endforeach()

# 对缺失的库目录仅警告而非终止——部分依赖是条件可选的
foreach(lib_dir IN LISTS LOCAL_LIBRARY_DIRS)
    if(NOT EXISTS ${lib_dir})
        message(WARNING "Local library directory missing: ${lib_dir}")
    endif()
endforeach()

# --- OpenCV 精简链接策略 ---
# 仅需 cv::Mat 和 imgproc（resize/cvtColor 等），不引入 contrib/features2d 等大模块
# 避免 .so 体积膨胀和符号冲突
set(OpenCV_VERSION "4.5.1")
set(OpenCV_INCLUDE_DIRS "${OPENCV_PATH}/include/opencv4")
set(OpenCV_LIBS
    "${OPENCV_LIB_DIR}/libopencv_core.so"
    "${OPENCV_LIB_DIR}/libopencv_imgproc.so"
)
foreach(opencv_lib IN LISTS OpenCV_LIBS)
    if(NOT EXISTS "${opencv_lib}")
        message(FATAL_ERROR "Required OpenCV library is missing: ${opencv_lib}")
    endif()
endforeach()

# Rockchip 核心运行时库（硬性要求，缺失则功能不可用）
set(RKNN_RUNTIME_LIB ${RKNN_LIB_DIR}/librknnrt.so)       # NPU 推理运行时
set(MPP_RUNTIME_LIB ${MPP_LIB_DIR}/librockchip_mpp.so)   # 硬件编解码
set(RGA_RUNTIME_LIB ${RGA_LIB_DIR}/librga.so)            # 2D 图像加速

# FFmpeg 必选库：编解码 + 封装/解封装 + 工具 + 缩放 + 音频重采样
set(FFMPEG_REQUIRED_LIBS
    ${FFMPEG_LIB_DIR}/libavcodec.so
    ${FFMPEG_LIB_DIR}/libavformat.so
    ${FFMPEG_LIB_DIR}/libavutil.so
    ${FFMPEG_LIB_DIR}/libswscale.so
    ${FFMPEG_LIB_DIR}/libswresample.so
)

# FFmpeg/OpenCV 预编译库依赖的系统库（从 sysroot 链接）
# 仅链接实际存在的库，缺失的库不影响编译
set(FFMPEG_SYSROOT_LIBS
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/libssl.so.1.1
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/libcrypto.so.1.1
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/libz.so.1
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/liblzma.so.5
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/libwebp.so.6
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/libvpx.so.6
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/libdav1d.so.4
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/libvorbis.so.0
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/libtheoraenc.so.1
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/libgnutls.so.30
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/libaom.so.0
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/libgsm.so.1
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/libmp3lame.so.0
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/libopus.so.0
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/libspeex.so.1
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/libxvidcore.so.4
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/libtheoradec.so.1
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/libva.so.2
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/libva-drm.so.2
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/libdrm.so.2
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/libX11.so.6
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/libXext.so.6
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/libXfixes.so.3
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/libxcb.so.1
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/libxcb-shm.so.0
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/libxcb-xfixes.so.0
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/libcairo.so.2
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/libgobject-2.0.so.0
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/libglib-2.0.so.0
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/librsvg-2.so.2
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/libgdk_pixbuf-2.0.so.0
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/libjpeg.so.62
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/libtiff.so.5
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/libpng16.so.16
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/libzvbi.so.0
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/libsnappy.so.1
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/libcodec2.so.0.9
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/libass.so.9
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/libwebpmux.so.3
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/libopenjp2.so.7
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/libshine.so.3
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/libtwolame.so.0
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/libv4l2.so.0
    ${CMAKE_SYSROOT}/usr/lib/aarch64-linux-gnu/libasound.so.2
)
# 仅保留存在的系统库，缺失的库不影响编译
set(FFMPEG_SYSROOT_LIBS_FILTERED "")
foreach(lib IN LISTS FFMPEG_SYSROOT_LIBS)
    if(EXISTS "${lib}")
        list(APPEND FFMPEG_SYSROOT_LIBS_FILTERED "${lib}")
    endif()
endforeach()
foreach(ff_lib IN LISTS FFMPEG_REQUIRED_LIBS)
    if(NOT EXISTS ${ff_lib})
        message(FATAL_ERROR "Required FFmpeg library is missing: ${ff_lib}")
    endif()
endforeach()

# --- 源文件（按业务领域分组）---
add_executable(${APP_NAME}
    # 应用装配与配置
    ${PROJECT_ROOT}/src/main.cpp
    ${PROJECT_ROOT}/src/app/app_initializer.cpp
    ${PROJECT_ROOT}/src/app/app_services.cpp
    ${PROJECT_ROOT}/src/app/runtime_monitor.cpp
    ${PROJECT_ROOT}/src/config/ini_config.cpp

    # 视频采集、编解码、同步、合成与输出
    ${PROJECT_ROOT}/src/video/input/stream_loader.cpp
    ${PROJECT_ROOT}/src/video/input/v4l2_camera_pipeline.cpp
    ${PROJECT_ROOT}/src/video/input/visible_rtsp_pipeline.cpp
    ${PROJECT_ROOT}/src/video/codec/mpp_decoder.cpp
    ${PROJECT_ROOT}/src/video/codec/mpp_encoder.cpp
    ${PROJECT_ROOT}/src/video/core/frame_hub.cpp
    ${PROJECT_ROOT}/src/video/composition/mosaic_overlay_plan.cpp
    ${PROJECT_ROOT}/src/video/composition/mosaic_stream_pipeline.cpp
    ${PROJECT_ROOT}/src/video/output/encoded_media_service.cpp

    # 模型、调度、运行时、结果与后处理
    ${PROJECT_ROOT}/src/inference/model/model_registry.cpp
    ${PROJECT_ROOT}/src/inference/scheduling/inference_job.cpp
    ${PROJECT_ROOT}/src/inference/scheduling/inference_scheduler.cpp
    ${PROJECT_ROOT}/src/inference/scheduling/npu_inference_worker.cpp
    ${PROJECT_ROOT}/src/inference/runtime/inference_service.cpp
    ${PROJECT_ROOT}/src/inference/results/detection_result_cache.cpp
    ${PROJECT_ROOT}/src/inference/results/inference_result_collection.cpp
    ${PROJECT_ROOT}/src/inference/results/result_store.cpp
    ${PROJECT_ROOT}/src/inference/postprocess/postprocess.cpp

    # 监控、网络、存储与硬件平台适配
    ${PROJECT_ROOT}/src/monitoring/board_status_collector.cpp
    ${PROJECT_ROOT}/src/monitoring/health_supervisor.cpp
    ${PROJECT_ROOT}/src/monitoring/metrics_collector.cpp
    ${PROJECT_ROOT}/src/network/telemetry/mqtt_uploader.cpp
    ${PROJECT_ROOT}/src/storage/event_recorder.cpp
    ${PROJECT_ROOT}/src/storage/recording_uploader.cpp
    ${PROJECT_ROOT}/src/platform/rockchip/rga_dma_operations.cpp
    ${PROJECT_ROOT}/src/platform/rockchip/rga_preprocessor.cpp
    ${PROJECT_ROOT}/src/platform/runtime/thread_runtime.cpp
)

if(ENABLE_REMOTE_MANAGEMENT)
    set(REMOTE_DEPENDENCY_ROOT
        "${DEBIAN11_EXTRA_PATH}/usr"
        CACHE PATH
        "Target root containing remote-management headers and libraries")
    find_path(REMOTE_NLOHMANN_INCLUDE_DIR
        nlohmann/json.hpp
        PATHS "${REMOTE_DEPENDENCY_ROOT}/include"
        NO_DEFAULT_PATH)
    find_path(REMOTE_OPENSSL_INCLUDE_DIR
        openssl/sha.h
        PATHS "${REMOTE_DEPENDENCY_ROOT}/include"
        NO_DEFAULT_PATH)
    find_path(REMOTE_MOSQUITTO_INCLUDE_DIR
        mosquitto.h
        PATHS "${REMOTE_DEPENDENCY_ROOT}/include"
        NO_DEFAULT_PATH)
    find_library(REMOTE_CRYPTO_LIBRARY
        NAMES crypto
        PATHS "${REMOTE_DEPENDENCY_ROOT}/lib/aarch64-linux-gnu"
        NO_DEFAULT_PATH)
    find_library(REMOTE_MOSQUITTO_LIBRARY
        NAMES mosquitto
        PATHS "${REMOTE_DEPENDENCY_ROOT}/lib/aarch64-linux-gnu"
        NO_DEFAULT_PATH)

    if(NOT REMOTE_NLOHMANN_INCLUDE_DIR OR
       NOT REMOTE_OPENSSL_INCLUDE_DIR OR
       NOT REMOTE_MOSQUITTO_INCLUDE_DIR OR
       NOT REMOTE_CRYPTO_LIBRARY OR
       NOT REMOTE_MOSQUITTO_LIBRARY)
        message(FATAL_ERROR
            "Remote management dependencies are incomplete under "
            "${REMOTE_DEPENDENCY_ROOT}. Required: nlohmann/json.hpp, "
            "openssl/sha.h, mosquitto.h, libcrypto and libmosquitto.")
    endif()

    target_sources(${APP_NAME} PRIVATE
        ${PROJECT_ROOT}/src/remote/update/config_manager.cpp
        ${PROJECT_ROOT}/src/remote/update/model_manager.cpp
        ${PROJECT_ROOT}/src/remote/update/label_manager.cpp
        ${PROJECT_ROOT}/src/remote/command/command_verifier.cpp
        ${PROJECT_ROOT}/src/remote/command/command_handler.cpp
        ${PROJECT_ROOT}/src/remote/transport/mqtt_command_listener.cpp
        ${PROJECT_ROOT}/src/remote/diagnostics/diagnostics_collector.cpp
        ${PROJECT_ROOT}/src/remote/remote_manager.cpp
        ${PROJECT_ROOT}/src/remote/transport/remote_ipc_server.cpp
    )
    target_include_directories(${APP_NAME} PRIVATE
        ${REMOTE_NLOHMANN_INCLUDE_DIR}
        ${REMOTE_OPENSSL_INCLUDE_DIR}
        ${REMOTE_MOSQUITTO_INCLUDE_DIR}
    )
    target_compile_definitions(${APP_NAME} PRIVATE ENABLE_REMOTE_MANAGEMENT)
    set(REMOTE_MANAGEMENT_LIBS
        ${REMOTE_CRYPTO_LIBRARY}
        ${REMOTE_MOSQUITTO_LIBRARY})
endif()

if(ENABLE_MODEL_OTA)
    target_compile_definitions(${APP_NAME} PRIVATE RK_FEATURE_MODEL_OTA=1)
else()
    target_compile_definitions(${APP_NAME} PRIVATE RK_FEATURE_MODEL_OTA=0)
endif()

target_include_directories(${APP_NAME} PRIVATE
    ${APP_INCLUDE_DIRS}
    ${OpenCV_INCLUDE_DIRS}
)

# 编译警告：Wall + Wextra 全面检测，但关闭 unused-parameter（回调函数签名常见）
target_compile_options(${APP_NAME} PRIVATE
    -Wall
    -Wextra
    -Wno-unused-parameter
)

# Debug 构建时定义 DEBUG 宏，用于条件编译调试日志和断言
target_compile_definitions(${APP_NAME} PRIVATE
    $<$<CONFIG:Debug>:DEBUG>
)

# --- 链接库汇总 ---
set(APP_LINK_LIBS
    Threads::Threads
    ${FFMPEG_REQUIRED_LIBS}
    ${FFMPEG_SYSROOT_LIBS_FILTERED}
    ${OpenCV_LIBS}
    dl   # dlopen/dlsym 动态加载，用于运行时加载模型
    ${REMOTE_MANAGEMENT_LIBS}
)

# Rockchip 三件套条件链接：存在则加入，缺失仅警告
if(EXISTS ${MPP_RUNTIME_LIB})
    list(APPEND APP_LINK_LIBS ${MPP_RUNTIME_LIB})
else()
    message(WARNING "MPP library not found: ${MPP_RUNTIME_LIB}")
endif()
if(EXISTS ${RKNN_RUNTIME_LIB})
    list(APPEND APP_LINK_LIBS ${RKNN_RUNTIME_LIB})
else()
    message(WARNING "RKNN runtime library not found: ${RKNN_RUNTIME_LIB}")
endif()
if(EXISTS ${RGA_RUNTIME_LIB})
    list(APPEND APP_LINK_LIBS ${RGA_RUNTIME_LIB})
else()
    message(WARNING "RGA library not found: ${RGA_RUNTIME_LIB}")
endif()

# Mosquitto MQTT 条件链接
if(ENABLE_MQTT)
    set(MOSQUITTO_LIB "${DEBIAN11_EXTRA_PATH}/usr/lib/aarch64-linux-gnu/libmosquitto.so.1")
    get_filename_component(MOSQUITTO_RUNTIME_REAL "${MOSQUITTO_LIB}" REALPATH)
    if(EXISTS "${MOSQUITTO_LIB}" AND EXISTS "${DEBIAN11_EXTRA_PATH}/usr/include/mosquitto.h")
        target_compile_definitions(${APP_NAME} PRIVATE HAVE_MOSQUITTO)
        list(APPEND APP_LINK_LIBS ${MOSQUITTO_LIB})
        target_include_directories(${APP_NAME} PRIVATE "${DEBIAN11_EXTRA_PATH}/usr/include")
    else()
        message(WARNING "Mosquitto not found, MQTT upload disabled")
    endif()
endif()

# systemd sd_notify 集成：service Type=notify 需要，找不到则降级为 Type=simple
find_library(SYSTEMD_LIB systemd)
if(SYSTEMD_LIB)
    list(APPEND APP_LINK_LIBS ${SYSTEMD_LIB})
    message(STATUS "systemd found: ${SYSTEMD_LIB}")
else()
    message(WARNING "libsystemd not found, sd_notify disabled (service Type=simple fallback)")
endif()

target_link_libraries(${APP_NAME} PRIVATE ${APP_LINK_LIBS})

# RPATH：构建阶段指向本地 lib 目录；安装后使用 $ORIGIN 相对路径，实现可重定位部署
set_target_properties(${APP_NAME} PROPERTIES
    BUILD_RPATH "${LOCAL_LIBRARY_DIRS}"
    INSTALL_RPATH "$ORIGIN/../lib"
)

# --- 安装规则 ---
include(GNUInstallDirs)

install(TARGETS ${APP_NAME} RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(DIRECTORY ${PROJECT_ROOT}/config/ DESTINATION config)
install(DIRECTORY ${PROJECT_ROOT}/model/ DESTINATION model
        FILES_MATCHING PATTERN "*.rknn" PATTERN "*.txt")
if(EXISTS "${PROJECT_ROOT}/iqfiles")
    install(DIRECTORY ${PROJECT_ROOT}/iqfiles/ DESTINATION iqfiles
            FILES_MATCHING PATTERN "*.json" PATTERN "*.bin")
endif()
install(FILES
    ${PROJECT_ROOT}/systemd/rk_video_ai.service
    ${PROJECT_ROOT}/systemd/rkaiq_3A.service
    ${PROJECT_ROOT}/systemd/rk3568_monitor.service
    ${PROJECT_ROOT}/systemd/rk3568_edge_agent.service
    DESTINATION systemd)
install(FILES ${PROJECT_ROOT}/config/mosquitto.conf DESTINATION config)
install(PROGRAMS
    ${PROJECT_ROOT}/scripts/board/install_board_services.sh
    ${PROJECT_ROOT}/scripts/board/clean_board_install.sh
    ${PROJECT_ROOT}/scripts/board/start_board_services.sh
    ${PROJECT_ROOT}/scripts/board/start_all.sh
    ${PROJECT_ROOT}/scripts/board/health_probe.sh
    ${PROJECT_ROOT}/scripts/board/stability_watch.sh
    ${PROJECT_ROOT}/scripts/board/board_hardware_status.sh
    ${PROJECT_ROOT}/scripts/board/install_edge_agent.sh
    DESTINATION scripts/board)
install(PROGRAMS ${PROJECT_ROOT}/src/edge_agent/edge_agent.py DESTINATION edge_agent)
install(FILES ${PROJECT_ROOT}/src/edge_agent/README.md DESTINATION edge_agent)
install(PROGRAMS ${PROJECT_ROOT}/start_all.sh DESTINATION .)
install(DIRECTORY ${PROJECT_ROOT}/docs/ DESTINATION docs)
install(FILES
    ${PROJECT_ROOT}/qt_monitor/CMakeLists.txt
    ${PROJECT_ROOT}/qt_monitor/main.cpp
    ${PROJECT_ROOT}/qt_monitor/monitor_metrics.cpp
    ${PROJECT_ROOT}/qt_monitor/monitor_metrics.h
    ${PROJECT_ROOT}/qt_monitor/monitor_window.cpp
    ${PROJECT_ROOT}/qt_monitor/monitor_window.h
    ${PROJECT_ROOT}/qt_monitor/README.md
    ${PROJECT_ROOT}/qt_monitor/toolchain.cmake
    DESTINATION qt_monitor)
install(PROGRAMS ${PROJECT_ROOT}/qt_monitor/build.sh DESTINATION qt_monitor)
install(FILES ${PROJECT_ROOT}/README.md DESTINATION .)
install(FILES ${PROJECT_ROOT}/windows/start_camera_publisher.ps1 DESTINATION windows)

# 安装运行时 .so 文件（含符号链接），实现自包含部署
file(GLOB FFMPEG_RUNTIME_FILES "${FFMPEG_LIB_DIR}/*.so*")
file(GLOB OPENCV_RUNTIME_FILES
    "${OPENCV_LIB_DIR}/libopencv_core.so*"
    "${OPENCV_LIB_DIR}/libopencv_imgproc.so*"
)
install(FILES
    ${FFMPEG_RUNTIME_FILES}
    ${OPENCV_RUNTIME_FILES}
    ${RKNN_RUNTIME_LIB}
    ${RGA_RUNTIME_LIB}
    DESTINATION ${CMAKE_INSTALL_LIBDIR}
)
if(DEFINED MOSQUITTO_RUNTIME_REAL AND EXISTS "${MOSQUITTO_RUNTIME_REAL}")
    install(FILES ${MOSQUITTO_RUNTIME_REAL}
            DESTINATION ${CMAKE_INSTALL_LIBDIR}
            RENAME libmosquitto.so.1)
endif()
# MPP SO 名是 librockchip_mpp.so.1，但交叉编译时开发包名为 librockchip_mpp.so，
# 安装时重命名为 ld.so 期望的 SONAME
install(FILES ${MPP_RUNTIME_LIB}
        DESTINATION ${CMAKE_INSTALL_LIBDIR}
        RENAME librockchip_mpp.so.1)

# CTest 集成
include(CTest)
if(BUILD_TESTING AND EXISTS "${PROJECT_ROOT}/tests/CMakeLists.txt")
    add_subdirectory(tests)
endif()

# 构建摘要
message(STATUS "Build type: ${CMAKE_BUILD_TYPE}")
message(STATUS "OpenCV version: ${OpenCV_VERSION}")
message(STATUS "Target: ${APP_NAME}")
message(STATUS "Remote management: ${ENABLE_REMOTE_MANAGEMENT}")
message(STATUS "Model OTA feature: ${ENABLE_MODEL_OTA}")
