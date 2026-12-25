cmake_minimum_required(VERSION 3.18)
project(xen VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# 项目源码和注释统一使用 UTF-8。MSVC 默认跟随系统代码页，中文注释可能被
# 错误解析并进一步破坏相邻的 C++ 词法单元，因此必须显式启用 UTF-8。
if(MSVC)
    add_compile_options(
        "$<$<COMPILE_LANGUAGE:CXX>:/utf-8>"
        "$<$<COMPILE_LANGUAGE:CUDA>:-Xcompiler=/utf-8>")
endif()

# ─── 依赖 ───────────────────────────────────────────────

include("${PROJECT_SOURCE_DIR}/scripts/resolve_onnxruntime.cmake")

# OpenCV
find_package(OpenCV REQUIRED)
message(STATUS "OpenCV: ${OpenCV_VERSION}")

find_package(Threads REQUIRED)

# 可选 GPU 运行库根目录。它们不参与编译和链接，只用于把 ORT Provider 在运行时
# 直接或动态加载的 DLL 部署到可执行文件旁，确保测试程序无需手工配置 PATH。
set(XEN_TENSORRT_ROOT "$ENV{TENSORRT_ROOT}" CACHE PATH
    "TensorRT SDK root used to deploy runtime DLLs")
set(XEN_TENSORRT_MAJOR "" CACHE STRING
    "TensorRT DLL major version required by the selected ONNX Runtime package")
set(XEN_CUDNN_ROOT "$ENV{CUDNN_ROOT}" CACHE PATH
    "cuDNN SDK root used to deploy runtime DLLs")
set(XEN_CUDA_ROOT "$ENV{CUDA_PATH}" CACHE PATH
    "CUDA Toolkit root used to deploy runtime DLLs")
set(XEN_DIRECTML_ROOT "$ENV{DIRECTML_ROOT}" CACHE PATH
    "DirectML redistributable root used to deploy DirectML.dll")
set(XEN_NDI_SDK_ROOT "$ENV{NDI_SDK_DIR}" CACHE PATH
    "NDI 6 SDK root used by the optional NDI capture backend")

# NDI 是可选后端。只有 SDK 的头文件、x64 导入库和运行库同时存在时才
# 编译真实实现；缺少 SDK 时仍保留明确 UNSUPPORTED 的构建边界。
set(XEN_HAS_NDI FALSE)
if(XEN_NDI_SDK_ROOT AND IS_DIRECTORY "${XEN_NDI_SDK_ROOT}")
    get_filename_component(XEN_NDI_SDK_ROOT_REAL
        "${XEN_NDI_SDK_ROOT}" REALPATH)
    file(TO_CMAKE_PATH "${XEN_NDI_SDK_ROOT_REAL}" XEN_NDI_SDK_ROOT_REAL)
    string(TOLOWER "${XEN_NDI_SDK_ROOT_REAL}" XEN_NDI_SDK_ROOT_KEY)
    if(DEFINED XEN_CONFIGURED_NDI_SDK_ROOT AND
       NOT XEN_CONFIGURED_NDI_SDK_ROOT STREQUAL XEN_NDI_SDK_ROOT_KEY)
        unset(XEN_NDI_INCLUDE_DIR CACHE)
        unset(XEN_NDI_LIB CACHE)
    endif()
    set(XEN_CONFIGURED_NDI_SDK_ROOT "${XEN_NDI_SDK_ROOT_KEY}"
        CACHE INTERNAL "NDI SDK root used by the current build tree" FORCE)
    find_path(XEN_NDI_INCLUDE_DIR Processing.NDI.Lib.h
        HINTS "${XEN_NDI_SDK_ROOT_REAL}"
        PATH_SUFFIXES Include include
        NO_DEFAULT_PATH)
    find_library(XEN_NDI_LIB Processing.NDI.Lib.x64
        HINTS "${XEN_NDI_SDK_ROOT_REAL}"
        PATH_SUFFIXES Lib/x64 lib/x64
        NO_DEFAULT_PATH)
    set(XEN_NDI_RUNTIME_DLL
        "${XEN_NDI_SDK_ROOT_REAL}/Bin/x64/Processing.NDI.Lib.x64.dll")
    set(XEN_NDI_LICENSE_FILE
        "${XEN_NDI_SDK_ROOT_REAL}/Bin/x64/Processing.NDI.Lib.Licenses.txt")
    if(XEN_NDI_INCLUDE_DIR AND XEN_NDI_LIB)
        get_filename_component(XEN_NDI_INCLUDE_DIR_REAL
            "${XEN_NDI_INCLUDE_DIR}" REALPATH)
        get_filename_component(XEN_NDI_LIB_REAL "${XEN_NDI_LIB}" REALPATH)
        file(RELATIVE_PATH XEN_NDI_INCLUDE_RELATIVE
            "${XEN_NDI_SDK_ROOT_REAL}" "${XEN_NDI_INCLUDE_DIR_REAL}")
        file(RELATIVE_PATH XEN_NDI_LIB_RELATIVE
            "${XEN_NDI_SDK_ROOT_REAL}" "${XEN_NDI_LIB_REAL}")
        if(IS_ABSOLUTE "${XEN_NDI_INCLUDE_RELATIVE}" OR
           XEN_NDI_INCLUDE_RELATIVE MATCHES "^\\.\\.($|/)" OR
           IS_ABSOLUTE "${XEN_NDI_LIB_RELATIVE}" OR
           XEN_NDI_LIB_RELATIVE MATCHES "^\\.\\.($|/)")
            unset(XEN_NDI_INCLUDE_DIR CACHE)
            unset(XEN_NDI_LIB CACHE)
        endif()
    endif()
    if(XEN_NDI_INCLUDE_DIR AND XEN_NDI_LIB AND
       EXISTS "${XEN_NDI_RUNTIME_DLL}" AND
       EXISTS "${XEN_NDI_LICENSE_FILE}")
        set(XEN_HAS_NDI TRUE)
        message(STATUS "NDI SDK: ${XEN_NDI_SDK_ROOT}")
    else()
        message(WARNING
            "NDI SDK root is incomplete; NDI backend will be UNSUPPORTED: ${XEN_NDI_SDK_ROOT}")
    endif()
else()
    message(STATUS "NDI SDK not configured; NDI backend will be UNSUPPORTED")
endif()

# 编译器检查属于真实工程，元数据夹具不能关闭或覆盖这些检查。
if(XEN_ONNXRUNTIME_HAS_CUDA)
    if(XEN_CUDA_ROOT)
        set(CUDAToolkit_ROOT "${XEN_CUDA_ROOT}")
    endif()
    find_package(CUDAToolkit REQUIRED)
    # 仅 CUDA/TensorRT ORT 构建启用 CUDA 编译器。DirectML 独立构建不探测
    # nvcc，也不会把 CUDA kernel 或运行库带入产物。
    enable_language(CUDA)
    set(XEN_CUDA_ARCHITECTURES "75;80;86;89;90;100;120" CACHE STRING
        "CUDA architectures for Xen detector preprocessing kernels")
endif()

# 只从当前 VS 的官方 redist 目录部署 Release CRT，不复制 System32 或调试库。
# 使用 3.18 已有的模块接口；模块无法识别当前 toolset 时明确失败。
set(XEN_MSVC_REDIST_ROOT "" CACHE PATH "Official Visual C++ x64 CRT redist directory")
set(XEN_MSVC_RUNTIME_DLLS)
if(MSVC)
    set(CMAKE_INSTALL_SYSTEM_RUNTIME_LIBS_SKIP TRUE)
    set(CMAKE_INSTALL_DEBUG_LIBRARIES FALSE)
    set(CMAKE_INSTALL_DEBUG_LIBRARIES_ONLY FALSE)
    set(CMAKE_INSTALL_UCRT_LIBRARIES FALSE)
    set(CMAKE_INSTALL_MFC_LIBRARIES FALSE)
    set(CMAKE_INSTALL_OPENMP_LIBRARIES FALSE)
    include(InstallRequiredSystemLibraries)
    if(NOT XEN_MSVC_REDIST_ROOT)
        foreach(runtime_file IN LISTS CMAKE_INSTALL_SYSTEM_RUNTIME_LIBS)
            get_filename_component(runtime_name "${runtime_file}" NAME)
            if(runtime_name STREQUAL "msvcp140.dll")
                get_filename_component(XEN_MSVC_REDIST_ROOT "${runtime_file}" DIRECTORY)
                set(XEN_MSVC_REDIST_ROOT "${XEN_MSVC_REDIST_ROOT}" CACHE PATH
                    "Official Visual C++ x64 CRT redist directory" FORCE)
                break()
            endif()
        endforeach()
    endif()
endif()

set(XEN_RUNTIME_USES_MSVC "${MSVC}")
set(XEN_RUNTIME_LINKER "${CMAKE_LINKER}")
include("${PROJECT_SOURCE_DIR}/scripts/runtime_metadata.cmake")

function(xen_record_artifact_identity runtime_target)
    add_custom_command(TARGET ${runtime_target} POST_BUILD
        COMMAND ${CMAKE_COMMAND}
            "-DXEN_ARTIFACT=$<TARGET_FILE:${runtime_target}>"
            "-DXEN_IDENTITY=${CMAKE_BINARY_DIR}/xen-build-identity.json"
            "-DXEN_GIT=${GIT_EXECUTABLE}"
            "-DXEN_CONFIGURATION=$<CONFIG>"
            -P "${PROJECT_SOURCE_DIR}/scripts/record_artifact_identity.cmake"
        COMMENT "Record linked artifact source and SHA-256 identity"
        VERBATIM)
endfunction()

function(xen_finalize_runtime_deployment)
    xen_generate_runtime_metadata(runtime_targets runtime_manifest)
    if(NOT runtime_targets)
        return()
    endif()
    # 项目没有重写 RUNTIME_OUTPUT_DIRECTORY；Visual Studio 多配置生成器的
    # 共享目录固定为 <build>/<config>，与 scripts/build.ps1 的验收路径一致。
    add_custom_target(xen_runtime_deployment
        COMMAND ${CMAKE_COMMAND}
            "-DXEN_RUNTIME_MANIFEST=${runtime_manifest}"
            "-DXEN_RUNTIME_OUTPUT=${CMAKE_BINARY_DIR}/$<CONFIG>"
            "-DXEN_RUNTIME_LOCK=${CMAKE_BINARY_DIR}/xen-runtime-deploy.lock"
            "-DXEN_RUNTIME_CONFIGURATION=$<CONFIG>"
            -P "${PROJECT_SOURCE_DIR}/scripts/deploy_runtime_file.cmake"
        COMMENT "检查当前配置运行库变更并增量部署"
        VERBATIM)
    foreach(runtime_target IN LISTS runtime_targets)
        add_dependencies(${runtime_target} xen_runtime_deployment)
        xen_record_artifact_identity(${runtime_target})
    endforeach()
endfunction()

# spdlog
include(FetchContent)
FetchContent_Declare(spdlog
    GIT_REPOSITORY https://github.com/gabime/spdlog.git
    GIT_TAG        v1.17.0)
set(SPDLOG_BUILD_EXAMPLE OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_TESTS   OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_SHARED  OFF CACHE BOOL "" FORCE)
if(WIN32)
    set(SPDLOG_WCHAR_FILENAMES ON CACHE BOOL "Use native Windows log file paths" FORCE)
endif()
FetchContent_MakeAvailable(spdlog)

# SimpleIni 固定为 4.19，保留既有解析和数值序列化。仅使用其单头文件实现，禁止
# FetchContent 把上游示例或测试加入 Xen 构建图。
FetchContent_Declare(simpleini
    GIT_REPOSITORY https://github.com/brofield/simpleini.git
    GIT_TAG        4.19
    SOURCE_SUBDIR  _xen_no_cmake)
FetchContent_MakeAvailable(simpleini)
include(scripts/simpleini_resource_guards.cmake)
set(XEN_SIMPLEINI_INCLUDE_DIR "${CMAKE_CURRENT_BINARY_DIR}/xen-simpleini")
xen_prepare_simpleini("${simpleini_SOURCE_DIR}/SimpleIni.h" "${XEN_SIMPLEINI_INCLUDE_DIR}")

# 发布入口使用严格 JSON schema 解析运行时与后端路由，避免用字符串扫描处理
# 路径安全边界。完整文件哈希只由发布/传输脚本执行，不进入日常 Launcher。
set(JSON_BuildTests OFF CACHE BOOL "" FORCE)
FetchContent_Declare(nlohmann_json
    GIT_REPOSITORY https://github.com/nlohmann/json.git
    GIT_TAG        v3.12.0)
FetchContent_MakeAvailable(nlohmann_json)

# Dear ImGui 上游不提供正式 CMake target，由 Xen 明确列出 Win32/D3D11 后端
# 与 std::string 适配源码，避免隐式编译无关示例和平台后端。
set(XEN_IMGUI_VERSION "1.92.9b")
FetchContent_Declare(imgui
    GIT_REPOSITORY https://github.com/ocornut/imgui.git
    GIT_TAG        v${XEN_IMGUI_VERSION})
FetchContent_MakeAvailable(imgui)
# 本地 SOURCE_DIR 覆盖不会跟随 GIT_TAG 更新，必须核对实际参与编译的头文件。
file(STRINGS "${imgui_SOURCE_DIR}/imgui.h" XEN_IMGUI_VERSION_LINE
    REGEX "^#define IMGUI_VERSION[ \t]+\"")
string(REGEX REPLACE "^[^\"]*\"([^\"]+)\".*$" "\\1"
    XEN_CONFIGURED_IMGUI_VERSION "${XEN_IMGUI_VERSION_LINE}")
if(NOT XEN_CONFIGURED_IMGUI_VERSION STREQUAL XEN_IMGUI_VERSION)
    message(FATAL_ERROR "ImGui source version ${XEN_CONFIGURED_IMGUI_VERSION} does not match required ${XEN_IMGUI_VERSION}; update FETCHCONTENT_SOURCE_DIR_IMGUI")
endif()

# ─── 模块化目标与测试定义 ────────────────────────────────

include("${PROJECT_SOURCE_DIR}/cmake/XenLibraries.cmake")
include("${PROJECT_SOURCE_DIR}/cmake/XenApps.cmake")

# ─── 测试 ───────────────────────────────────────────────

include(CTest)
if(BUILD_TESTING)
    include("${PROJECT_SOURCE_DIR}/cmake/XenTests.cmake")
endif()

if(WIN32)
    xen_finalize_runtime_deployment()
    xen_record_artifact_identity(xen_mouse_benchmark)
endif()
