# Xen 可执行程序与工具目标（由根目录 CMakeLists.txt 引入）

add_executable(xen_app WIN32
    Xen/app/main.cpp
    Xen/app/model_catalog.cpp
    Xen/app/xen.rc)
set_target_properties(xen_app PROPERTIES OUTPUT_NAME Xen)
set(XEN_MODEL_TOOLS_OUTPUT "${CMAKE_CURRENT_BINARY_DIR}")
if(CMAKE_CONFIGURATION_TYPES)
    string(APPEND XEN_MODEL_TOOLS_OUTPUT "/$<CONFIG>")
endif()
# 与现有运行库部署相同：本项目未重写RUNTIME_OUTPUT_DIRECTORY。
# 不用TARGET_FILE_DIR查询，避免CMake 3.18的隐式反向依赖形成循环。
add_custom_target(model_workspace_tools
    COMMAND ${CMAKE_COMMAND} -E make_directory
        "${XEN_MODEL_TOOLS_OUTPUT}/tools/model-data"
        "${XEN_MODEL_TOOLS_OUTPUT}/tools/recoil"
        "${XEN_MODEL_TOOLS_OUTPUT}/tools/source"
        "${XEN_MODEL_TOOLS_OUTPUT}/tools/review"
        "${XEN_MODEL_TOOLS_OUTPUT}/assets/recoil"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${PROJECT_SOURCE_DIR}/assets/weapon_catalog.inc"
        "${PROJECT_SOURCE_DIR}/assets/weapon_fire_intervals.json"
        "${PROJECT_SOURCE_DIR}/assets/p3-cycle-profiles.json"
        "${XEN_MODEL_TOOLS_OUTPUT}/assets"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${PROJECT_SOURCE_DIR}/scripts/start_source_context_session.ps1"
        "${XEN_MODEL_TOOLS_OUTPUT}/tools/source"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${PROJECT_SOURCE_DIR}/scripts/review_run.py"
        "${XEN_MODEL_TOOLS_OUTPUT}/tools/review"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${PROJECT_SOURCE_DIR}/scripts/model_data_pipeline.py"
        "${PROJECT_SOURCE_DIR}/scripts/model_data_review.html"
        "${PROJECT_SOURCE_DIR}/scripts/model_training_environment.py"
        "${PROJECT_SOURCE_DIR}/scripts/model_training_requirements.txt"
        "${XEN_MODEL_TOOLS_OUTPUT}/tools/model-data"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${PROJECT_SOURCE_DIR}/scripts/import_recoil_profiles.py"
        "${PROJECT_SOURCE_DIR}/scripts/migrate_legacy_recoil_profiles.py"
        "${PROJECT_SOURCE_DIR}/scripts/invoke_recoil_legacy_acceptance.ps1"
        "${PROJECT_SOURCE_DIR}/scripts/build_recoil_dataset.py"
        "${XEN_MODEL_TOOLS_OUTPUT}/tools/recoil"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${PROJECT_SOURCE_DIR}/assets/recoil/legacy_manifest.json"
        "${PROJECT_SOURCE_DIR}/assets/recoil/README.md"
        "${XEN_MODEL_TOOLS_OUTPUT}/assets/recoil"
    VERBATIM)
add_dependencies(xen_app model_workspace_tools)
target_link_libraries(xen_app PRIVATE
    overlay app_input app_startup runtime xen_debug config crash log app_release grenade_web movement_radar_assist)
if(WIN32)
    xen_deploy_runtime_dlls(xen_app OPENCV ORT NDI)
endif()

add_executable(xen_launcher WIN32
    Xen/app/launcher.cpp
    Xen/app/model_catalog.cpp
    Xen/app/xen.rc)
set_target_properties(xen_launcher PROPERTIES OUTPUT_NAME XenLauncher)
target_link_libraries(xen_launcher PRIVATE app_release config)
target_link_libraries(xen_launcher PRIVATE app_launcher)
xen_deploy_runtime_dlls(xen_launcher)

add_executable(xen_sender
    Xen/sender/main.cpp)
set_target_properties(xen_sender PROPERTIES OUTPUT_NAME XenSender)
target_link_libraries(xen_sender PRIVATE sender capture crash log)
if(WIN32)
    xen_deploy_runtime_dlls(xen_sender OPENCV NDI)
endif()

add_executable(xen_benchmark
    Xen/benchmark/main.cpp)

# 原图离线验证不实例化 Capture/Mouse；复用实际 Detector、背景生产者和 Aim。
add_executable(camera_motion_benchmark
    Xen/benchmark/camera_motion_benchmark.cpp
    Xen/runtime/camera_motion.cpp)
target_include_directories(camera_motion_benchmark PRIVATE ${PROJECT_SOURCE_DIR}/Xen)
target_link_libraries(camera_motion_benchmark PRIVATE
    detector aim config nlohmann_json::nlohmann_json)
xen_deploy_runtime_dlls(camera_motion_benchmark OPENCV ORT)
set_target_properties(xen_benchmark PROPERTIES OUTPUT_NAME XenBenchmark)
target_link_libraries(xen_benchmark PRIVATE benchmark)
if(WIN32)
    xen_deploy_runtime_dlls(xen_benchmark OPENCV ORT NDI)
endif()

add_executable(xen_mouse_benchmark
    Xen/mouse_benchmark/main.cpp)

# 离线视频采集：把已录制视频按中心 ROI 送检，写出 data_collection 同构 session，
# 复用 model_workspace 的 prelabel/review/export/train，不需要再打一局。
add_executable(xen_video_collect Xen/video_collect/main.cpp)
target_include_directories(xen_video_collect PRIVATE ${PROJECT_SOURCE_DIR}/Xen)
target_link_libraries(xen_video_collect PRIVATE detector nlohmann_json::nlohmann_json bcrypt)
if(WIN32)
    xen_deploy_runtime_dlls(xen_video_collect OPENCV)
endif()

# 有界 WASD 设备试验独立于生产 Runtime；真实运行须显式确认。
add_executable(auto_stop_probe Xen/auto_stop_probe/main.cpp)
target_include_directories(auto_stop_probe PRIVATE ${PROJECT_SOURCE_DIR}/Xen)
target_link_libraries(auto_stop_probe PRIVATE config mouse nlohmann_json::nlohmann_json)

# 单组反向脉冲点射标定：与生产Runtime互斥，显式前台双授权。
add_executable(auto_stop_counterpulse Xen/auto_stop_probe/counterpulse_main.cpp)
target_include_directories(auto_stop_counterpulse PRIVATE ${PROJECT_SOURCE_DIR}/Xen)
target_link_libraries(auto_stop_counterpulse PRIVATE debug_runner)
if(WIN32)
    target_link_libraries(auto_stop_counterpulse PRIVATE user32 gdi32)
    xen_deploy_runtime_dlls(auto_stop_counterpulse OPENCV NDI)
endif()

set_target_properties(
    xen_mouse_benchmark PROPERTIES OUTPUT_NAME XenMouseBenchmark)
target_link_libraries(xen_mouse_benchmark PRIVATE mouse_benchmark)

