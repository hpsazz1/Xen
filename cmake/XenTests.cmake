# Xen CTest 用例与测试夹具目标（在 BUILD_TESTING=ON 时由根目录 CMakeLists.txt 引入）

    # 测试解释器必须先于任何命令登记解析，不能依赖第二次配置留下的缓存。
    find_program(XEN_POWERSHELL7_EXECUTABLE NAMES pwsh)
    if(NOT XEN_POWERSHELL7_EXECUTABLE)
        message(FATAL_ERROR "PowerShell 7 executable not found: pwsh")
    endif()
    set(XEN_WINDOWS_POWERSHELL
        "$ENV{SystemRoot}/System32/WindowsPowerShell/v1.0/powershell.exe")
    if(NOT EXISTS "${XEN_WINDOWS_POWERSHELL}")
        message(FATAL_ERROR
            "Windows PowerShell 5 executable not found: ${XEN_WINDOWS_POWERSHELL}")
    endif()
    find_program(XEN_PYTHON_EXECUTABLE NAMES python python3)
    if(NOT XEN_PYTHON_EXECUTABLE)
        message(FATAL_ERROR "Python executable not found: python or python3")
    endif()
    add_executable(weapon_tests tests/weapon_tests.cpp)
    add_executable(gsi_accept_recovery_tests tests/gsi_accept_recovery_tests.cpp)
    target_include_directories(gsi_accept_recovery_tests PRIVATE ${PROJECT_SOURCE_DIR}/Xen)
    target_link_libraries(gsi_accept_recovery_tests PRIVATE nlohmann_json::nlohmann_json ws2_32 advapi32 Threads::Threads)
    add_test(NAME gsi_accept_recovery_tests COMMAND gsi_accept_recovery_tests)
    set_tests_properties(gsi_accept_recovery_tests PROPERTIES TIMEOUT 30)
    add_executable(gsi_transport_lifecycle_tests tests/gsi_transport_lifecycle_tests.cpp)
    target_link_libraries(gsi_transport_lifecycle_tests PRIVATE nlohmann_json::nlohmann_json ws2_32 Threads::Threads)
    target_include_directories(gsi_transport_lifecycle_tests PRIVATE Xen)
    add_test(NAME gsi_transport_lifecycle_tests COMMAND gsi_transport_lifecycle_tests)
    set_tests_properties(gsi_transport_lifecycle_tests PROPERTIES TIMEOUT 30)
    add_executable(weapon_timing_tests tests/weapon_timing_tests.cpp)
    target_link_libraries(weapon_timing_tests PRIVATE weapon)
    target_compile_definitions(weapon_timing_tests PRIVATE XEN_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
    add_test(NAME weapon_timing_tests COMMAND weapon_timing_tests)
    add_executable(weapon_stop_integration_tests tests/weapon_stop_integration_tests.cpp)
    target_link_libraries(weapon_stop_integration_tests PRIVATE weapon trigger_worker auto_stop_worker aim)
    add_test(NAME weapon_stop_integration_tests COMMAND weapon_stop_integration_tests)
    target_link_libraries(weapon_tests PRIVATE weapon)
    add_test(NAME weapon_tests COMMAND weapon_tests)
    add_executable(movement_hud_tests tests/movement_hud_tests.cpp)
    target_include_directories(movement_hud_tests PRIVATE ${PROJECT_SOURCE_DIR}/Xen)
    add_test(NAME movement_hud_tests COMMAND movement_hud_tests)
    foreach(test_name recoil_tests recoil_store_tests motion_ledger_tests)
        add_executable(${test_name} tests/${test_name}.cpp)
        target_link_libraries(${test_name} PRIVATE recoil)
        add_test(NAME ${test_name} COMMAND ${test_name})
    endforeach()
    add_executable(recoil_source_receipt_tests tests/recoil_source_receipt_tests.cpp)
    target_link_libraries(recoil_source_receipt_tests PRIVATE recoil_worker)
    add_test(NAME recoil_source_receipt_tests COMMAND recoil_source_receipt_tests)
    set_tests_properties(recoil_source_receipt_tests PROPERTIES TIMEOUT 30)
    add_executable(recoil_worker_tests tests/recoil_worker_tests.cpp)
    # 真实旧数据仅本地提供参数，不分发到默认测试夹具。
    add_executable(recoil_legacy_parity_tests tests/recoil_legacy_parity_tests.cpp)
    target_link_libraries(recoil_legacy_parity_tests PRIVATE recoil nlohmann_json::nlohmann_json)
    add_test(NAME import_recoil_profiles_tests COMMAND "${XEN_PYTHON_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tests/import_recoil_profiles_tests.py")
    add_test(NAME migrate_legacy_recoil_profiles_tests COMMAND "${XEN_PYTHON_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tests/migrate_legacy_recoil_profiles_tests.py"
        --store-test "$<TARGET_FILE:recoil_store_tests>")
    target_link_libraries(recoil_worker_tests PRIVATE recoil_worker)
    add_test(NAME recoil_worker_tests COMMAND recoil_worker_tests)
    add_executable(recoil_archive_tests tests/recoil_archive_tests.cpp)
    target_link_libraries(recoil_archive_tests PRIVATE recoil_archive)
    xen_deploy_runtime_dlls(recoil_archive_tests OPENCV)
    add_test(NAME recoil_archive_tests COMMAND recoil_archive_tests)
    add_executable(recoil_config_tests tests/recoil_config_tests.cpp)
    target_link_libraries(recoil_config_tests PRIVATE config)
    xen_deploy_runtime_dlls(recoil_config_tests OPENCV)
    add_test(NAME recoil_config_tests COMMAND recoil_config_tests)
    add_executable(aim_external_motion_tests tests/aim_external_motion_tests.cpp)
    target_link_libraries(aim_external_motion_tests PRIVATE aim log)
    xen_deploy_runtime_dlls(aim_external_motion_tests OPENCV)
    add_test(NAME aim_external_motion_tests COMMAND aim_external_motion_tests)
    add_executable(aim_recoil_integration_tests tests/aim_recoil_integration_tests.cpp)
    target_link_libraries(aim_recoil_integration_tests PRIVATE aim log recoil_worker)
    xen_deploy_runtime_dlls(aim_recoil_integration_tests OPENCV)
    add_test(NAME aim_recoil_integration_tests COMMAND aim_recoil_integration_tests)
    add_executable(recoil_report_tests tests/recoil_report_tests.cpp)
    target_link_libraries(recoil_report_tests PRIVATE xen_debug)
    xen_deploy_runtime_dlls(recoil_report_tests OPENCV)
    add_test(NAME recoil_report_tests COMMAND recoil_report_tests)
    add_executable(app_report_lifecycle_tests tests/app_report_lifecycle_tests.cpp)
    target_link_libraries(app_report_lifecycle_tests PRIVATE xen_debug recoil_archive)
    xen_deploy_runtime_dlls(app_report_lifecycle_tests OPENCV)
    add_test(NAME app_report_lifecycle_tests COMMAND app_report_lifecycle_tests)
    set_tests_properties(app_report_lifecycle_tests PROPERTIES TIMEOUT 30)
    add_executable(app_report_interleave_tests tests/app_report_interleave_tests.cpp)
    target_link_libraries(app_report_interleave_tests PRIVATE xen_debug recoil_archive)
    xen_deploy_runtime_dlls(app_report_interleave_tests OPENCV)
    add_test(NAME app_report_interleave_tests COMMAND app_report_interleave_tests)
    set_tests_properties(app_report_interleave_tests PROPERTIES TIMEOUT 60)
    add_executable(app_report_async_failure_tests tests/app_report_async_failure_tests.cpp)
    target_link_libraries(app_report_async_failure_tests PRIVATE xen_debug)
    xen_deploy_runtime_dlls(app_report_async_failure_tests OPENCV)
    add_test(NAME app_report_async_failure_tests COMMAND app_report_async_failure_tests)
    set_tests_properties(app_report_async_failure_tests PROPERTIES TIMEOUT 30)
    add_test(NAME review_run_tests COMMAND "${XEN_PYTHON_EXECUTABLE}" -B -X utf8
        "${PROJECT_SOURCE_DIR}/tests/review_run_tests.py")
    # 离线像素专项依赖可加载的本地扩展；模块存在不等于同一解释器可以导入。
    execute_process(
        COMMAND "${XEN_PYTHON_EXECUTABLE}" -B -X utf8 -c
            "import sys, numpy, cv2; print('Python ' + sys.version.split()[0] + ', NumPy ' + numpy.__version__ + ', OpenCV ' + cv2.__version__)"
        RESULT_VARIABLE XEN_PYTHON_MODULES_RESULT
        OUTPUT_VARIABLE XEN_PYTHON_MODULES_OUTPUT
        ERROR_VARIABLE XEN_PYTHON_MODULES_ERROR
        TIMEOUT 30
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_STRIP_TRAILING_WHITESPACE)
    if(NOT XEN_PYTHON_MODULES_RESULT STREQUAL "0")
        message(FATAL_ERROR
            "测试 Python 无法加载 NumPy/OpenCV：${XEN_PYTHON_EXECUTABLE}\n"
            "退出结果：${XEN_PYTHON_MODULES_RESULT}\n${XEN_PYTHON_MODULES_ERROR}")
    endif()
    message(STATUS "测试 Python：${XEN_PYTHON_EXECUTABLE} (${XEN_PYTHON_MODULES_OUTPUT})")
    add_test(NAME recoil_dataset_tests
        COMMAND "${XEN_PYTHON_EXECUTABLE}" -B -X utf8 "${PROJECT_SOURCE_DIR}/tests/recoil_dataset_tests.py")
    add_test(NAME recoil_batch_dataset_tests
        COMMAND "${XEN_PYTHON_EXECUTABLE}" -B -X utf8 "${PROJECT_SOURCE_DIR}/tests/recoil_batch_dataset_tests.py")
    add_test(NAME recoil_archive_dataset_tests
        COMMAND "${XEN_PYTHON_EXECUTABLE}" -B -X utf8 "${PROJECT_SOURCE_DIR}/tests/recoil_archive_dataset_tests.py" "$<TARGET_FILE:recoil_archive_tests>")
    add_executable(log_tests
        tests/log_tests.cpp)
    # 生产消费者只依赖 log.h；本测试额外验证 Xen 不触碰外部 spdlog registry。
    target_link_libraries(log_tests PRIVATE log spdlog::spdlog)
    add_test(NAME log_tests COMMAND log_tests)

    add_executable(log_saturation_shutdown_tests tests/log_saturation_shutdown_tests.cpp)
    target_include_directories(log_saturation_shutdown_tests PRIVATE ${PROJECT_SOURCE_DIR}/Xen)
    target_link_libraries(log_saturation_shutdown_tests PRIVATE spdlog::spdlog Threads::Threads)
    add_test(NAME log_saturation_shutdown_tests COMMAND log_saturation_shutdown_tests)
    set_tests_properties(log_saturation_shutdown_tests PROPERTIES TIMEOUT 30)

    add_executable(crash_tests
        tests/crash_tests.cpp)
    target_link_libraries(crash_tests PRIVATE crash log)
    add_test(NAME crash_tests COMMAND crash_tests)

    # 部署闭包是 CMake 脚本级契约，不需要真实 SDK。两阶段测试在同一临时
    # 输出目录切换授权清单，覆盖陈旧 DLL 清理、同名来源替换和 SHA-256 报告。
    add_test(NAME runtime_deployment_tests
        COMMAND ${CMAKE_COMMAND}
            "-DXEN_DEPLOY_SCRIPT=${PROJECT_SOURCE_DIR}/scripts/deploy_runtime_file.cmake"
            "-DXEN_DEPLOY_TEST_ROOT=${CMAKE_BINARY_DIR}/runtime-deployment-tests"
            -P "${PROJECT_SOURCE_DIR}/tests/runtime_deployment_tests.cmake")

    if(WIN32 AND XEN_ONNXRUNTIME_HAS_TENSORRT)
        # 元数据夹具调用生产共用的解析/部署规则，在原 owned 深根验证全部合同。
        # 真实根工程仍启用 CXX/CUDA；夹具不重复依赖深路径编译器中间文件。
        # Visual Studio 即使 LANGUAGES NONE 也先运行 MSBuild 查询 VCTargetsPath；
        # 元数据工程显式采用 Ninja Multi-Config，避免引入无关的编译器/项目探测。
        get_filename_component(xen_cmake_bin "${CMAKE_COMMAND}" DIRECTORY)
        find_program(XEN_METADATA_NINJA_EXECUTABLE NAMES ninja
            HINTS "${xen_cmake_bin}/../../Ninja")
        add_test(NAME runtime_component_producer_tests
            COMMAND ${CMAKE_COMMAND}
                "-DXEN_SOURCE_DIR=${PROJECT_SOURCE_DIR}"
                "-DXEN_COMPONENT_TEST_ROOT=${CMAKE_BINARY_DIR}/runtime-component-producer-tests"
                "-DXEN_GENERATOR=Ninja Multi-Config"
                "-DXEN_METADATA_NINJA_EXECUTABLE=${XEN_METADATA_NINJA_EXECUTABLE}"
                "-DXEN_OPENCV_DIR=${OpenCV_DIR}"
                "-DXEN_CUDA_ROOT=${XEN_CUDA_ROOT}"
                "-DXEN_TENSORRT_PROVIDER_DLL=${ONNXRUNTIME_RUNTIME_DIR}/onnxruntime_providers_tensorrt.dll"
                "-DXEN_TENSORRT_MAJOR=${XEN_TENSORRT_MAJOR}"
                "-DXEN_SPDLOG_SOURCE_DIR=${spdlog_SOURCE_DIR}"
                "-DXEN_SIMPLEINI_SOURCE_DIR=${simpleini_SOURCE_DIR}"
                "-DXEN_NLOHMANN_JSON_SOURCE_DIR=${nlohmann_json_SOURCE_DIR}"
                "-DXEN_IMGUI_SOURCE_DIR=${imgui_SOURCE_DIR}"
                "-DXEN_RUNTIME_LINKER=${CMAKE_LINKER}"
                "-DXEN_MSVC_REDIST_ROOT=${XEN_MSVC_REDIST_ROOT}"
                -P "${PROJECT_SOURCE_DIR}/tests/runtime_component_producer_tests.cmake")
    endif()

    # 纯算法测试不链接 ORT Session，避免测试解码和坐标数学时依赖 GPU
    # 运行环境；同时复用生产源码，防止测试复制一套实现。
    add_executable(detector_tests
        tests/detector_tests.cpp
        Xen/detector/preprocess.cpp
        Xen/detector/postprocess.cpp
        Xen/detector/postprocess_tasks.cpp)
    target_include_directories(detector_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/Xen
        ${OpenCV_INCLUDE_DIRS})
    target_link_libraries(detector_tests PRIVATE ${OpenCV_LIBS})
    xen_deploy_runtime_dlls(detector_tests OPENCV)
    add_test(NAME detector_tests COMMAND detector_tests)

    # 公有加载入口仍使用真实 ORT；仅在独立测试进程观察 SDK 借用生命周期。
    # MANUAL_INIT 必须覆盖所有消费 ORT C++ API 的 TU，不能混链普通 detector。
    add_executable(detector_typeinfo_lifetime_tests
        tests/detector_typeinfo_lifetime_tests.cpp
        Xen/detector/detector.cpp
        Xen/detector/detector_impl.cpp
        Xen/detector/session.cpp
        Xen/detector/session_setup.cpp
        Xen/detector/preprocess.cpp
        Xen/detector/postprocess.cpp
        Xen/detector/postprocess_tasks.cpp)
    target_include_directories(detector_typeinfo_lifetime_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/Xen
        ${ONNXRUNTIME_INCLUDE_DIR}
        ${OpenCV_INCLUDE_DIRS})
    target_compile_definitions(detector_typeinfo_lifetime_tests PRIVATE
        ORT_API_MANUAL_INIT
        XEN_HAS_CUDA_RUNTIME=0
        XEN_HAS_DIRECTML_INTEROP=0
        XEN_HAS_OPENVINO_PROVIDER=0)
    target_link_libraries(detector_typeinfo_lifetime_tests PRIVATE
        ${ONNXRUNTIME_LIB} ${OpenCV_LIBS} ${CMAKE_DL_LIBS} log Threads::Threads bcrypt)
    xen_deploy_runtime_dlls(detector_typeinfo_lifetime_tests OPENCV ORT)
    add_test(NAME detector_typeinfo_lifetime_tests
        COMMAND detector_typeinfo_lifetime_tests
            "${PROJECT_SOURCE_DIR}/tests/fixtures/detector_typeinfo_segmentation.onnx")

    # 分割真实模型测试独立于私有 detect 模型。只有模型与包含实例的真实图像
    # 同时显式配置时才加入构建图，避免默认测试下载权重或依赖外部数据。
    set(XEN_TEST_SEGMENTATION_MODEL "" CACHE FILEPATH
        "用于实例分割集成测试的 YOLOv8 兼容 ONNX 模型")
    set(XEN_TEST_SEGMENTATION_IMAGE "" CACHE FILEPATH
        "用于实例分割集成测试且确实包含目标的真实图像")
    if(XEN_TEST_SEGMENTATION_MODEL OR XEN_TEST_SEGMENTATION_IMAGE)
        if(NOT XEN_TEST_SEGMENTATION_MODEL OR
           NOT EXISTS "${XEN_TEST_SEGMENTATION_MODEL}")
            message(FATAL_ERROR
                "XEN_TEST_SEGMENTATION_MODEL does not exist: ${XEN_TEST_SEGMENTATION_MODEL}")
        endif()
        if(NOT XEN_TEST_SEGMENTATION_IMAGE OR
           NOT EXISTS "${XEN_TEST_SEGMENTATION_IMAGE}")
            message(FATAL_ERROR
                "XEN_TEST_SEGMENTATION_IMAGE does not exist: ${XEN_TEST_SEGMENTATION_IMAGE}")
        endif()
        add_executable(segmentation_model_test
            tests/segmentation_model_test.cpp)
        target_link_libraries(segmentation_model_test PRIVATE detector)
        if(WIN32)
            xen_deploy_runtime_dlls(
                segmentation_model_test OPENCV ORT)
        endif()
        add_test(NAME segmentation_model_test
            COMMAND segmentation_model_test
                "${XEN_TEST_SEGMENTATION_MODEL}"
                "${XEN_TEST_SEGMENTATION_IMAGE}")
    endif()

    # Pose 与 detect/segment 使用不同的输出契约和真实权重，独立配置可避免
    # 默认构建依赖外部模型；模型和真实图像必须成对提供。
    set(XEN_TEST_POSE_MODEL "" CACHE FILEPATH
        "用于姿态估计集成测试的 YOLOv8 兼容 ONNX 模型")
    set(XEN_TEST_POSE_IMAGE "" CACHE FILEPATH
        "用于姿态估计集成测试且包含人物的真实图像")
    if(XEN_TEST_POSE_MODEL OR XEN_TEST_POSE_IMAGE)
        if(NOT XEN_TEST_POSE_MODEL OR
           NOT EXISTS "${XEN_TEST_POSE_MODEL}")
            message(FATAL_ERROR
                "XEN_TEST_POSE_MODEL does not exist: ${XEN_TEST_POSE_MODEL}")
        endif()
        if(NOT XEN_TEST_POSE_IMAGE OR
           NOT EXISTS "${XEN_TEST_POSE_IMAGE}")
            message(FATAL_ERROR
                "XEN_TEST_POSE_IMAGE does not exist: ${XEN_TEST_POSE_IMAGE}")
        endif()
        add_executable(pose_model_test tests/pose_model_test.cpp)
        target_link_libraries(pose_model_test PRIVATE detector)
        if(WIN32)
            xen_deploy_runtime_dlls(pose_model_test OPENCV ORT)
        endif()
        add_test(NAME pose_model_test
            COMMAND pose_model_test
                "${XEN_TEST_POSE_MODEL}"
                "${XEN_TEST_POSE_IMAGE}")
    endif()

    # OBB 需要真实航拍图像验证旋转 NMS 和角度/宽高缩放，独立于其他
    # Detector 模型门禁，模型与图像必须成对显式配置。
    set(XEN_TEST_OBB_MODEL "" CACHE FILEPATH
        "用于旋转目标检测集成测试的 YOLOv8 兼容 ONNX 模型")
    set(XEN_TEST_OBB_IMAGE "" CACHE FILEPATH
        "用于旋转目标检测集成测试且包含旋转目标的真实图像")
    if(XEN_TEST_OBB_MODEL OR XEN_TEST_OBB_IMAGE)
        if(NOT XEN_TEST_OBB_MODEL OR
           NOT EXISTS "${XEN_TEST_OBB_MODEL}")
            message(FATAL_ERROR
                "XEN_TEST_OBB_MODEL does not exist: ${XEN_TEST_OBB_MODEL}")
        endif()
        if(NOT XEN_TEST_OBB_IMAGE OR
           NOT EXISTS "${XEN_TEST_OBB_IMAGE}")
            message(FATAL_ERROR
                "XEN_TEST_OBB_IMAGE does not exist: ${XEN_TEST_OBB_IMAGE}")
        endif()
        add_executable(obb_model_test tests/obb_model_test.cpp)
        target_link_libraries(obb_model_test PRIVATE detector)
        if(WIN32)
            xen_deploy_runtime_dlls(obb_model_test OPENCV ORT)
        endif()
        add_test(NAME obb_model_test
            COMMAND obb_model_test
                "${XEN_TEST_OBB_MODEL}"
                "${XEN_TEST_OBB_IMAGE}")
    endif()

    # 视频真值解析和 Recall 统计保持为无 Session 的纯算法测试；文件哈希使用
    # Windows CNG，JSON 使用已部署的 OpenCV FileStorage，不增加第三方依赖。
    add_executable(video_visibility_tests
        tests/video_visibility_tests.cpp
        Xen/detector/video_visibility.cpp)
    target_include_directories(video_visibility_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/Xen
        ${OpenCV_INCLUDE_DIRS})
    target_link_libraries(video_visibility_tests PRIVATE
        ${OpenCV_LIBS} bcrypt)
    xen_deploy_runtime_dlls(video_visibility_tests OPENCV)
    add_test(NAME video_visibility_tests COMMAND video_visibility_tests)

    add_executable(model_file_identity_tests tests/model_file_identity_tests.cpp)
    target_link_libraries(model_file_identity_tests PRIVATE detector)
    xen_deploy_runtime_dlls(model_file_identity_tests OPENCV ORT)
    add_test(NAME model_file_identity_tests COMMAND model_file_identity_tests
        "${PROJECT_SOURCE_DIR}/tests/fixtures/detector_identity_external.onnx")
    add_test(NAME model_file_identity_ascii_tests COMMAND model_file_identity_tests
        "${PROJECT_SOURCE_DIR}/tests/fixtures/detector_identity_external.onnx" --ascii)
    add_test(NAME model_file_identity_locale_tests COMMAND model_file_identity_tests
        "${PROJECT_SOURCE_DIR}/tests/fixtures/detector_identity_external.onnx" --existing-thread-locale)

    add_executable(mouse_benchmark_close_tests tests/mouse_benchmark_close_tests.cpp)
    target_link_libraries(mouse_benchmark_close_tests PRIVATE mouse_benchmark)
    xen_deploy_runtime_dlls(mouse_benchmark_close_tests)
    add_test(NAME mouse_benchmark_close_tests COMMAND mouse_benchmark_close_tests)

    add_executable(aim_tests
        tests/aim_tests.cpp
        tests/aim_feedback_budget_tests.cpp
        tests/aim_width_observation_tests.cpp)
    target_link_libraries(aim_tests PRIVATE aim log)
    xen_deploy_runtime_dlls(aim_tests OPENCV)
    add_test(NAME aim_tests COMMAND aim_tests)

    add_executable(aim_transition_smoothing_tests tests/aim_transition_smoothing_tests.cpp)
    target_link_libraries(aim_transition_smoothing_tests PRIVATE aim log)
    xen_deploy_runtime_dlls(aim_transition_smoothing_tests OPENCV)
    add_test(NAME aim_transition_smoothing_tests COMMAND aim_transition_smoothing_tests)

    add_executable(aim_human_kinematics_tests tests/aim_human_kinematics_tests.cpp)
    target_link_libraries(aim_human_kinematics_tests PRIVATE aim log nlohmann_json::nlohmann_json)
    xen_deploy_runtime_dlls(aim_human_kinematics_tests OPENCV)
    add_test(NAME aim_human_kinematics_tests COMMAND aim_human_kinematics_tests)

    # Aim 真实视频真值解析和追踪指标保持为离线纯算法测试，不加载 ORT Session。
    add_executable(aim_evaluation_tests
        tests/aim_evaluation_tests.cpp)
    target_link_libraries(aim_evaluation_tests PRIVATE aim log)
    xen_deploy_runtime_dlls(aim_evaluation_tests OPENCV)
    add_test(NAME aim_evaluation_tests COMMAND aim_evaluation_tests)

    add_executable(aim_background_motion_tests tests/aim_background_motion_tests.cpp)
    target_link_libraries(aim_background_motion_tests PRIVATE aim log)
    xen_deploy_runtime_dlls(aim_background_motion_tests OPENCV)
    add_test(NAME aim_background_motion_tests COMMAND aim_background_motion_tests)

    add_executable(aim_prediction_width_tests tests/aim_prediction_width_tests.cpp)
    target_link_libraries(aim_prediction_width_tests PRIVATE aim log)
    xen_deploy_runtime_dlls(aim_prediction_width_tests OPENCV)
    add_test(NAME aim_prediction_width_tests COMMAND aim_prediction_width_tests)

    add_executable(aim_delay_origin_tests tests/aim_delay_origin_tests.cpp)
    target_link_libraries(aim_delay_origin_tests PRIVATE aim recoil log)
    xen_deploy_runtime_dlls(aim_delay_origin_tests OPENCV)
    add_test(NAME aim_delay_origin_tests COMMAND aim_delay_origin_tests)

    add_executable(aim_background_observation_time_tests
        tests/aim_background_observation_time_tests.cpp)
    target_link_libraries(aim_background_observation_time_tests PRIVATE aim log)
    xen_deploy_runtime_dlls(aim_background_observation_time_tests OPENCV)
    add_test(NAME aim_background_observation_time_tests
        COMMAND aim_background_observation_time_tests)

    add_executable(aim_observer_numeric_tests tests/aim_observer_numeric_tests.cpp)
    target_link_libraries(aim_observer_numeric_tests PRIVATE aim log)
    xen_deploy_runtime_dlls(aim_observer_numeric_tests OPENCV)
    add_test(NAME aim_observer_numeric_tests COMMAND aim_observer_numeric_tests)

    add_executable(aim_prediction_recovery_tests tests/aim_prediction_recovery_tests.cpp)
    target_link_libraries(aim_prediction_recovery_tests PRIVATE aim log nlohmann_json::nlohmann_json)
    target_compile_definitions(aim_prediction_recovery_tests PRIVATE
        XEN_AIM_PREDICTION_RECOVERY_FIXTURE="${PROJECT_SOURCE_DIR}/tests/fixtures/aim_combo_prediction_recovery.json")
    xen_deploy_runtime_dlls(aim_prediction_recovery_tests OPENCV)
    add_test(NAME aim_prediction_recovery_tests COMMAND aim_prediction_recovery_tests)

    add_executable(aim_prediction_source_loss_tests tests/aim_prediction_source_loss_tests.cpp)
    target_link_libraries(aim_prediction_source_loss_tests PRIVATE aim log nlohmann_json::nlohmann_json)
    target_compile_definitions(aim_prediction_source_loss_tests PRIVATE
        XEN_AIM_PREDICTION_SOURCE_LOSS_FIXTURE="${PROJECT_SOURCE_DIR}/tests/fixtures/aim_prediction_source_loss.json"
        XEN_AIM_PREDICTION_INDEPENDENT_FIXTURE="${PROJECT_SOURCE_DIR}/tests/fixtures/aim_prediction_independent.json")
    xen_deploy_runtime_dlls(aim_prediction_source_loss_tests OPENCV)
    add_test(NAME aim_prediction_source_loss_tests COMMAND aim_prediction_source_loss_tests)

    add_executable(aim_combo_dynamics_tests tests/aim_combo_dynamics_tests.cpp)
    target_link_libraries(aim_combo_dynamics_tests PRIVATE aim log)
    xen_deploy_runtime_dlls(aim_combo_dynamics_tests OPENCV)
    add_test(NAME aim_combo_dynamics_tests COMMAND aim_combo_dynamics_tests)
    add_test(NAME aim_long_delay_tests COMMAND aim_combo_dynamics_tests --long-delay)

    add_executable(aim_prediction_soft_allocation_tests tests/aim_prediction_soft_allocation_tests.cpp)
    target_link_libraries(aim_prediction_soft_allocation_tests PRIVATE aim log)
    xen_deploy_runtime_dlls(aim_prediction_soft_allocation_tests OPENCV)
    add_test(NAME aim_prediction_soft_allocation_tests COMMAND aim_prediction_soft_allocation_tests)

    add_executable(aim_prediction_gap_continuity_tests tests/aim_prediction_gap_continuity_tests.cpp)
    target_link_libraries(aim_prediction_gap_continuity_tests PRIVATE aim log)
    xen_deploy_runtime_dlls(aim_prediction_gap_continuity_tests OPENCV)
    add_test(NAME aim_prediction_gap_continuity_tests COMMAND aim_prediction_gap_continuity_tests)

    add_executable(aim_x_filter_reset_tests tests/aim_x_filter_reset_tests.cpp)
    target_link_libraries(aim_x_filter_reset_tests PRIVATE aim log)
    xen_deploy_runtime_dlls(aim_x_filter_reset_tests OPENCV)
    add_test(NAME aim_x_filter_reset_tests COMMAND aim_x_filter_reset_tests)

    add_executable(aim_integral_motion_support_tests
        tests/aim_integral_motion_support_tests.cpp)
    target_link_libraries(aim_integral_motion_support_tests PRIVATE aim log)
    xen_deploy_runtime_dlls(aim_integral_motion_support_tests OPENCV)
    add_test(NAME aim_integral_motion_support_tests
        COMMAND aim_integral_motion_support_tests)

    add_executable(aim_motion_inventory_tests tests/aim_motion_inventory_tests.cpp)
    target_link_libraries(aim_motion_inventory_tests PRIVATE aim log)
    xen_deploy_runtime_dlls(aim_motion_inventory_tests OPENCV)
    add_test(NAME aim_motion_inventory_tests COMMAND aim_motion_inventory_tests)
    add_executable(aim_opening_maintenance_tests tests/aim_opening_maintenance_tests.cpp)
    target_link_libraries(aim_opening_maintenance_tests PRIVATE aim log)
    xen_deploy_runtime_dlls(aim_opening_maintenance_tests OPENCV)
    add_test(NAME aim_opening_maintenance_tests COMMAND aim_opening_maintenance_tests)
    add_executable(aim_cross_side_maintenance_tests tests/aim_cross_side_maintenance_tests.cpp)
    target_link_libraries(aim_cross_side_maintenance_tests PRIVATE aim log)
    xen_deploy_runtime_dlls(aim_cross_side_maintenance_tests OPENCV)
    add_test(NAME aim_cross_side_maintenance_tests COMMAND aim_cross_side_maintenance_tests)
    add_executable(aim_unified_maintenance_tests tests/aim_unified_maintenance_tests.cpp)
    target_link_libraries(aim_unified_maintenance_tests PRIVATE aim log)
    xen_deploy_runtime_dlls(aim_unified_maintenance_tests OPENCV)
    add_test(NAME aim_unified_maintenance_tests COMMAND aim_unified_maintenance_tests)
    add_executable(aim_observed_feedback_tests tests/aim_observed_feedback_tests.cpp)
    target_link_libraries(aim_observed_feedback_tests PRIVATE aim log)
    xen_deploy_runtime_dlls(aim_observed_feedback_tests OPENCV)
    add_test(NAME aim_observed_feedback_tests COMMAND aim_observed_feedback_tests)
    add_executable(aim_world_observation_gap_tests tests/aim_world_observation_gap_tests.cpp)
    target_link_libraries(aim_world_observation_gap_tests PRIVATE aim log)
    xen_deploy_runtime_dlls(aim_world_observation_gap_tests OPENCV)
    add_test(NAME aim_world_observation_gap_tests COMMAND aim_world_observation_gap_tests)

    add_executable(aim_background_camera_translation_tests
        tests/aim_background_camera_translation_tests.cpp)
    target_link_libraries(aim_background_camera_translation_tests PRIVATE aim log)
    xen_deploy_runtime_dlls(aim_background_camera_translation_tests OPENCV)
    add_test(NAME aim_background_camera_translation_tests
        COMMAND aim_background_camera_translation_tests)

    add_executable(aim_feature_combinations_tests tests/aim_feature_combinations_tests.cpp)
    target_link_libraries(aim_feature_combinations_tests PRIVATE aim log)
    xen_deploy_runtime_dlls(aim_feature_combinations_tests OPENCV)
    add_test(NAME aim_feature_combinations_tests COMMAND aim_feature_combinations_tests)

    add_executable(runtime_camera_motion_tests
        tests/runtime_camera_motion_tests.cpp
        Xen/runtime/camera_motion.cpp)
    target_include_directories(runtime_camera_motion_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/Xen ${OpenCV_INCLUDE_DIRS})
    target_link_libraries(runtime_camera_motion_tests PRIVATE aim ${OpenCV_LIBS})
    xen_deploy_runtime_dlls(runtime_camera_motion_tests OPENCV)
    add_test(NAME runtime_camera_motion_tests COMMAND runtime_camera_motion_tests)

    add_executable(runtime_cpu_plant_tests tests/runtime_cpu_plant_tests.cpp)
    target_link_libraries(runtime_cpu_plant_tests PRIVATE runtime ws2_32)
    xen_deploy_runtime_dlls(runtime_cpu_plant_tests OPENCV ORT NDI)
    add_test(NAME runtime_cpu_plant_tests COMMAND runtime_cpu_plant_tests
        "${PROJECT_SOURCE_DIR}/tests/fixtures/runtime_cpu_plant.onnx")
    set_tests_properties(runtime_cpu_plant_tests PROPERTIES TIMEOUT 30)

    add_executable(runtime_aim_frame_tests
        tests/runtime_aim_frame_tests.cpp Xen/runtime/camera_motion.cpp Xen/runtime/runtime_queue.cpp)
    target_include_directories(runtime_aim_frame_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/Xen ${OpenCV_INCLUDE_DIRS})
    target_link_libraries(runtime_aim_frame_tests PRIVATE aim weapon auto_stop_worker trigger recoil ${OpenCV_LIBS})
    xen_deploy_runtime_dlls(runtime_aim_frame_tests OPENCV)
    add_test(NAME runtime_aim_frame_tests COMMAND runtime_aim_frame_tests)

    add_executable(aim_image_prediction_tests
        tests/aim_image_prediction_tests.cpp Xen/runtime/camera_motion.cpp Xen/runtime/runtime_queue.cpp)
    target_include_directories(aim_image_prediction_tests PRIVATE ${PROJECT_SOURCE_DIR}/Xen ${OpenCV_INCLUDE_DIRS})
    target_link_libraries(aim_image_prediction_tests PRIVATE aim weapon auto_stop_worker ${OpenCV_LIBS})
    xen_deploy_runtime_dlls(aim_image_prediction_tests OPENCV)
    add_test(NAME aim_image_prediction_tests COMMAND aim_image_prediction_tests)

    add_executable(aim_pixel_feedback_tests
        tests/aim_pixel_feedback_tests.cpp Xen/runtime/camera_motion.cpp Xen/runtime/runtime_queue.cpp)
    target_include_directories(aim_pixel_feedback_tests PRIVATE ${PROJECT_SOURCE_DIR}/Xen ${OpenCV_INCLUDE_DIRS})
    target_link_libraries(aim_pixel_feedback_tests PRIVATE aim weapon auto_stop_worker ${OpenCV_LIBS})
    xen_deploy_runtime_dlls(aim_pixel_feedback_tests OPENCV)
    add_test(NAME aim_pixel_feedback_tests COMMAND aim_pixel_feedback_tests)
    set_tests_properties(aim_pixel_feedback_tests PROPERTIES TIMEOUT 30)
    add_test(NAME aim_pixel_feedback_sensitivity_tests COMMAND aim_pixel_feedback_tests --sensitivity)
    set_tests_properties(aim_pixel_feedback_sensitivity_tests PROPERTIES TIMEOUT 30)

    add_executable(mouse_tests
        tests/mouse_tests.cpp)
    target_link_libraries(mouse_tests PRIVATE mouse log ws2_32)
    add_test(NAME mouse_tests COMMAND mouse_tests)

    add_executable(trigger_tests tests/trigger_tests.cpp)
    target_link_libraries(trigger_tests PRIVATE trigger)
    add_test(NAME trigger_tests COMMAND trigger_tests)
    add_executable(trigger_worker_tests tests/trigger_worker_tests.cpp)
    target_link_libraries(trigger_worker_tests PRIVATE trigger_worker)
    add_test(NAME trigger_worker_tests COMMAND trigger_worker_tests)
    add_executable(trigger_observation_clock_tests tests/trigger_observation_clock_tests.cpp)
    target_link_libraries(trigger_observation_clock_tests PRIVATE trigger auto_stop_worker mouse log Threads::Threads)
    target_compile_definitions(trigger_observation_clock_tests PRIVATE
        XEN_TRIGGER_WORKER_SOURCE="${PROJECT_SOURCE_DIR}/Xen/trigger/trigger_worker.cpp")
    add_test(NAME trigger_observation_clock_tests COMMAND trigger_observation_clock_tests)
    set_tests_properties(trigger_observation_clock_tests PROPERTIES TIMEOUT 15)
    add_executable(imgui_hotfix_tests tests/imgui_hotfix_tests.cpp)
    target_link_libraries(imgui_hotfix_tests PRIVATE imgui)
    add_test(NAME imgui_hotfix_tests COMMAND imgui_hotfix_tests)
    add_executable(log_panel_tests tests/log_panel_tests.cpp)
    target_include_directories(log_panel_tests PRIVATE ${PROJECT_SOURCE_DIR}/Xen)
    target_link_libraries(log_panel_tests PRIVATE imgui)
    add_test(NAME log_panel_tests COMMAND log_panel_tests)
    add_executable(kmbox_button_tests tests/kmbox_button_tests.cpp)
    target_link_libraries(kmbox_button_tests PRIVATE mouse ws2_32)
    add_test(NAME kmbox_button_tests COMMAND kmbox_button_tests)
    add_test(NAME kmbox_delayed_close_observer_tests COMMAND kmbox_button_tests --delayed-close-observer)
    add_test(NAME kmbox_duplicate_close_observer_tests COMMAND kmbox_button_tests --duplicate-close-observer)
    add_executable(auto_stop_tests tests/auto_stop_tests.cpp)
    target_link_libraries(auto_stop_tests PRIVATE auto_stop)
    add_test(NAME auto_stop_tests COMMAND auto_stop_tests)

    add_executable(hud_stop_tests tests/hud_stop_tests.cpp)
    target_link_libraries(hud_stop_tests PRIVATE hud_stop)
    add_test(NAME hud_stop_tests COMMAND hud_stop_tests)
    add_test(NAME hud_stop_worker_tests COMMAND auto_stop_worker_tests --hud-reference)
    add_test(NAME hud_weapon_stop_integration_tests COMMAND weapon_stop_integration_tests --hud-reference)
    add_test(NAME hud_aim_random_integration_tests COMMAND weapon_stop_integration_tests --aim-random)
    add_test(NAME live_game_data_root_tests COMMAND "${XEN_PYTHON_EXECUTABLE}"
        "${PROJECT_SOURCE_DIR}/tests/live_game_data_root_tests.py")
    add_test(NAME hud_stop_acceptance_tests COMMAND "${XEN_PYTHON_EXECUTABLE}"
        "${PROJECT_SOURCE_DIR}/tests/hud_stop_acceptance_tests.py")
    add_executable(auto_stop_worker_tests tests/auto_stop_worker_tests.cpp)
    target_link_libraries(auto_stop_worker_tests PRIVATE auto_stop_worker movement)
    add_test(NAME auto_stop_worker_tests COMMAND auto_stop_worker_tests)

    add_executable(auto_stop_probe_tests tests/auto_stop_probe_tests.cpp)
    target_include_directories(auto_stop_probe_tests PRIVATE ${PROJECT_SOURCE_DIR}/Xen)
    target_link_libraries(auto_stop_probe_tests PRIVATE mouse nlohmann_json::nlohmann_json)
    add_test(NAME auto_stop_probe_tests COMMAND auto_stop_probe_tests)
    add_executable(auto_stop_counterpulse_tests tests/auto_stop_counterpulse_tests.cpp)
    target_include_directories(auto_stop_counterpulse_tests PRIVATE ${PROJECT_SOURCE_DIR}/Xen)
    target_link_libraries(auto_stop_counterpulse_tests PRIVATE mouse nlohmann_json::nlohmann_json)
    add_test(NAME auto_stop_counterpulse_tests COMMAND auto_stop_counterpulse_tests)
    add_executable(auto_stop_sampling_analysis_tests tests/auto_stop_sampling_analysis_tests.cpp)
    target_include_directories(auto_stop_sampling_analysis_tests PRIVATE ${PROJECT_SOURCE_DIR}/Xen)
    target_link_libraries(auto_stop_sampling_analysis_tests PRIVATE mouse nlohmann_json::nlohmann_json)
    add_test(NAME auto_stop_sampling_analysis_tests COMMAND auto_stop_sampling_analysis_tests)
    add_executable(auto_stop_manual_sampling_tests tests/auto_stop_manual_sampling_tests.cpp)
    target_include_directories(auto_stop_manual_sampling_tests PRIVATE ${PROJECT_SOURCE_DIR}/Xen)
    target_link_libraries(auto_stop_manual_sampling_tests PRIVATE mouse nlohmann_json::nlohmann_json)
    add_test(NAME auto_stop_manual_sampling_tests COMMAND auto_stop_manual_sampling_tests)
    add_executable(auto_stop_manual_monitor_tests tests/auto_stop_manual_monitor_tests.cpp)
    target_include_directories(auto_stop_manual_monitor_tests PRIVATE ${PROJECT_SOURCE_DIR}/Xen)
    target_link_libraries(auto_stop_manual_monitor_tests PRIVATE input_training mouse nlohmann_json::nlohmann_json ws2_32)
    add_test(NAME auto_stop_manual_monitor_tests COMMAND auto_stop_manual_monitor_tests)
    add_executable(auto_stop_manual_finalize_tests tests/auto_stop_manual_finalize_tests.cpp)
    target_include_directories(auto_stop_manual_finalize_tests PRIVATE ${PROJECT_SOURCE_DIR}/Xen)
    target_link_libraries(auto_stop_manual_finalize_tests PRIVATE input_training mouse nlohmann_json::nlohmann_json)
    add_test(NAME auto_stop_manual_finalize_tests COMMAND auto_stop_manual_finalize_tests)
    add_executable(auto_stop_manual_labels_tests tests/auto_stop_manual_labels_tests.cpp)
    target_include_directories(auto_stop_manual_labels_tests PRIVATE ${PROJECT_SOURCE_DIR}/Xen)
    target_link_libraries(auto_stop_manual_labels_tests PRIVATE mouse nlohmann_json::nlohmann_json)
    add_test(NAME auto_stop_manual_labels_tests COMMAND auto_stop_manual_labels_tests)
    add_executable(auto_stop_hud_feedback_tests tests/auto_stop_hud_feedback_tests.cpp)
    target_include_directories(auto_stop_hud_feedback_tests PRIVATE ${PROJECT_SOURCE_DIR}/Xen)
    target_link_libraries(auto_stop_hud_feedback_tests PRIVATE mouse nlohmann_json::nlohmann_json)
    add_test(NAME auto_stop_hud_feedback_tests COMMAND auto_stop_hud_feedback_tests)
    add_executable(auto_stop_manual_intervals_tests tests/auto_stop_manual_intervals_tests.cpp)
    target_include_directories(auto_stop_manual_intervals_tests PRIVATE ${PROJECT_SOURCE_DIR}/Xen)
    target_link_libraries(auto_stop_manual_intervals_tests PRIVATE mouse nlohmann_json::nlohmann_json)
    add_test(NAME auto_stop_manual_intervals_tests COMMAND auto_stop_manual_intervals_tests)
    add_executable(auto_stop_default_baseline_tests tests/auto_stop_default_baseline_tests.cpp)
    target_include_directories(auto_stop_default_baseline_tests PRIVATE ${PROJECT_SOURCE_DIR}/Xen)
    target_link_libraries(auto_stop_default_baseline_tests PRIVATE input_training mouse nlohmann_json::nlohmann_json)
    add_test(NAME auto_stop_default_baseline_tests COMMAND auto_stop_default_baseline_tests)
    add_executable(auto_stop_manual_plan_tests tests/auto_stop_manual_plan_tests.cpp)
    target_include_directories(auto_stop_manual_plan_tests PRIVATE ${PROJECT_SOURCE_DIR}/Xen)
    target_link_libraries(auto_stop_manual_plan_tests PRIVATE input_training mouse nlohmann_json::nlohmann_json)
    add_test(NAME auto_stop_manual_plan_tests COMMAND auto_stop_manual_plan_tests)
    add_test(NAME auto_stop_manual_cli_tests COMMAND "${XEN_PYTHON_EXECUTABLE}"
        "${PROJECT_SOURCE_DIR}/tests/auto_stop_manual_cli_tests.py" --executable "$<TARGET_FILE:auto_stop_counterpulse>")
    add_executable(auto_stop_counterpulse_hud_tests tests/auto_stop_counterpulse_hud_tests.cpp
        Xen/auto_stop_probe/counterpulse_hud.cpp)
    target_include_directories(auto_stop_counterpulse_hud_tests PRIVATE ${PROJECT_SOURCE_DIR}/Xen)
    target_link_libraries(auto_stop_counterpulse_hud_tests PRIVATE mouse nlohmann_json::nlohmann_json user32 gdi32)
    add_test(NAME auto_stop_counterpulse_hud_tests COMMAND auto_stop_counterpulse_hud_tests)
    add_executable(auto_stop_training_evaluation_tests tests/auto_stop_training_evaluation_tests.cpp)
    target_include_directories(auto_stop_training_evaluation_tests PRIVATE ${PROJECT_SOURCE_DIR}/Xen)
    target_link_libraries(auto_stop_training_evaluation_tests PRIVATE input_training mouse nlohmann_json::nlohmann_json)
    add_test(NAME auto_stop_training_evaluation_tests COMMAND auto_stop_training_evaluation_tests)
    add_executable(auto_stop_readiness_tests tests/auto_stop_readiness_tests.cpp)
    target_include_directories(auto_stop_readiness_tests PRIVATE ${PROJECT_SOURCE_DIR}/Xen)
    target_link_libraries(auto_stop_readiness_tests PRIVATE mouse nlohmann_json::nlohmann_json)
    add_test(NAME auto_stop_readiness_tests COMMAND auto_stop_readiness_tests)
    add_executable(auto_stop_preroll_tests tests/auto_stop_preroll_tests.cpp)
    target_include_directories(auto_stop_preroll_tests PRIVATE ${PROJECT_SOURCE_DIR}/Xen)
    add_test(NAME auto_stop_preroll_tests COMMAND auto_stop_preroll_tests)
    add_test(NAME auto_stop_counterpulse_cli_tests COMMAND "${XEN_PYTHON_EXECUTABLE}"
        "${PROJECT_SOURCE_DIR}/tests/auto_stop_counterpulse_cli_tests.py" --executable "$<TARGET_FILE:auto_stop_counterpulse>"
        --powershell-executable "${XEN_POWERSHELL7_EXECUTABLE}"
        --windows-powershell-executable "${XEN_WINDOWS_POWERSHELL}")
    add_test(NAME auto_stop_impacts_tests COMMAND "${XEN_PYTHON_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/auto_stop_impacts_tests.py")
    add_test(NAME auto_stop_hud_analysis_tests
        COMMAND "${XEN_PYTHON_EXECUTABLE}"
            "${PROJECT_SOURCE_DIR}/tests/auto_stop_hud_analysis_tests.py")

    add_executable(kmbox_keyboard_tests tests/kmbox_keyboard_tests.cpp)
    target_link_libraries(kmbox_keyboard_tests PRIVATE mouse ws2_32)
    add_test(NAME kmbox_keyboard_tests COMMAND kmbox_keyboard_tests)
    # 硬件联合探针（不加入 CTest）：需辅机真实 KMBOX、显式确认令牌。
    add_executable(kmbox_shadow_probe tests/kmbox_shadow_probe.cpp)
    target_link_libraries(kmbox_shadow_probe PRIVATE auto_stop_worker trigger_worker mouse ws2_32)

    # 子进程仅调用公开 lease，不创建后端；分别设置 TMP/TEMP 验证生产独占。
    add_executable(mouse_output_owner_lease_tests
        tests/mouse_output_owner_lease_tests.cpp)
    target_link_libraries(mouse_output_owner_lease_tests PRIVATE mouse)
    add_test(NAME mouse_output_owner_lease_tests
        COMMAND "${CMAKE_COMMAND}" -E env --unset=PSModulePath --
            "${XEN_POWERSHELL7_EXECUTABLE}"
            -NoProfile -ExecutionPolicy Bypass
            -File "${PROJECT_SOURCE_DIR}/tests/mouse_output_owner_lease_tests.ps1"
            -LeaseExecutable "$<TARGET_FILE:mouse_output_owner_lease_tests>"
            -TestRoot "${CMAKE_BINARY_DIR}/mouse-output-owner-lease-tests")

    add_executable(mouse_benchmark_tests
        tests/mouse_benchmark_tests.cpp)
    target_link_libraries(mouse_benchmark_tests PRIVATE
        mouse_benchmark ws2_32)
    add_test(NAME mouse_benchmark_tests COMMAND mouse_benchmark_tests)

    add_executable(debug_runner_tests tests/debug_runner_tests.cpp)
    target_link_libraries(debug_runner_tests PRIVATE debug_runner)
    add_test(NAME debug_runner_tests COMMAND debug_runner_tests)
    xen_deploy_runtime_dlls(debug_runner_tests OPENCV NDI)
    add_executable(debug_session_tests tests/debug_session_tests.cpp)
    add_executable(debug_cleanup_result_tests tests/debug_cleanup_result_tests.cpp)
    target_link_libraries(debug_cleanup_result_tests PRIVATE debug_session ws2_32)
    xen_deploy_runtime_dlls(debug_cleanup_result_tests OPENCV ORT NDI)
    add_test(NAME debug_cleanup_result_tests COMMAND debug_cleanup_result_tests "${CMAKE_BINARY_DIR}/debug-cleanup-fixtures")
    set_tests_properties(debug_cleanup_result_tests PROPERTIES TIMEOUT 30)
    target_link_libraries(debug_session_tests PRIVATE debug_session)
    add_test(NAME debug_session_tests COMMAND debug_session_tests)
    xen_deploy_runtime_dlls(debug_session_tests OPENCV ORT NDI)
    set_tests_properties(debug_session_tests PROPERTIES TIMEOUT 30)
    add_executable(debug_panel_tests tests/debug_panel_tests.cpp Xen/overlay/debug_panel.cpp)
    target_link_libraries(debug_panel_tests PRIVATE debug_session imgui)
    add_test(NAME debug_panel_tests COMMAND debug_panel_tests)
    xen_deploy_runtime_dlls(debug_panel_tests OPENCV ORT NDI)
    add_executable(recoil_editor_job_tests tests/recoil_editor_job_tests.cpp)
    target_include_directories(recoil_editor_job_tests PRIVATE ${PROJECT_SOURCE_DIR}/Xen)
    add_test(NAME recoil_editor_job_tests COMMAND recoil_editor_job_tests)
    set_tests_properties(recoil_editor_job_tests PROPERTIES TIMEOUT 10)

    add_executable(input_training_tests tests/input_training_tests.cpp)
    target_link_libraries(input_training_tests PRIVATE input_training)
    add_test(NAME input_training_tests COMMAND input_training_tests)
    add_executable(input_training_start_failure_tests tests/input_training_start_failure_tests.cpp)
    target_link_libraries(input_training_start_failure_tests PRIVATE input_training)
    add_test(NAME input_training_start_failure_tests COMMAND input_training_start_failure_tests)
    add_executable(input_training_commit_tests tests/input_training_commit_tests.cpp)
    target_link_libraries(input_training_commit_tests PRIVATE input_training)
    add_test(NAME input_training_commit_tests COMMAND input_training_commit_tests)

    add_executable(test_mouse_input_reports tests/test_mouse_input_reports.cpp)
    target_include_directories(test_mouse_input_reports PRIVATE ${PROJECT_SOURCE_DIR}/Xen)
    add_test(NAME mouse_input_report_tests COMMAND test_mouse_input_reports)

    add_executable(movement_tests tests/movement_tests.cpp)
    add_executable(movement_trace_tests tests/movement_trace_tests.cpp)
    target_include_directories(movement_trace_tests PRIVATE ${PROJECT_SOURCE_DIR}/Xen)
    add_test(NAME movement_trace_tests COMMAND movement_trace_tests)
    add_executable(movement_recording_tests tests/movement_recording_tests.cpp)
    target_link_libraries(movement_recording_tests PRIVATE movement)
    add_test(NAME movement_recording_tests COMMAND movement_recording_tests)
    xen_deploy_runtime_dlls(movement_recording_tests)
    add_executable(movement_timeline_tests tests/movement_timeline_tests.cpp)
    add_executable(grenade_posture_tests tests/grenade_posture_tests.cpp)
    target_include_directories(grenade_posture_tests PRIVATE ${PROJECT_SOURCE_DIR}/Xen)
    add_test(NAME grenade_posture_tests COMMAND grenade_posture_tests)
    add_executable(grenade_session_crouch_tests tests/grenade_session_crouch_tests.cpp)
    target_link_libraries(grenade_session_crouch_tests PRIVATE debug_session runtime ws2_32 bcrypt)
    add_test(NAME grenade_session_crouch_tests COMMAND grenade_session_crouch_tests
        "${CMAKE_BINARY_DIR}/_test_scratch/grenade-crouch-session-fixtures"
        "${PROJECT_SOURCE_DIR}/tests/fixtures/runtime_cpu_plant.onnx")
    set_tests_properties(grenade_session_crouch_tests PROPERTIES TIMEOUT 45)
    xen_deploy_runtime_dlls(grenade_session_crouch_tests OPENCV ORT NDI)
    add_executable(movement_library_tests tests/movement_library_tests.cpp Xen/debug_session/movement_library_internal.cpp)
    target_link_libraries(movement_library_tests PRIVATE movement)
    add_test(NAME movement_library_tests COMMAND movement_library_tests "${CMAKE_BINARY_DIR}/_test_scratch/movement-library-fixtures")
    xen_deploy_runtime_dlls(movement_library_tests)
    add_executable(movement_session_tests tests/movement_session_tests.cpp)
    add_executable(grenade_alignment_tests tests/grenade_alignment_tests.cpp)
    target_link_libraries(grenade_alignment_tests PRIVATE grenade_alignment)
    add_test(NAME grenade_alignment_tests COMMAND grenade_alignment_tests "${CMAKE_BINARY_DIR}/_test_scratch/grenade-alignment-fixtures")
    xen_deploy_runtime_dlls(grenade_alignment_tests OPENCV NDI)
    set_tests_properties(grenade_alignment_tests PROPERTIES TIMEOUT 30)
    add_executable(radar_tests tests/radar_tests.cpp)
    target_link_libraries(radar_tests PRIVATE radar)
    add_test(NAME radar_tests COMMAND radar_tests "${PROJECT_SOURCE_DIR}")
    xen_deploy_runtime_dlls(radar_tests OPENCV)
    set_tests_properties(radar_tests PROPERTIES TIMEOUT 60)
    add_executable(movement_radar_assist_tests tests/movement_radar_assist_tests.cpp)
    target_link_libraries(movement_radar_assist_tests PRIVATE movement_radar_assist)
    add_test(NAME movement_radar_assist_tests COMMAND movement_radar_assist_tests)
    xen_deploy_runtime_dlls(movement_radar_assist_tests OPENCV)
    set_tests_properties(movement_radar_assist_tests PROPERTIES TIMEOUT 60)
    add_test(NAME import_radar_library_tests COMMAND "${XEN_PYTHON_EXECUTABLE}" -B -X utf8
        "${PROJECT_SOURCE_DIR}/tests/import_radar_library_tests.py")
    set_tests_properties(import_radar_library_tests PROPERTIES TIMEOUT 60)
    add_test(NAME import_spawn_table_tests COMMAND "${XEN_PYTHON_EXECUTABLE}" -B -X utf8
        "${PROJECT_SOURCE_DIR}/scripts/import_spawn_table.py" --self-test)
    set_tests_properties(import_spawn_table_tests PROPERTIES TIMEOUT 60)
    add_test(NAME generate_overview_calibrations_tests COMMAND "${XEN_PYTHON_EXECUTABLE}" -B -X utf8
        "${PROJECT_SOURCE_DIR}/scripts/generate_overview_calibrations.py" --self-test)
    set_tests_properties(generate_overview_calibrations_tests PROPERTIES TIMEOUT 60)
    add_test(NAME rename_plan_spawn_slots_tests COMMAND "${XEN_PYTHON_EXECUTABLE}" -B -X utf8
        "${PROJECT_SOURCE_DIR}/scripts/rename_plan_spawn_slots.py" --self-test)
    set_tests_properties(rename_plan_spawn_slots_tests PROPERTIES TIMEOUT 60)
    add_test(NAME import_plan_anchors_tests COMMAND "${XEN_PYTHON_EXECUTABLE}" -B -X utf8
        "${PROJECT_SOURCE_DIR}/scripts/import_plan_anchors.py" --self-test)
    set_tests_properties(import_plan_anchors_tests PROPERTIES TIMEOUT 60)
    add_test(NAME grenade_reference_tests COMMAND "${XEN_PYTHON_EXECUTABLE}" -X utf8 -B "${PROJECT_SOURCE_DIR}/tests/grenade_reference_tests.py")
    add_test(NAME grenade_capture_workflow_tests COMMAND "${XEN_PYTHON_EXECUTABLE}" -X utf8 -B "${PROJECT_SOURCE_DIR}/tests/grenade_capture_workflow_tests.py")
    set_tests_properties(grenade_capture_workflow_tests PROPERTIES TIMEOUT 30)
    add_executable(grenade_web_tests tests/grenade_web_tests.cpp)
    target_link_libraries(grenade_web_tests PRIVATE grenade_web debug_session nlohmann_json::nlohmann_json ws2_32 psapi)
    add_test(NAME grenade_web_tests COMMAND grenade_web_tests
        "${CMAKE_BINARY_DIR}/_test_scratch/grenade-web-fixtures")
    set_tests_properties(grenade_web_tests PROPERTIES TIMEOUT 20)
    add_test(NAME grenade_web_resource_stress_tests COMMAND grenade_web_tests --resource-stress
        "${CMAKE_BINARY_DIR}/_test_scratch/grenade-web-stress")
    set_tests_properties(grenade_web_resource_stress_tests PROPERTIES TIMEOUT 90)
    xen_deploy_runtime_dlls(grenade_web_tests OPENCV ORT NDI)
    target_link_libraries(movement_session_tests PRIVATE debug_session movement ws2_32)
    add_test(NAME movement_session_tests COMMAND movement_session_tests "${CMAKE_BINARY_DIR}/movement-session-fixtures")
    set_tests_properties(movement_session_tests PROPERTIES TIMEOUT 30)
    xen_deploy_runtime_dlls(movement_session_tests OPENCV ORT NDI)
    target_link_libraries(movement_timeline_tests PRIVATE movement)
    add_test(NAME movement_timeline_tests COMMAND movement_timeline_tests)
    xen_deploy_runtime_dlls(movement_timeline_tests)
    add_executable(movement_panel_tests tests/movement_panel_tests.cpp Xen/overlay/movement_panel.cpp)
    target_link_libraries(movement_panel_tests PRIVATE debug_session imgui movement)
    add_test(NAME movement_panel_tests COMMAND movement_panel_tests)
    xen_deploy_runtime_dlls(movement_panel_tests OPENCV ORT NDI)
    target_link_libraries(movement_tests PRIVATE movement)
    add_test(NAME movement_tests COMMAND movement_tests)
    add_test(NAME movement_pending_cancel_observer_tests COMMAND movement_tests --diagnostic-cancel pending)
    add_test(NAME movement_held_cancel_observer_tests COMMAND movement_tests --diagnostic-cancel held)
    add_test(NAME movement_cleanup_observer_tests COMMAND movement_tests --diagnostic-cancel cleanup)
    add_test(NAME movement_cleanup_unknown_observer_tests COMMAND movement_tests --diagnostic-cancel cleanup-unknown)
    xen_deploy_runtime_dlls(movement_tests)

    add_executable(input_training_panel_tests tests/input_training_panel_tests.cpp
        Xen/overlay/input_training_panel.cpp)
    target_link_libraries(input_training_panel_tests PRIVATE input_training imgui runtime)
    add_test(NAME input_training_panel_tests COMMAND input_training_panel_tests)

    add_executable(runtime_input_training_tests tests/runtime_input_training_tests.cpp)
    target_link_libraries(runtime_input_training_tests PRIVATE runtime)
    xen_deploy_runtime_dlls(runtime_input_training_tests OPENCV ORT NDI)
    add_test(NAME runtime_input_training_tests COMMAND runtime_input_training_tests)

    add_executable(runtime_gsi_snapshot_tests tests/runtime_gsi_snapshot_tests.cpp)
    target_link_libraries(runtime_gsi_snapshot_tests PRIVATE runtime ws2_32)
    xen_deploy_runtime_dlls(runtime_gsi_snapshot_tests OPENCV ORT NDI)
    add_test(NAME runtime_gsi_snapshot_tests COMMAND runtime_gsi_snapshot_tests)

    add_executable(runtime_tests
        tests/runtime_tests.cpp
        Xen/runtime/runtime_queue.cpp)
    target_include_directories(runtime_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/Xen
        ${OpenCV_INCLUDE_DIRS})
    target_link_libraries(runtime_tests PRIVATE aim weapon ${OpenCV_LIBS} Threads::Threads)
    xen_deploy_runtime_dlls(runtime_tests OPENCV)
    add_test(NAME runtime_tests COMMAND runtime_tests)

    # 输入健康专项串联公开 KeyboardListener 与 Runtime intent；不启动
    # Capture、Detector 或真实鼠标后端，也不触发任何物理输出。
    add_executable(input_safety_tests
        tests/input_safety_tests.cpp)
    target_link_libraries(input_safety_tests PRIVATE app_input)
    xen_deploy_runtime_dlls(input_safety_tests OPENCV ORT NDI)
    add_test(NAME input_safety_tests COMMAND input_safety_tests)

    add_executable(data_collection_tests tests/data_collection_tests.cpp)
    target_link_libraries(data_collection_tests PRIVATE data_collection nlohmann_json::nlohmann_json)
    xen_deploy_runtime_dlls(data_collection_tests OPENCV)
    add_test(NAME data_collection_tests COMMAND data_collection_tests)

    add_executable(model_workspace_tests tests/model_workspace_tests.cpp)
    target_link_libraries(model_workspace_tests PRIVATE model_workspace nlohmann_json::nlohmann_json)
    xen_deploy_runtime_dlls(model_workspace_tests OPENCV)
    add_test(NAME model_workspace_tests COMMAND model_workspace_tests
        "${XEN_PYTHON_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/model_workspace_worker_fixture.py")
    # Explicit-only host: the default suite does not require the training environment.
    add_executable(model_workspace_cpu_integration tests/model_workspace_cpu_integration.cpp)
    target_link_libraries(model_workspace_cpu_integration PRIVATE model_workspace nlohmann_json::nlohmann_json)
    xen_deploy_runtime_dlls(model_workspace_cpu_integration OPENCV)
    add_executable(model_workspace_status_tests tests/model_workspace_status_tests.cpp)
    target_link_libraries(model_workspace_status_tests PRIVATE model_workspace)
    xen_deploy_runtime_dlls(model_workspace_status_tests OPENCV)
    add_test(NAME model_workspace_status_tests COMMAND model_workspace_status_tests
        "${XEN_PYTHON_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/model_workspace_status_fixture.py")
    add_test(NAME publication_script_tests
        COMMAND "${XEN_POWERSHELL7_EXECUTABLE}" -NoProfile -ExecutionPolicy Bypass
        -File "${PROJECT_SOURCE_DIR}/tests/publication_script_tests.ps1")
    add_test(NAME annotation_roi_tests
        COMMAND "${XEN_PYTHON_EXECUTABLE}" -B -X utf8
        "${PROJECT_SOURCE_DIR}/tests/annotation_roi_tests.py"
        --powershell-executable "${XEN_POWERSHELL7_EXECUTABLE}")
    add_test(NAME model_reference_compare_tests
        COMMAND "${XEN_PYTHON_EXECUTABLE}" -B -X utf8
        "${PROJECT_SOURCE_DIR}/tests/model_reference_compare_tests.py")
    add_test(NAME model_data_pipeline_tests
        COMMAND "${XEN_PYTHON_EXECUTABLE}" -B -X utf8
        "${PROJECT_SOURCE_DIR}/tests/model_data_pipeline_tests.py")
    add_test(NAME dataset_snapshot_tests
        COMMAND "${XEN_PYTHON_EXECUTABLE}" -B -X utf8
        "${PROJECT_SOURCE_DIR}/tests/dataset_snapshot_tests.py"
        --output-root "${CMAKE_BINARY_DIR}/dataset-snapshot-fixtures")
    add_test(NAME model_data_review_tests
        COMMAND "${XEN_PYTHON_EXECUTABLE}" -B -X utf8
        "${PROJECT_SOURCE_DIR}/tests/model_data_review_tests.py")
    # 页面核心仅依赖 Node 内置模块；缺少 Node 不阻塞原生构建。
    find_program(XEN_NODE_EXECUTABLE NAMES node)
    if(XEN_NODE_EXECUTABLE)
        add_test(NAME model_data_review_ui_tests
            COMMAND "${XEN_NODE_EXECUTABLE}"
            "${PROJECT_SOURCE_DIR}/tests/model_data_review_ui_tests.cjs")
        set_tests_properties(model_data_review_ui_tests PROPERTIES TIMEOUT 30)
        add_test(NAME grenade_menu_tests
            COMMAND "${XEN_NODE_EXECUTABLE}"
            "${PROJECT_SOURCE_DIR}/tests/grenade_menu_tests.cjs")
        set_tests_properties(grenade_menu_tests PROPERTIES TIMEOUT 30)
        add_test(NAME auto_stop_debug_report_tests
            COMMAND "${XEN_NODE_EXECUTABLE}"
            "${PROJECT_SOURCE_DIR}/tests/auto_stop_debug_report_tests.js")
        set_tests_properties(auto_stop_debug_report_tests PROPERTIES TIMEOUT 30)
        add_test(NAME model_data_review_integration_tests
            COMMAND "${XEN_PYTHON_EXECUTABLE}" -B -X utf8
            "${PROJECT_SOURCE_DIR}/tests/model_data_review_integration_tests.py"
            --node "${XEN_NODE_EXECUTABLE}")
        set_tests_properties(model_data_review_integration_tests PROPERTIES TIMEOUT 120)
    else()
        message(STATUS "未找到 Node.js，未登记审核页核心与跨语言测试；CI 单独执行核心专项")
    endif()
    add_test(NAME model_training_environment_tests
        COMMAND "${XEN_PYTHON_EXECUTABLE}" -B -X utf8
        "${PROJECT_SOURCE_DIR}/tests/model_training_environment_tests.py")
    add_test(NAME training_version_contract_tests
        COMMAND "${XEN_PYTHON_EXECUTABLE}" -B -X utf8
        "${PROJECT_SOURCE_DIR}/tests/training_version_contract_tests.py"
        --output-root "${CMAKE_BINARY_DIR}/training-version-fixtures")
    set_tests_properties(training_version_contract_tests PROPERTIES TIMEOUT 30)
    add_test(NAME model_data_integration_tests
        COMMAND "${XEN_PYTHON_EXECUTABLE}" -B -X utf8
        "${PROJECT_SOURCE_DIR}/tests/model_data_integration_tests.py"
        "$<TARGET_FILE:data_collection_tests>"
        "${PROJECT_SOURCE_DIR}/scripts/model_data_pipeline.py")

    # 独立窗口验收host不创建Runtime或任何设备；仅显式运行时保存自身窗口。
    add_executable(model_workspace_ui_preview tests/model_workspace_ui_preview.cpp)
    target_link_libraries(model_workspace_ui_preview PRIVATE overlay imgui ${OpenCV_LIBS} log)
    xen_deploy_runtime_dlls(model_workspace_ui_preview OPENCV ORT NDI)

    # Overlay Present 系统 seam 与标量 helper 均不创建 Win32/D3D11 窗口，
    # 测试只注入 HRESULT，也不链接 ImGui。
    add_executable(overlay_imgui_lifecycle_tests tests/overlay_imgui_lifecycle_tests.cpp)
    target_include_directories(overlay_imgui_lifecycle_tests PRIVATE ${PROJECT_SOURCE_DIR}/Xen)
    target_link_libraries(overlay_imgui_lifecycle_tests PRIVATE imgui)
    add_test(NAME overlay_imgui_lifecycle_tests COMMAND overlay_imgui_lifecycle_tests)
    set_tests_properties(overlay_imgui_lifecycle_tests PROPERTIES TIMEOUT 30)

    add_executable(overlay_tests
        tests/overlay_tests.cpp)
    target_include_directories(overlay_tests PRIVATE ${PROJECT_SOURCE_DIR}/Xen)
    target_link_libraries(overlay_tests PRIVATE config)
    add_test(NAME overlay_tests COMMAND overlay_tests)

    add_executable(hotkey_device_capture_tests tests/hotkey_device_capture_tests.cpp)
    # overlay_internal.h 的状态摘要使用 Trigger 公有类型，传递其头文件依赖。
    target_link_libraries(hotkey_device_capture_tests PRIVATE keyboard trigger)
    add_test(NAME hotkey_device_capture_tests COMMAND hotkey_device_capture_tests)

    # 只初始化 Overlay；没有设备/Runtime 实例，供实际窗口布局复核。
    add_executable(auxiliary_ui_preview tests/auxiliary_ui_preview.cpp)
    target_link_libraries(auxiliary_ui_preview PRIVATE overlay)
    xen_deploy_runtime_dlls(auxiliary_ui_preview OPENCV ORT NDI)

    # 模型目录测试只验证 App 的路径、枚举和安全边界，不创建 Overlay 或 ORT Session。
    add_executable(model_catalog_tests
        tests/model_catalog_tests.cpp
        Xen/app/model_catalog.cpp)
    target_include_directories(
        model_catalog_tests PRIVATE ${PROJECT_SOURCE_DIR}/Xen)
    add_test(NAME model_catalog_tests COMMAND model_catalog_tests)

    add_executable(model_selector_tests tests/model_selector_tests.cpp)
    target_include_directories(model_selector_tests PRIVATE ${PROJECT_SOURCE_DIR}/Xen)
    target_link_libraries(model_selector_tests PRIVATE imgui)
    add_test(NAME model_selector_tests COMMAND model_selector_tests)

    add_executable(release_contract_tests
        tests/release_contract_tests.cpp)
    target_link_libraries(release_contract_tests PRIVATE app_release)
    add_test(NAME release_contract_tests COMMAND release_contract_tests)

    # Launcher 决策专项只解析隔离临时配置并选择清单 Worker；不调用
    # CreateProcessW，也不启动 GUI、Runtime 或任何物理输出。
    add_executable(launcher_decision_tests
        tests/launcher_decision_tests.cpp)
    target_link_libraries(launcher_decision_tests PRIVATE app_launcher)
    add_test(NAME launcher_decision_tests COMMAND launcher_decision_tests)

    # GUI 启动失败专项只注入 Log/Overlay 结果与错误展示 adapter；不创建
    # Win32/D3D11 窗口，也不启动 Runtime、Worker 或任何物理输出。
    add_executable(app_startup_tests
        tests/app_startup_tests.cpp)
    target_link_libraries(app_startup_tests PRIVATE app_startup)
    add_test(NAME app_startup_tests COMMAND app_startup_tests)

    # 固定 powershell.exe 仍会继承调用方的 PSModulePath。统一清除该变量，
    # 让 Windows PowerShell 5 按自身 PSHOME 重建系统模块路径；cmake -E env
    # 只改变测试子进程，不修改调用 CTest 的父环境。
    function(xen_add_windows_powershell_test test_name script_path)
        add_test(NAME ${test_name}
            COMMAND "${CMAKE_COMMAND}" -E env --unset=PSModulePath --
                "${XEN_WINDOWS_POWERSHELL}"
                -NoProfile -ExecutionPolicy Bypass
                -File "${script_path}" ${ARGN})
    endfunction()

    xen_add_windows_powershell_test(path_safety_tests
        "${PROJECT_SOURCE_DIR}/tests/path_safety_tests.ps1"
        -PathSafetyScript "${PROJECT_SOURCE_DIR}/scripts/invoke_path_safety.ps1"
        -RepositoryRoot "${PROJECT_SOURCE_DIR}")

    add_test(NAME team_filter_config_tests
        COMMAND "${XEN_POWERSHELL7_EXECUTABLE}" -NoProfile -ExecutionPolicy Bypass
            -File "${PROJECT_SOURCE_DIR}/tests/team_filter_config_tests.ps1")

    add_test(NAME gsi_realtime_config_tests
        COMMAND "${XEN_POWERSHELL7_EXECUTABLE}" -NoProfile -ExecutionPolicy Bypass
            -File "${PROJECT_SOURCE_DIR}/tests/gsi_realtime_config_tests.ps1")

    xen_add_windows_powershell_test(powershell_module_path_tests
        "${PROJECT_SOURCE_DIR}/tests/powershell_module_path_tests.ps1"
        -CMakeCommand "${CMAKE_COMMAND}"
        -CTestCommand "${CMAKE_CTEST_COMMAND}"
        -PowerShell7Executable "${XEN_POWERSHELL7_EXECUTABLE}"
        -BuildDirectory "${CMAKE_BINARY_DIR}"
        -Configuration "$<CONFIG>")
    xen_add_windows_powershell_test(benchmark_xudp_snapshot_tests
        "${PROJECT_SOURCE_DIR}/tests/benchmark_xudp_snapshot_tests.ps1"
        -GitExecutable "${GIT_EXECUTABLE}")
    xen_add_windows_powershell_test(benchmark_output_ownership_tests
        "${PROJECT_SOURCE_DIR}/tests/benchmark_output_ownership_tests.ps1")
    xen_add_windows_powershell_test(transfer_directory_ownership_tests
        "${PROJECT_SOURCE_DIR}/tests/transfer_directory_ownership_tests.ps1")
    xen_add_windows_powershell_test(receiver_run_id_tests
        "${PROJECT_SOURCE_DIR}/tests/receiver_run_id_tests.ps1")
    xen_add_windows_powershell_test(benchmark_mouse_script_tests
        "${PROJECT_SOURCE_DIR}/tests/benchmark_mouse_script_tests.ps1"
        -BuildDirectory "${CMAKE_BINARY_DIR}"
        -GitExecutable "${GIT_EXECUTABLE}")
    xen_add_windows_powershell_test(obs_capture_binding_tests
        "${PROJECT_SOURCE_DIR}/tests/obs_capture_binding_tests.ps1"
        -BindingScript "${PROJECT_SOURCE_DIR}/scripts/export_obs_capture_binding.ps1"
        -TestRoot "${CMAKE_BINARY_DIR}/obs-capture-binding-tests")
    xen_add_windows_powershell_test(sender_cli_tests
        "${PROJECT_SOURCE_DIR}/tests/sender_cli_tests.ps1"
        -Executable "$<TARGET_FILE:xen_sender>"
        -TestRoot "${CMAKE_BINARY_DIR}/sender-cli-tests")
    xen_add_windows_powershell_test(release_bundle_tests
        "${PROJECT_SOURCE_DIR}/tests/release_bundle_tests.ps1"
        -PublishScript "${PROJECT_SOURCE_DIR}/scripts/publish_release_bundle.ps1"
        -GitExecutable "${GIT_EXECUTABLE}"
        -TestRoot "${CMAKE_BINARY_DIR}/release-bundle-tests"
        -ActualReleaseDirectory "${XEN_MODEL_TOOLS_OUTPUT}"
        -ActualRepositoryRoot "${PROJECT_SOURCE_DIR}")
    xen_add_windows_powershell_test(publish_worker_update_tests
        "${PROJECT_SOURCE_DIR}/scripts/test_publish_worker_update.ps1"
        -GitExecutable "${GIT_EXECUTABLE}"
        -ManifestValidator "$<TARGET_FILE:release_contract_tests>"
        -TestRoot "${CMAKE_BINARY_DIR}/worker-update-tests")
    xen_add_windows_powershell_test(process_resource_sampling_tests
        "${PROJECT_SOURCE_DIR}/scripts/test_measure_process_resources.ps1"
        -EvidenceParent "${CMAKE_BINARY_DIR}/process-resource-sampling-tests")
    xen_add_windows_powershell_test(soak_acceptance_tests
        "${PROJECT_SOURCE_DIR}/scripts/test_soak_acceptance.ps1"
        -EvidenceParent "${CMAKE_BINARY_DIR}/soak-acceptance-tests")
    xen_add_windows_powershell_test(recoil_legacy_acceptance_tests
        "${PROJECT_SOURCE_DIR}/scripts/test_recoil_legacy_acceptance.ps1"
        -TestRoot "${CMAKE_BINARY_DIR}/recoil-legacy-acceptance-tests")
    xen_add_windows_powershell_test(aim_analysis_import_scope_tests
        "${PROJECT_SOURCE_DIR}/tests/aim_analysis_import_scope_tests.ps1"
        -ScriptsRoot "${PROJECT_SOURCE_DIR}/scripts")
    xen_add_windows_powershell_test(auxiliary_powershell_tests
        "${PROJECT_SOURCE_DIR}/scripts/test_auxiliary_powershell.ps1"
        -PowerShellExecutable "${XEN_WINDOWS_POWERSHELL}")

    add_executable(debug_tests
        tests/debug_tests.cpp)
    target_link_libraries(debug_tests PRIVATE xen_debug log)
    add_test(NAME debug_tests COMMAND debug_tests)
    add_executable(aim_diagnostic_epoch_fixture tests/aim_diagnostic_epoch_fixture.cpp)
    target_link_libraries(aim_diagnostic_epoch_fixture PRIVATE xen_debug log)
    xen_add_windows_powershell_test(aim_diagnostic_epoch_tests
        "${PROJECT_SOURCE_DIR}/tests/aim_diagnostic_epoch_tests.ps1"
        -FixtureExecutable "$<TARGET_FILE:aim_diagnostic_epoch_fixture>")
    add_executable(benchmark_report_fixture tests/benchmark_report_fixture.cpp)
    target_link_libraries(benchmark_report_fixture PRIVATE xen_debug log)
    xen_add_windows_powershell_test(benchmark_evidence_snapshot_tests
        "${PROJECT_SOURCE_DIR}/tests/benchmark_evidence_snapshot_tests.ps1"
        -FixtureExecutable "$<TARGET_FILE:benchmark_report_fixture>"
        -GitExecutable "${GIT_EXECUTABLE}")
    xen_add_windows_powershell_test(network_evidence_binding_tests
        "${PROJECT_SOURCE_DIR}/tests/benchmark_evidence_snapshot_tests.ps1"
        -FixtureExecutable "$<TARGET_FILE:benchmark_report_fixture>" -NetworkOnly
        -GitExecutable "${GIT_EXECUTABLE}")
    add_executable(session_archive_tests tests/session_archive_tests.cpp)
    target_link_libraries(session_archive_tests PRIVATE xen_debug log)
    add_test(NAME session_archive_tests COMMAND session_archive_tests)
    add_test(NAME session_archive_trace_sync_tests COMMAND session_archive_tests --trace-sync)
    add_test(NAME session_archive_pending_failure_tests COMMAND session_archive_tests --pending-failure-only)
    add_executable(session_archive_publication_tests tests/session_archive_publication_tests.cpp)
    target_link_libraries(session_archive_publication_tests PRIVATE xen_debug log)
    add_test(NAME session_archive_publication_tests COMMAND session_archive_publication_tests)
    set_tests_properties(session_archive_publication_tests PROPERTIES TIMEOUT 30)

    add_executable(benchmark_tests
        tests/benchmark_tests.cpp)
    target_link_libraries(benchmark_tests PRIVATE benchmark)
    if(WIN32)
        xen_deploy_runtime_dlls(benchmark_tests OPENCV ORT NDI)
    endif()
    add_test(NAME benchmark_tests COMMAND benchmark_tests)
    add_executable(report_close_tests tests/report_close_tests.cpp)
    target_link_libraries(report_close_tests PRIVATE benchmark sender)
    xen_deploy_runtime_dlls(report_close_tests OPENCV ORT NDI)
    add_test(NAME report_close_tests COMMAND report_close_tests)

    add_executable(config_tests
        tests/config_tests.cpp)
    target_link_libraries(config_tests PRIVATE config auto_stop)
    add_test(NAME config_tests COMMAND config_tests)

    # 独立进程注入配置分配失败；只读写合成 INI，不启动设备或输入输出。
    add_executable(config_load_failure_tests tests/config_load_failure_tests.cpp)
    target_link_libraries(config_load_failure_tests PRIVATE config)
    add_test(NAME config_load_failure_tests COMMAND config_load_failure_tests)
    add_executable(config_save_failure_tests tests/config_save_failure_tests.cpp)
    target_link_libraries(config_save_failure_tests PRIVATE config)
    add_test(NAME config_save_failure_tests COMMAND config_save_failure_tests)
    # 单独编译 config.cpp 做局部 I/O 注入，生产库没有故障开关。
    add_executable(config_save_io_failure_tests tests/config_save_io_failure_tests.cpp)
    target_include_directories(config_save_io_failure_tests PRIVATE ${XEN_SIMPLEINI_INCLUDE_DIR})
    target_link_libraries(config_save_io_failure_tests PRIVATE config)
    add_test(NAME config_save_io_failure_tests COMMAND config_save_io_failure_tests)
    # Separate fixture processes pause before rename; no application/device startup.
    add_executable(config_first_create_probe tests/config_first_create_probe.cpp)
    target_include_directories(config_first_create_probe PRIVATE ${XEN_SIMPLEINI_INCLUDE_DIR})
    target_link_libraries(config_first_create_probe PRIVATE config)
    add_test(NAME config_first_create_tests COMMAND "${XEN_PYTHON_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/config_first_create_tests.py"
        "$<TARGET_FILE:config_first_create_probe>")
    add_test(NAME simpleini_resource_guards_tests COMMAND ${CMAKE_COMMAND}
        "-DSOURCE_HEADER=${simpleini_SOURCE_DIR}/SimpleIni.h"
        "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
        "-DTEST_BINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}/simpleini-resource-guards-test"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/simpleini_resource_guards_tests.cmake")

    add_executable(io_tests
        tests/io_tests.cpp)
    target_link_libraries(io_tests PRIVATE
        capture mouse keyboard log ws2_32)
    xen_deploy_runtime_dlls(io_tests OPENCV NDI)
    add_test(NAME io_tests COMMAND io_tests)
    add_test(NAME xudp_stream_validation_tests COMMAND io_tests --xudp-only)
    add_test(NAME network_jpeg_preflight_tests COMMAND io_tests --jpeg-preflight-only)

    if(XEN_HAS_NDI)
        # 注入 SDK/外部时钟，仍经真实接收线程、发布与公开 grab；不初始化 NDI 实网。
        add_executable(ndi_capture_contract_tests
            tests/ndi_capture_contract_tests.cpp)
        target_link_libraries(ndi_capture_contract_tests PRIVATE capture)
        xen_deploy_runtime_dlls(ndi_capture_contract_tests OPENCV NDI)
        add_test(NAME ndi_capture_contract_tests COMMAND ndi_capture_contract_tests)

        # 同一 NDI 系统夹具继续进入 Runtime 生产队列/时钟和 Aim；不启动 Detector/Mouse。
        add_executable(ndi_runtime_timing_tests
            tests/ndi_runtime_timing_tests.cpp
            Xen/runtime/runtime_queue.cpp)
        target_link_libraries(ndi_runtime_timing_tests PRIVATE capture aim)
        xen_deploy_runtime_dlls(ndi_runtime_timing_tests OPENCV NDI)
        add_test(NAME ndi_runtime_timing_tests COMMAND ndi_runtime_timing_tests)

        # 外部SDK替身供帧，压力仍经过真实采集池和Runtime队列；不启动实网或设备。
        add_executable(ndi_runtime_stress_tests
            tests/ndi_runtime_stress_tests.cpp
            Xen/runtime/runtime_queue.cpp)
        target_link_libraries(ndi_runtime_stress_tests PRIVATE capture aim psapi)
        xen_deploy_runtime_dlls(ndi_runtime_stress_tests OPENCV NDI)
        add_test(NAME ndi_runtime_stress_tests COMMAND ndi_runtime_stress_tests)
        set_tests_properties(ndi_runtime_stress_tests PROPERTIES TIMEOUT 60)
    endif()

    add_executable(clock_sync_tests
        tests/clock_sync_tests.cpp)
    target_link_libraries(clock_sync_tests PRIVATE clock_sync ws2_32)
    add_test(NAME clock_sync_tests COMMAND clock_sync_tests)

    # 参数化离线量化 clock mapping 误差对 Aim 公有输出的非时序
    # synthetic sequence stress。clock 与 Aim cadence 仅显式报告，不伪装对齐、
    # 真实因果或生产阈值；不启动 NDI、Runtime 或任何物理输入后端。
    add_executable(clock_quality_measurement
        tests/clock_quality_measurement.cpp)
    target_link_libraries(clock_quality_measurement
        PRIVATE clock_sync aim log)
    xen_deploy_runtime_dlls(clock_quality_measurement OPENCV)
    # 数值 oracle 只验证测量器的逐样本消费、单位、符号和 Aim 差异，
    # fixture 数值不构成生产门槛。
    xen_add_windows_powershell_test(clock_quality_measurement_numeric_oracle
        "${PROJECT_SOURCE_DIR}/tests/clock_quality_measurement_tests.ps1"
        -Executable "$<TARGET_FILE:clock_quality_measurement>"
        -TestRoot "${CMAKE_BINARY_DIR}/clock-quality-measurement-tests")

    add_executable(sender_tests
        tests/sender_tests.cpp)
    target_link_libraries(sender_tests PRIVATE
        sender capture log ws2_32)
    xen_deploy_runtime_dlls(sender_tests OPENCV NDI)
    add_test(NAME sender_tests COMMAND sender_tests)

    add_executable(sender_cancel_tests tests/sender_cancel_tests.cpp)
    target_link_libraries(sender_cancel_tests PRIVATE
        sender capture crash log ws2_32 nlohmann_json::nlohmann_json)
    xen_deploy_runtime_dlls(sender_cancel_tests OPENCV NDI)
    add_test(NAME sender_cancel_tests COMMAND sender_cancel_tests)
    set_tests_properties(sender_cancel_tests PROPERTIES TIMEOUT 30)

    # 真实模型测试默认关闭，避免仓库绑定私有模型；配置时通过
    # -DXEN_TEST_MODEL=<onnx路径> 启用加载和单帧推理冒烟测试。
    set(XEN_TEST_MODEL "" CACHE FILEPATH "用于 Detector 集成测试的 ONNX 模型")
    set(XEN_TEST_OPENVINO_DEVICE "" CACHE STRING
        "OpenVINO 真实模型测试设备：CPU/GPU/NPU；空值表示不启用")
    string(TOUPPER "${XEN_TEST_OPENVINO_DEVICE}"
        XEN_TEST_OPENVINO_DEVICE_NORMALIZED)
    if(XEN_TEST_OPENVINO_DEVICE_NORMALIZED)
        if(NOT XEN_TEST_MODEL)
            message(FATAL_ERROR
                "XEN_TEST_OPENVINO_DEVICE requires XEN_TEST_MODEL")
        endif()
        if(NOT XEN_ONNXRUNTIME_HAS_OPENVINO)
            message(FATAL_ERROR
                "XEN_TEST_OPENVINO_DEVICE requires an OpenVINO ORT package")
        endif()
        if(NOT XEN_TEST_OPENVINO_DEVICE_NORMALIZED MATCHES "^(CPU|GPU|NPU)$")
            message(FATAL_ERROR
                "XEN_TEST_OPENVINO_DEVICE must be CPU, GPU or NPU")
        endif()
    endif()
    if(XEN_TEST_MODEL)
        if(NOT EXISTS "${XEN_TEST_MODEL}")
            message(FATAL_ERROR "XEN_TEST_MODEL does not exist: ${XEN_TEST_MODEL}")
        endif()
        add_executable(detector_model_test
            tests/detector_model_test.cpp
            Xen/detector/video_visibility.cpp)
        target_link_libraries(detector_model_test
            PRIVATE detector aim config xen_debug bcrypt)
        if(WIN32)
            xen_deploy_runtime_dlls(detector_model_test OPENCV ORT)
        endif()
        add_test(NAME detector_model_test
            COMMAND detector_model_test "${XEN_TEST_MODEL}")

        if(XEN_TEST_OPENVINO_DEVICE_NORMALIZED)
            add_executable(openvino_model_test
                tests/openvino_model_test.cpp)
            target_link_libraries(openvino_model_test PRIVATE detector)
            if(WIN32)
                xen_deploy_runtime_dlls(openvino_model_test OPENCV ORT)
            endif()
            add_test(NAME openvino_model_test
                COMMAND openvino_model_test
                    "${XEN_TEST_MODEL}"
                    "${XEN_TEST_OPENVINO_DEVICE_NORMALIZED}"
                    "${CMAKE_BINARY_DIR}/cache/openvino/ctest")
        endif()

        # 该用例固定请求 TensorRT CUDA Graph，并不验证纯 CUDA EP。只有本轮
        # 明确配置了匹配的 TensorRT SDK 时才注册，避免 CUDA-only 矩阵被
        # 未部署的 nvinfer 运行库污染。
        if(XEN_ONNXRUNTIME_HAS_CUDA AND
           XEN_ONNXRUNTIME_HAS_TENSORRT AND
           XEN_TENSORRT_ROOT)
            add_test(NAME detector_tensorrt_model_test
                COMMAND detector_model_test "${XEN_TEST_MODEL}" tensorrt
                    "${CMAKE_BINARY_DIR}/cache/tensorrt/detector-model-test"
                    --gpu-preprocess on)
            add_executable(d3d11_cuda_interop_tests
                tests/d3d11_cuda_interop_tests.cpp)
            target_link_libraries(d3d11_cuda_interop_tests PRIVATE
                detector CUDA::cudart d3d11 dxgi)
            xen_deploy_runtime_dlls(
                d3d11_cuda_interop_tests OPENCV ORT)
            add_test(NAME d3d11_cuda_interop_tests
                COMMAND d3d11_cuda_interop_tests
                    "${XEN_TEST_MODEL}"
                    "${CMAKE_BINARY_DIR}/cache/tensorrt/d3d11-interop-test")
        endif()

        if(XEN_ONNXRUNTIME_HAS_DIRECTML)
            add_executable(d3d11_directml_interop_tests
                tests/d3d11_directml_interop_tests.cpp)
            target_link_libraries(d3d11_directml_interop_tests PRIVATE
                detector d3d11 d3d12 dxgi)
            xen_deploy_runtime_dlls(
                d3d11_directml_interop_tests OPENCV ORT)
            add_test(NAME d3d11_directml_interop_tests
                COMMAND d3d11_directml_interop_tests
                    "${XEN_TEST_MODEL}")
        endif()

        add_executable(runtime_model_reload_test
            tests/runtime_model_reload_test.cpp)
        target_link_libraries(runtime_model_reload_test PRIVATE runtime xen_debug ws2_32)
        if(WIN32)
            xen_deploy_runtime_dlls(
                runtime_model_reload_test OPENCV ORT NDI)
        endif()
        add_test(NAME runtime_model_reload_test
            COMMAND runtime_model_reload_test "${XEN_TEST_MODEL}")

        add_executable(collection_lifecycle_tests tests/collection_lifecycle_tests.cpp)
        target_link_libraries(collection_lifecycle_tests PRIVATE app_input model_workspace xen_debug)
        xen_deploy_runtime_dlls(collection_lifecycle_tests OPENCV ORT NDI)
        foreach(case ui-response stop-interleave writer-failure concurrent-stop
                     admission-stop admission-commit admission-restart admission-reload admission-stopping frame-identity model-identity)
            add_test(NAME collection_lifecycle_${case}
                COMMAND collection_lifecycle_tests "${XEN_TEST_MODEL}" "--${case}")
            set_tests_properties(collection_lifecycle_${case} PROPERTIES TIMEOUT 45)
        endforeach()
        add_executable(runtime_start_failure_tests tests/runtime_start_failure_tests.cpp)
        target_link_libraries(runtime_start_failure_tests PRIVATE runtime)
        xen_deploy_runtime_dlls(runtime_start_failure_tests OPENCV ORT NDI)
        add_test(NAME runtime_start_failure_tests
            COMMAND runtime_start_failure_tests "${XEN_TEST_MODEL}")
        set_tests_properties(runtime_start_failure_tests PROPERTIES TIMEOUT 60)
    endif()

    add_test(NAME weapon_fire_test_cli_tests COMMAND "${XEN_PYTHON_EXECUTABLE}" -B -X utf8
        "${PROJECT_SOURCE_DIR}/tests/weapon_fire_test_cli_tests.py" --executable "$<TARGET_FILE:auto_stop_counterpulse>"
        --powershell-executable "${XEN_WINDOWS_POWERSHELL}")
    add_test(NAME analyze_session_timeline_tests COMMAND "${XEN_PYTHON_EXECUTABLE}" -B -X utf8
        "${PROJECT_SOURCE_DIR}/tests/analyze_session_timeline_tests.py")
    set_tests_properties(analyze_session_timeline_tests PROPERTIES TIMEOUT 30)
    add_test(NAME post_match_pipeline_tests COMMAND "${XEN_PYTHON_EXECUTABLE}" -B -X utf8
        "${PROJECT_SOURCE_DIR}/tests/post_match_pipeline_tests.py")
    set_tests_properties(post_match_pipeline_tests PROPERTIES TIMEOUT 30)
    add_test(NAME post_match_recoil_flywheel_tests COMMAND "${XEN_PYTHON_EXECUTABLE}" -B -X utf8
        "${PROJECT_SOURCE_DIR}/tests/post_match_recoil_flywheel_tests.py")
    set_tests_properties(post_match_recoil_flywheel_tests PROPERTIES TIMEOUT 30)
    add_test(NAME golden_regression_scorecard_tests COMMAND "${XEN_PYTHON_EXECUTABLE}" -B -X utf8
        "${PROJECT_SOURCE_DIR}/tests/test_golden_regression_scorecard.py")
    set_tests_properties(golden_regression_scorecard_tests PROPERTIES TIMEOUT 30)
    add_test(NAME recoil_capture_schema3_tests COMMAND "${XEN_PYTHON_EXECUTABLE}" -B -X utf8
        "${PROJECT_SOURCE_DIR}/tests/recoil_capture_schema3_tests.py")
    set_tests_properties(recoil_capture_schema3_tests PROPERTIES TIMEOUT 30)
    add_test(NAME recoil_schema3_harness_tests COMMAND "${XEN_PYTHON_EXECUTABLE}" -B -X utf8
        "${PROJECT_SOURCE_DIR}/tests/recoil_schema3_harness_tests.py")
    set_tests_properties(recoil_schema3_harness_tests PROPERTIES TIMEOUT 30)
    add_test(NAME recoil_scorecard_tests COMMAND "${XEN_PYTHON_EXECUTABLE}" -B -X utf8
        "${PROJECT_SOURCE_DIR}/tests/recoil_scorecard_tests.py")
    set_tests_properties(recoil_scorecard_tests PROPERTIES TIMEOUT 30)
    add_test(NAME cs2_f8_bridge_tests COMMAND "${XEN_PYTHON_EXECUTABLE}" -B -X utf8
        "${PROJECT_SOURCE_DIR}/tests/cs2_f8_bridge_tests.py")
    set_tests_properties(cs2_f8_bridge_tests PROPERTIES TIMEOUT 30)
    add_test(NAME auto_stop_host_guard_tests COMMAND "${XEN_PYTHON_EXECUTABLE}" -B -X utf8
        "${PROJECT_SOURCE_DIR}/tests/auto_stop_host_guard_tests.py")
    set_tests_properties(auto_stop_host_guard_tests PROPERTIES TIMEOUT 30)
    # 同一专项一次构建依赖图，避免逐目标重复运行运行库部署前置步骤。
    add_custom_target(debug_workspace_validation DEPENDS xen_app auto_stop_counterpulse
        debug_runner_tests debug_session_tests debug_panel_tests recoil_editor_job_tests
        overlay_tests input_training_panel_tests runtime_input_training_tests input_training_tests input_safety_tests io_tests
        auto_stop_counterpulse_tests auto_stop_sampling_analysis_tests auto_stop_counterpulse_hud_tests
        auto_stop_manual_sampling_tests auto_stop_manual_monitor_tests auto_stop_manual_finalize_tests
        auto_stop_manual_labels_tests auto_stop_hud_feedback_tests auto_stop_manual_intervals_tests
        auto_stop_default_baseline_tests auto_stop_manual_plan_tests auto_stop_training_evaluation_tests
        auto_stop_readiness_tests auto_stop_preroll_tests config_tests trigger_tests trigger_worker_tests
        auto_stop_tests auto_stop_worker_tests weapon_timing_tests weapon_tests weapon_stop_integration_tests
        recoil_worker_tests recoil_report_tests)
