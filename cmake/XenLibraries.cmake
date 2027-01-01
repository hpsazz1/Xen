# Xen 核心与内部静态库目标（由根目录 CMakeLists.txt 引入）

add_library(imgui STATIC
    ${imgui_SOURCE_DIR}/imgui.cpp
    ${imgui_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_win32.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp
    ${imgui_SOURCE_DIR}/misc/cpp/imgui_stdlib.cpp)
target_include_directories(imgui PUBLIC
    ${imgui_SOURCE_DIR}
    ${imgui_SOURCE_DIR}/backends
    ${imgui_SOURCE_DIR}/misc/cpp)
target_link_libraries(imgui PRIVATE d3d11 dxgi)

# ─── Common 公共底座模块 ─────────────────────────────────

add_library(xen_common STATIC
    Xen/common/timing.cpp)
target_include_directories(xen_common PUBLIC ${PROJECT_SOURCE_DIR}/Xen)
if(WIN32)
    target_link_libraries(xen_common PRIVATE winmm)
endif()

# ─── Log 模块 ───────────────────────────────────────────

add_library(log STATIC
    Xen/log/log.cpp)

target_include_directories(log
    PUBLIC  ${PROJECT_SOURCE_DIR}/Xen
    PRIVATE ${PROJECT_SOURCE_DIR}/Xen/log)

target_link_libraries(log
    PRIVATE spdlog::spdlog)

option(LOG_ENABLE_DEBUG "Enable debug/trace logging" OFF)
if(LOG_ENABLE_DEBUG)
    target_compile_definitions(log PUBLIC LOG_ENABLE_DEBUG)
endif()

# ─── Crash 模块 ─────────────────────────────────────────

add_library(crash STATIC
    Xen/crash/crash.cpp)
target_include_directories(crash PUBLIC ${PROJECT_SOURCE_DIR}/Xen)
target_link_libraries(crash PUBLIC log)

# ─── Detector 模块 ──────────────────────────────────────

set(XEN_DETECTOR_SOURCES
    Xen/detector/detector.cpp
    Xen/detector/detector_impl.cpp
    Xen/detector/session.cpp
    Xen/detector/session_setup.cpp
    Xen/detector/preprocess.cpp
    Xen/detector/postprocess.cpp
    Xen/detector/postprocess_tasks.cpp)
if(XEN_ONNXRUNTIME_HAS_CUDA)
    list(APPEND XEN_DETECTOR_SOURCES
        Xen/detector/cuda_preprocess.cu
        Xen/detector/cuda_preprocess_host.cpp)
endif()
if(XEN_ONNXRUNTIME_HAS_DIRECTML)
    list(APPEND XEN_DETECTOR_SOURCES
        Xen/detector/dml_preprocess.cpp)
endif()

add_library(detector STATIC ${XEN_DETECTOR_SOURCES})

target_include_directories(detector
    PUBLIC
        ${PROJECT_SOURCE_DIR}/Xen
        ${ONNXRUNTIME_INCLUDE_DIR}
        ${OpenCV_INCLUDE_DIRS}
    PRIVATE
        ${PROJECT_SOURCE_DIR}/Xen/detector)

target_link_libraries(detector
    PUBLIC  ${ONNXRUNTIME_LIB} ${OpenCV_LIBS} ${CMAKE_DL_LIBS} log
    PRIVATE Threads::Threads bcrypt)
if(XEN_ONNXRUNTIME_HAS_CUDA)
    # CUDA D3D11 interop 仅依赖 Windows 系统 d3d11 导入库，不新增可部署 DLL。
    target_link_libraries(detector PRIVATE CUDA::cudart d3d11)
    target_compile_definitions(detector PRIVATE
        XEN_HAS_CUDA_RUNTIME=1
        # CUDA 13.2 的 cudafe++ 搭配 MSVC 14.52 STL 会触发 yvals_core.h STL1002
        # 并引发 cudafe++ 0xC0000005；cuda_preprocess.cu 仅含极简核函数，放行 CUDA 编译单元。
        $<$<COMPILE_LANGUAGE:CUDA>:_ALLOW_COMPILER_AND_STL_VERSION_MISMATCH>)
    set_target_properties(detector PROPERTIES
        CUDA_STANDARD 20
        CUDA_STANDARD_REQUIRED ON
        # cuda_preprocess.cu 与 session.cpp 必须共享同一个动态 cudart；自动运行库
        # 关闭后统一由上面的 CUDA::cudart 导入目标链接和部署。
        CUDA_RUNTIME_LIBRARY None
        CUDA_ARCHITECTURES "${XEN_CUDA_ARCHITECTURES}")
else()
    target_compile_definitions(detector PRIVATE XEN_HAS_CUDA_RUNTIME=0)
endif()
if(XEN_ONNXRUNTIME_HAS_DIRECTML)
    # D3D11/D3D12 互操作与运行时 shader 编译只依赖 Windows SDK 导入库，
    # 不新增需要部署的第三方 DLL；DirectML.dll 仍由 ORT 部署规则复制。
    target_link_libraries(detector PRIVATE d3d11 d3d12 dxgi d3dcompiler)
    target_compile_definitions(detector PRIVATE XEN_HAS_DIRECTML_INTEROP=1)
else()
    target_compile_definitions(detector PRIVATE XEN_HAS_DIRECTML_INTEROP=0)
endif()
if(XEN_ONNXRUNTIME_HAS_OPENVINO)
    target_compile_definitions(detector PRIVATE XEN_HAS_OPENVINO_PROVIDER=1)
else()
    target_compile_definitions(detector PRIVATE XEN_HAS_OPENVINO_PROVIDER=0)
endif()

# ─── 实时闭环模块 ───────────────────────────────────────

add_library(clock_sync STATIC
    Xen/clock_sync/clock_sync.cpp)
target_include_directories(clock_sync PUBLIC ${PROJECT_SOURCE_DIR}/Xen)
target_link_libraries(clock_sync
    PRIVATE xen_common Threads::Threads bcrypt ws2_32)

add_library(capture STATIC
    Xen/capture/capture.cpp
    Xen/capture/duplication.cpp
    Xen/capture/network.cpp
    Xen/capture/ndi.cpp
    Xen/capture/udp.cpp
    Xen/capture/xudp.cpp
    Xen/capture/xudp_protocol.cpp)
target_include_directories(capture PUBLIC
    ${PROJECT_SOURCE_DIR}/Xen
    ${OpenCV_INCLUDE_DIRS})
target_link_libraries(capture PUBLIC ${OpenCV_LIBS} log
    PRIVATE clock_sync bcrypt d3d11 dxgi ws2_32)
if(XEN_HAS_NDI)
    target_include_directories(capture PUBLIC ${XEN_NDI_INCLUDE_DIR})
    target_link_libraries(capture PRIVATE ${XEN_NDI_LIB})
    target_compile_definitions(capture PUBLIC XEN_HAS_NDI=1)
else()
    target_compile_definitions(capture PUBLIC XEN_HAS_NDI=0)
endif()

add_library(sender STATIC
    Xen/sender/sender.cpp
    Xen/sender/report.cpp)
target_include_directories(sender PUBLIC
    ${PROJECT_SOURCE_DIR}/Xen
    ${OpenCV_INCLUDE_DIRS})
target_link_libraries(sender
    PUBLIC capture log
    PRIVATE xen_common bcrypt ws2_32)

add_library(aim STATIC
    Xen/aim/aim.cpp
    Xen/aim/aim_geometry.cpp
    Xen/aim/aim_tracking.cpp
    Xen/aim/aim_tracking_match.cpp
    Xen/aim/aim_history.cpp
    Xen/aim/aim_projection.cpp
    Xen/aim/aim_control_observer.cpp
    Xen/aim/aim_control.cpp
    Xen/aim/aim_evaluation.cpp)
target_include_directories(aim PUBLIC
    ${PROJECT_SOURCE_DIR}/Xen
    ${OpenCV_INCLUDE_DIRS})
target_link_libraries(aim PUBLIC log ${OpenCV_LIBS} PRIVATE nlohmann_json::nlohmann_json)

add_library(auto_stop STATIC Xen/auto_stop/auto_stop.cpp Xen/auto_stop/cycle_timing_catalog.cpp)
target_include_directories(auto_stop PUBLIC ${PROJECT_SOURCE_DIR}/Xen)
target_link_libraries(auto_stop PUBLIC nlohmann_json::nlohmann_json)

add_library(mouse STATIC
    Xen/mouse/mouse.cpp
    Xen/mouse/kmbox_net.cpp
    Xen/mouse/makcu.cpp)
target_include_directories(mouse PUBLIC ${PROJECT_SOURCE_DIR}/Xen)
target_link_libraries(mouse PUBLIC log PRIVATE user32 ws2_32 shell32 ole32 uuid)

add_library(movement STATIC Xen/movement/movement.cpp Xen/movement/timeline.cpp Xen/movement/recording.cpp)
target_include_directories(movement PUBLIC ${PROJECT_SOURCE_DIR}/Xen)
target_link_libraries(movement PUBLIC mouse nlohmann_json::nlohmann_json xen_common PRIVATE log Threads::Threads)

add_library(auto_stop_worker STATIC
    Xen/auto_stop/auto_stop_worker.cpp
    Xen/auto_stop/auto_stop_worker_arbiter.cpp
    Xen/auto_stop/auto_stop_worker_run_helpers.cpp
    Xen/auto_stop/auto_stop_worker_loop.cpp)
target_include_directories(auto_stop_worker PUBLIC ${PROJECT_SOURCE_DIR}/Xen)
target_link_libraries(auto_stop_worker PUBLIC auto_stop mouse PRIVATE Threads::Threads)
add_library(hud_stop STATIC Xen/auto_stop/hud_stop.cpp)
target_link_libraries(hud_stop PUBLIC auto_stop)
target_link_libraries(auto_stop_worker PRIVATE hud_stop winmm)

add_library(trigger STATIC Xen/trigger/trigger.cpp)
target_include_directories(trigger PUBLIC ${PROJECT_SOURCE_DIR}/Xen ${OpenCV_INCLUDE_DIRS})
add_library(trigger_worker STATIC Xen/trigger/trigger_worker.cpp)
target_link_libraries(trigger_worker PUBLIC trigger auto_stop_worker mouse log xen_common PRIVATE Threads::Threads)
add_library(weapon STATIC Xen/weapon/weapon.cpp Xen/weapon/weapon_timing.cpp)
target_include_directories(weapon PUBLIC ${PROJECT_SOURCE_DIR}/Xen)
target_link_libraries(weapon PUBLIC nlohmann_json::nlohmann_json PRIVATE ws2_32 advapi32 Threads::Threads)
add_library(recoil STATIC Xen/recoil/recoil.cpp Xen/recoil/recoil_store.cpp Xen/recoil/motion_ledger.cpp Xen/recoil/recoil_calibration.cpp)
target_include_directories(recoil PUBLIC ${PROJECT_SOURCE_DIR}/Xen)
target_link_libraries(recoil PUBLIC nlohmann_json::nlohmann_json PRIVATE bcrypt)
add_library(recoil_worker STATIC Xen/recoil/recoil_worker.cpp)
target_link_libraries(recoil_worker PUBLIC recoil trigger_worker mouse xen_common PRIVATE Threads::Threads)
add_library(recoil_archive STATIC Xen/recoil/recoil_archive.cpp)
target_link_libraries(recoil_archive PUBLIC recoil_worker xen_common PRIVATE Threads::Threads)
add_library(keyboard STATIC
    Xen/keyboard/keyboard.cpp)
target_include_directories(keyboard PUBLIC ${PROJECT_SOURCE_DIR}/Xen)
target_link_libraries(keyboard PUBLIC log PRIVATE user32)

add_library(config STATIC
    Xen/config/config.cpp
    Xen/config/config_load.cpp
    Xen/config/config_validate.cpp)
target_include_directories(config
    PUBLIC
        ${PROJECT_SOURCE_DIR}/Xen
        ${OpenCV_INCLUDE_DIRS}
    PRIVATE
        ${XEN_SIMPLEINI_INCLUDE_DIR})
target_link_libraries(config PUBLIC log trigger weapon recoil movement)
add_library(app_release STATIC
    Xen/app/release_contract.cpp)
target_include_directories(app_release PUBLIC
    ${PROJECT_SOURCE_DIR}/Xen
    ${OpenCV_INCLUDE_DIRS})
target_link_libraries(app_release
    PUBLIC nlohmann_json::nlohmann_json)

add_library(app_launcher STATIC
    Xen/app/launcher_decision.cpp)
target_include_directories(app_launcher PUBLIC ${PROJECT_SOURCE_DIR}/Xen)
target_link_libraries(app_launcher
    PUBLIC app_release
    PRIVATE config)

add_library(app_startup STATIC
    Xen/app/startup.cpp)
target_include_directories(app_startup PUBLIC ${PROJECT_SOURCE_DIR}/Xen)

add_library(data_collection STATIC
    Xen/data_collection/data_collection.cpp)
target_include_directories(data_collection PUBLIC
    ${PROJECT_SOURCE_DIR}/Xen ${OpenCV_INCLUDE_DIRS})
target_link_libraries(data_collection PUBLIC ${OpenCV_LIBS}
    PRIVATE nlohmann_json::nlohmann_json bcrypt Threads::Threads log)

add_library(model_workspace STATIC
    Xen/model_workspace/model_workspace.cpp)
target_include_directories(model_workspace PUBLIC ${PROJECT_SOURCE_DIR}/Xen)
target_link_libraries(model_workspace PUBLIC data_collection
    PRIVATE nlohmann_json::nlohmann_json bcrypt shell32 comdlg32 log)

add_library(input_training STATIC Xen/input_training/input_training.cpp)
target_include_directories(input_training PUBLIC ${PROJECT_SOURCE_DIR}/Xen)
target_link_libraries(input_training PUBLIC xen_common PRIVATE nlohmann_json::nlohmann_json Threads::Threads)

add_library(runtime STATIC
    Xen/runtime/runtime.cpp
    Xen/runtime/runtime_init.cpp
    Xen/runtime/runtime_pipeline.cpp
    Xen/runtime/runtime_queue.cpp
    Xen/runtime/camera_motion.cpp)
target_include_directories(runtime PUBLIC ${PROJECT_SOURCE_DIR}/Xen)
target_link_libraries(runtime
    PUBLIC detector capture aim auto_stop auto_stop_worker trigger_worker recoil_worker recoil_archive weapon mouse keyboard config log data_collection input_training movement
    PRIVATE Threads::Threads)

add_library(app_input STATIC
    Xen/app/input_router.cpp)
target_include_directories(app_input PUBLIC ${PROJECT_SOURCE_DIR}/Xen)
target_link_libraries(app_input PUBLIC runtime)

add_library(xen_debug STATIC
    Xen/debug/debug.cpp
    Xen/debug/debug_summary.cpp
    Xen/debug/debug_formatters.cpp
    Xen/debug/debug_report_csv.cpp
    Xen/debug/debug_report_json.cpp
    Xen/debug/debug_publish.cpp
    Xen/debug/recoil_report.cpp
    Xen/debug/auxiliary_report.cpp
    Xen/debug/session_archive.cpp)
target_include_directories(xen_debug PUBLIC
    ${PROJECT_SOURCE_DIR}/Xen
    ${OpenCV_INCLUDE_DIRS})
target_link_libraries(xen_debug PUBLIC log aim mouse auto_stop auto_stop_worker trigger recoil weapon xen_common)

add_library(benchmark STATIC
    Xen/benchmark/benchmark.cpp
    Xen/benchmark/benchmark_options.cpp
    Xen/benchmark/benchmark_validation.cpp
    Xen/benchmark/benchmark_publish.cpp)
target_include_directories(benchmark PUBLIC ${PROJECT_SOURCE_DIR}/Xen)
target_link_libraries(benchmark
    PUBLIC runtime xen_debug
    PRIVATE crash log)

add_library(mouse_benchmark STATIC
    Xen/mouse_benchmark/mouse_benchmark.cpp)
target_include_directories(mouse_benchmark PUBLIC ${PROJECT_SOURCE_DIR}/Xen)
target_link_libraries(mouse_benchmark
    PUBLIC mouse
    PRIVATE crash log)

add_library(debug_runner STATIC Xen/auto_stop_probe/debug_runner.cpp
    Xen/auto_stop_probe/counterpulse_hud.cpp)
target_include_directories(debug_runner PUBLIC ${PROJECT_SOURCE_DIR}/Xen)
target_link_libraries(debug_runner PUBLIC config mouse capture input_training nlohmann_json::nlohmann_json
    PRIVATE user32 gdi32)
add_library(debug_session STATIC
    Xen/debug_session/debug_session.cpp
    Xen/debug_session/debug_session_helpers.cpp
    Xen/debug_session/debug_session_workers.cpp
    Xen/debug_session/debug_session_grenade.cpp
    Xen/debug_session/movement_library_internal.cpp)
add_library(grenade_alignment STATIC Xen/grenade_alignment/grenade_alignment.cpp Xen/grenade_alignment/reference.cpp Xen/grenade_alignment/waitable_timer.cpp)
target_include_directories(grenade_alignment PUBLIC ${PROJECT_SOURCE_DIR}/Xen ${OpenCV_INCLUDE_DIRS})
target_link_libraries(grenade_alignment PUBLIC capture movement mouse nlohmann_json::nlohmann_json xen_common
    PRIVATE log ${OpenCV_LIBS} bcrypt)
# 雷达位置服务：纯算法与数据模型，不依赖OBS/Runtime，可独立单测。
add_library(radar STATIC
    Xen/radar/radar.cpp
    Xen/radar/detector.cpp
    Xen/radar/detector_circle.cpp
    Xen/radar/detector_fallback.cpp
    Xen/radar/calibration.cpp
    Xen/radar/anchors.cpp
    Xen/radar/movement_anchors.cpp
    Xen/radar/service.cpp
    Xen/radar/service_vision.cpp
    Xen/radar/service_io.cpp
    Xen/radar/yaw_assist.cpp)
target_include_directories(radar PUBLIC ${PROJECT_SOURCE_DIR}/Xen ${OpenCV_INCLUDE_DIRS})
target_link_libraries(radar PUBLIC nlohmann_json::nlohmann_json xen_common
    PRIVATE log ${OpenCV_LIBS})
add_library(movement_radar_assist STATIC
    Xen/movement/radar_assist.cpp
    Xen/movement/radar_assist_math.cpp
    Xen/movement/radar_assist_flying.cpp
    Xen/movement/radar_assist_cycle.cpp)
target_include_directories(movement_radar_assist PUBLIC ${PROJECT_SOURCE_DIR}/Xen)
target_link_libraries(movement_radar_assist PUBLIC movement radar weapon config xen_common
    PRIVATE log Threads::Threads)
target_include_directories(debug_session PUBLIC ${PROJECT_SOURCE_DIR}/Xen)
target_link_libraries(debug_session PUBLIC runtime weapon nlohmann_json::nlohmann_json
    PRIVATE debug_runner grenade_alignment radar recoil_archive capture log Threads::Threads)
target_compile_definitions(debug_session PRIVATE
    XEN_DEBUG_BUILD_COMMIT="${XEN_BUILD_GIT_COMMIT}"
    XEN_DEBUG_BUILD_DIRTY=${XEN_BUILD_GIT_DIRTY}
    XEN_DEBUG_RUNTIME_ID="${XEN_BUILD_RUNTIME_ID}")


# OBS内嵌菜单随Worker编译，复用现有道具接口，不提供手机选择入口。
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${PROJECT_SOURCE_DIR}/Xen/grenade_web/page.html")
file(READ "${PROJECT_SOURCE_DIR}/Xen/grenade_web/page.html" XEN_GRENADE_OBS_HTML)
configure_file(Xen/grenade_web/page.h.in generated/grenade_obs_page.h @ONLY)
add_library(grenade_web STATIC
    Xen/grenade_web/server.cpp
    Xen/grenade_web/server_catalog.cpp
    Xen/grenade_web/server_radar_batch.cpp)
target_include_directories(grenade_web PUBLIC ${PROJECT_SOURCE_DIR}/Xen
    PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated ${OpenCV_INCLUDE_DIRS})
target_link_libraries(grenade_web PUBLIC weapon PRIVATE debug_session grenade_alignment radar movement nlohmann_json::nlohmann_json ${OpenCV_LIBS} ws2_32 iphlpapi bcrypt log)

add_library(overlay STATIC
    Xen/overlay/overlay.cpp Xen/overlay/overlay_theme.cpp Xen/overlay/overlay_overview.cpp
    Xen/overlay/overlay_detection_page.cpp Xen/overlay/overlay_aim_input_page.cpp
    Xen/overlay/overlay_auxiliary_page.cpp Xen/overlay/overlay_workspace_page.cpp
    Xen/overlay/recoil_panel.cpp Xen/overlay/input_training_panel.cpp
    Xen/overlay/debug_panel.cpp Xen/overlay/movement_panel.cpp Xen/overlay/movement_hud.cpp)
target_include_directories(overlay PUBLIC ${PROJECT_SOURCE_DIR}/Xen)
target_link_libraries(overlay
    PUBLIC runtime config model_workspace debug_session
    PRIVATE imgui recoil d3d11 dxgi dwmapi shell32)

