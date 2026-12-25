#define NOMINMAX
#define WIN32_LEAN_AND_MEAN

#include <Windows.h>

#ifdef ERROR
#undef ERROR
#endif

#include "benchmark/benchmark_private.h"

#include <charconv>
#include <cmath>
#include <limits>
#include <sstream>
#include <string>

namespace {

constexpr std::size_t kMaximumReportSamples = 100000;
constexpr std::uint64_t kMaximumBenchmarkSeconds = 86400;

bool same_double(double first, double second) noexcept {
    return std::isfinite(first) && std::isfinite(second) &&
           std::abs(first - second) <= 1e-6;
}

bool wide_to_utf8(std::wstring_view input, std::string& output) noexcept {
    try {
        if (input.empty()) {
            output.clear();
            return true;
        }
        if (input.size() > static_cast<std::size_t>(
                std::numeric_limits<int>::max())) {
            return false;
        }
        const int required = WideCharToMultiByte(
            CP_UTF8, WC_ERR_INVALID_CHARS, input.data(),
            static_cast<int>(input.size()), nullptr, 0, nullptr, nullptr);
        if (required <= 0) return false;
        output.resize(static_cast<std::size_t>(required));
        return WideCharToMultiByte(
                   CP_UTF8, WC_ERR_INVALID_CHARS, input.data(),
                   static_cast<int>(input.size()), output.data(), required,
                   nullptr, nullptr) == required;
    } catch (...) {
        return false;
    }
}

template<typename Number>
bool parse_number(std::wstring_view input, Number& output) noexcept {
    std::string utf8;
    if (!wide_to_utf8(input, utf8) || utf8.empty()) return false;
    Number parsed{};
    const auto [end, result] = std::from_chars(
        utf8.data(), utf8.data() + utf8.size(), parsed);
    if (result != std::errc{} || end != utf8.data() + utf8.size()) {
        return false;
    }
    output = parsed;
    return true;
}

bool parse_pair(std::wstring_view input, wchar_t separator,
                std::wstring_view& first,
                std::wstring_view& second) noexcept {
    const std::size_t position = input.find(separator);
    if (position == std::wstring_view::npos || position == 0 ||
        position + 1 >= input.size() ||
        input.find(separator, position + 1) != std::wstring_view::npos) {
        return false;
    }
    first = input.substr(0, position);
    second = input.substr(position + 1);
    return true;
}

bool parse_dimensions(std::wstring_view input, int& width,
                      int& height) noexcept {
    std::wstring_view first;
    std::wstring_view second;
    std::size_t position = input.find(L'x');
    if (position == std::wstring_view::npos) position = input.find(L'X');
    if (position == std::wstring_view::npos || position == 0 ||
        position + 1 >= input.size()) {
        return false;
    }
    first = input.substr(0, position);
    second = input.substr(position + 1);
    return parse_number(first, width) && parse_number(second, height);
}

bool parse_roi(std::wstring_view input,
               BenchmarkExpectedGeometry& geometry) noexcept {
    int values[4]{};
    std::size_t begin = 0;
    for (int index = 0; index < 4; ++index) {
        const std::size_t end = input.find(L',', begin);
        if ((index < 3 && end == std::wstring_view::npos) ||
            (index == 3 && end != std::wstring_view::npos)) {
            return false;
        }
        const std::size_t length = end == std::wstring_view::npos
            ? input.size() - begin : end - begin;
        if (length == 0 || !parse_number(
                input.substr(begin, length), values[index])) {
            return false;
        }
        begin = end == std::wstring_view::npos ? input.size() : end + 1;
    }
    geometry.roi_x = values[0];
    geometry.roi_y = values[1];
    geometry.roi_width = values[2];
    geometry.roi_height = values[3];
    return true;
}

bool parse_scale(std::wstring_view input,
                 BenchmarkExpectedGeometry& geometry) noexcept {
    std::wstring_view first;
    std::wstring_view second;
    if (!parse_pair(input, L',', first, second)) return false;
    return parse_number(first, geometry.source_pixels_per_pixel_x) &&
           parse_number(second, geometry.source_pixels_per_pixel_y);
}

bool parse_switch(std::wstring_view input, bool& output) noexcept {
    if (input == L"on") {
        output = true;
        return true;
    }
    if (input == L"off") {
        output = false;
        return true;
    }
    return false;
}

bool parse_backend(std::wstring_view input, BackendType& output) noexcept {
    if (input == L"tensorrt") output = BackendType::TENSORRT;
    else if (input == L"cuda") output = BackendType::CUDA;
    else if (input == L"directml") output = BackendType::DIRECTML;
    else if (input == L"openvino") output = BackendType::OPENVINO;
    else if (input == L"cpu") output = BackendType::CPU;
    else return false;
    return true;
}

bool parse_openvino_device(
        std::wstring_view input, OpenVinoDevice& output) noexcept {
    if (input == L"gpu") output = OpenVinoDevice::GPU;
    else if (input == L"cpu") output = OpenVinoDevice::CPU;
    else if (input == L"npu") output = OpenVinoDevice::NPU;
    else return false;
    return true;
}

bool parse_output_format(std::wstring_view input,
                         OutputFormat& output) noexcept {
    if (input == L"auto") output = OutputFormat::AUTO;
    else if (input == L"channel_first") {
        output = OutputFormat::CHANNEL_FIRST;
    } else if (input == L"objectness") {
        output = OutputFormat::ANCHOR_FIRST_OBJECTNESS;
    } else if (input == L"end_to_end") {
        output = OutputFormat::END_TO_END;
    } else {
        return false;
    }
    return true;
}

} // namespace

BenchmarkParseStatus parse_benchmark_options(
        std::span<const std::wstring_view> arguments,
        BenchmarkOptions& options,
        std::string& error) noexcept {
    try {
        BenchmarkOptions parsed;
        bool model_set = false;
        bool report_set = false;
        bool ready_file_set = false;
        for (std::size_t index = 0; index < arguments.size(); ++index) {
            const std::wstring_view argument = arguments[index];
            if (argument == L"--help" || argument == L"-h") {
                options = std::move(parsed);
                error.clear();
                return BenchmarkParseStatus::HELP;
            }
            if (index + 1 >= arguments.size()) {
                benchmark::detail::set_error(error, "参数缺少值");
                return BenchmarkParseStatus::INVALID;
            }
            const std::wstring_view value = arguments[++index];
            if (argument == L"--model") {
                if (!wide_to_utf8(value, parsed.model_path)) {
                    benchmark::detail::set_error(error, "--model 不是合法 UTF-16 路径");
                    return BenchmarkParseStatus::INVALID;
                }
                model_set = true;
            } else if (argument == L"--config") {
                if (!wide_to_utf8(value, parsed.config_path)) {
                    benchmark::detail::set_error(error, "--config 不是合法 UTF-16 路径");
                    return BenchmarkParseStatus::INVALID;
                }
            } else if (argument == L"--backend") {
                if (!parse_backend(value, parsed.backend)) {
                    benchmark::detail::set_error(error,
                              "--backend 必须是 tensorrt/cuda/directml/"
                              "openvino/cpu");
                    return BenchmarkParseStatus::INVALID;
                }
                parsed.backend_explicit = true;
            } else if (argument == L"--openvino-device") {
                if (!parse_openvino_device(value, parsed.openvino_device)) {
                    benchmark::detail::set_error(error,
                              "--openvino-device 必须是 gpu/cpu/npu");
                    return BenchmarkParseStatus::INVALID;
                }
                parsed.openvino_device_explicit = true;
            } else if (argument == L"--report-prefix") {
                if (!wide_to_utf8(value, parsed.report_prefix)) {
                    benchmark::detail::set_error(error, "--report-prefix 不是合法 UTF-16 路径");
                    return BenchmarkParseStatus::INVALID;
                }
                report_set = true;
            } else if (argument == L"--ready-file") {
                if (ready_file_set ||
                    !wide_to_utf8(value, parsed.ready_file_path) ||
                    parsed.ready_file_path.empty()) {
                    benchmark::detail::set_error(error,
                              "--ready-file 必须是唯一的合法非空 UTF-16 路径");
                    return BenchmarkParseStatus::INVALID;
                }
                ready_file_set = true;
            } else if (argument == L"--provider-profile") {
                if (!wide_to_utf8(value, parsed.provider_profile_path)) {
                    benchmark::detail::set_error(error,
                              "--provider-profile 不是合法 UTF-16 路径");
                    return BenchmarkParseStatus::INVALID;
                }
            } else if (argument == L"--output-format") {
                if (!parse_output_format(value, parsed.output_format)) {
                    benchmark::detail::set_error(error,
                        "--output-format 必须是 auto/channel_first/"
                        "objectness/end_to_end");
                    return BenchmarkParseStatus::INVALID;
                }
            } else if (argument == L"--warmup-samples") {
                if (!parse_number(value, parsed.warmup_samples)) {
                    benchmark::detail::set_error(error, "--warmup-samples 必须是非负整数");
                    return BenchmarkParseStatus::INVALID;
                }
            } else if (argument == L"--minimum-samples") {
                if (!parse_number(value, parsed.minimum_samples)) {
                    benchmark::detail::set_error(error, "--minimum-samples 必须是正整数");
                    return BenchmarkParseStatus::INVALID;
                }
            } else if (argument == L"--minimum-seconds") {
                if (!parse_number(value, parsed.minimum_seconds)) {
                    benchmark::detail::set_error(error, "--minimum-seconds 必须是非负整数");
                    return BenchmarkParseStatus::INVALID;
                }
            } else if (argument == L"--maximum-seconds") {
                if (!parse_number(value, parsed.maximum_seconds)) {
                    benchmark::detail::set_error(error, "--maximum-seconds 必须是正整数");
                    return BenchmarkParseStatus::INVALID;
                }
            } else if (argument == L"--expect-source") {
                if (!parse_dimensions(
                        value, parsed.expected_geometry.source_width,
                        parsed.expected_geometry.source_height)) {
                    benchmark::detail::set_error(error, "--expect-source 格式必须是 WIDTHxHEIGHT");
                    return BenchmarkParseStatus::INVALID;
                }
            } else if (argument == L"--expect-encoded") {
                if (!parse_dimensions(
                        value, parsed.expected_geometry.encoded_width,
                        parsed.expected_geometry.encoded_height)) {
                    benchmark::detail::set_error(error, "--expect-encoded 格式必须是 WIDTHxHEIGHT");
                    return BenchmarkParseStatus::INVALID;
                }
            } else if (argument == L"--expect-roi") {
                if (!parse_roi(value, parsed.expected_geometry)) {
                    benchmark::detail::set_error(error, "--expect-roi 格式必须是 X,Y,WIDTH,HEIGHT");
                    return BenchmarkParseStatus::INVALID;
                }
            } else if (argument == L"--expect-scale") {
                if (!parse_scale(value, parsed.expected_geometry)) {
                    benchmark::detail::set_error(error, "--expect-scale 格式必须是 X,Y");
                    return BenchmarkParseStatus::INVALID;
                }
            } else if (argument == L"--fp16") {
                if (!parse_switch(value, parsed.enable_fp16)) {
                    benchmark::detail::set_error(error, "--fp16 必须是 on/off");
                    return BenchmarkParseStatus::INVALID;
                }
            } else if (argument == L"--cuda-graph") {
                if (!parse_switch(value, parsed.enable_cuda_graph)) {
                    benchmark::detail::set_error(error, "--cuda-graph 必须是 on/off");
                    return BenchmarkParseStatus::INVALID;
                }
            } else if (argument == L"--gpu-preprocess") {
                if (!parse_switch(value, parsed.enable_gpu_preprocess)) {
                    benchmark::detail::set_error(error, "--gpu-preprocess 必须是 on/off");
                    return BenchmarkParseStatus::INVALID;
                }
            } else if (argument == L"--performance-probes") {
                if (!parse_switch(
                        value, parsed.enable_performance_probes)) {
                    benchmark::detail::set_error(error, "--performance-probes 必须是 on/off");
                    return BenchmarkParseStatus::INVALID;
                }
            } else if (argument == L"--d3d11-cuda-interop") {
                if (!parse_switch(
                        value, parsed.enable_d3d11_cuda_interop)) {
                    benchmark::detail::set_error(error,
                              "--d3d11-cuda-interop 必须是 on/off");
                    return BenchmarkParseStatus::INVALID;
                }
            } else if (argument == L"--d3d11-directml-interop") {
                if (!parse_switch(
                        value, parsed.enable_d3d11_directml_interop)) {
                    benchmark::detail::set_error(error,
                              "--d3d11-directml-interop 必须是 on/off");
                    return BenchmarkParseStatus::INVALID;
                }
            } else {
                std::string unknown;
                wide_to_utf8(argument, unknown);
                benchmark::detail::set_error(error, "未知参数: " + unknown);
                return BenchmarkParseStatus::INVALID;
            }
        }
        if (!model_set) parsed.model_path.clear();
        if (!report_set) parsed.report_prefix.clear();
        if (!validate_benchmark_options(parsed, error)) {
            return BenchmarkParseStatus::INVALID;
        }
        options = std::move(parsed);
        error.clear();
        return BenchmarkParseStatus::READY;
    } catch (...) {
        benchmark::detail::set_error(error, "解析基准命令行时发生未知异常");
        return BenchmarkParseStatus::INVALID;
    }
}

bool validate_benchmark_options(
        const BenchmarkOptions& options,
        std::string& error) noexcept {
    try {
        const auto& geometry = options.expected_geometry;
        if (options.model_path.empty()) {
            benchmark::detail::set_error(error, "必须提供 --model");
            return false;
        }
        if (!options.backend_explicit) {
            benchmark::detail::set_error(error, "必须提供 --backend");
            return false;
        }
        if (options.report_prefix.empty()) {
            benchmark::detail::set_error(error, "必须提供 --report-prefix");
            return false;
        }
        if (options.backend == BackendType::OPENVINO &&
            !options.openvino_device_explicit) {
            benchmark::detail::set_error(error, "OpenVINO 必须提供 --openvino-device");
            return false;
        }
        if (options.backend != BackendType::OPENVINO &&
            options.openvino_device_explicit) {
            benchmark::detail::set_error(error,
                      "只有 OpenVINO 后端接受 --openvino-device");
            return false;
        }
        const bool profile_required =
            options.backend == BackendType::TENSORRT ||
            options.backend == BackendType::CUDA ||
            options.backend == BackendType::OPENVINO;
        if (profile_required && options.provider_profile_path.empty()) {
            benchmark::detail::set_error(error,
                      "TensorRT/CUDA/OpenVINO 必须提供 --provider-profile");
            return false;
        }
        if (!profile_required && !options.provider_profile_path.empty()) {
            benchmark::detail::set_error(error,
                      "DirectML/CPU 不接受 --provider-profile");
            return false;
        }
        if (options.enable_d3d11_cuda_interop &&
            (options.backend != BackendType::TENSORRT ||
             !options.enable_cuda_graph ||
             !options.enable_gpu_preprocess)) {
            benchmark::detail::set_error(error,
                "D3D11/CUDA 互操作只支持 TensorRT CUDA Graph GPU 前处理");
            return false;
        }
        if (options.enable_d3d11_directml_interop &&
            options.backend != BackendType::DIRECTML) {
            benchmark::detail::set_error(error,
                "D3D11/DirectML 互操作只支持严格 DirectML 后端");
            return false;
        }
        if (options.enable_d3d11_cuda_interop &&
            options.enable_d3d11_directml_interop) {
            benchmark::detail::set_error(error, "两种 D3D11 GPU 互操作模式不能同时启用");
            return false;
        }
        if (options.warmup_samples > kMaximumReportSamples ||
            options.minimum_samples == 0 ||
            options.minimum_samples > kMaximumReportSamples ||
            options.minimum_seconds > kMaximumBenchmarkSeconds ||
            options.maximum_seconds == 0 ||
            options.maximum_seconds > kMaximumBenchmarkSeconds ||
            options.maximum_seconds < options.minimum_seconds) {
            benchmark::detail::set_error(error, "样本数或时长门槛超出允许范围");
            return false;
        }
        if (geometry.source_width <= 0 || geometry.source_height <= 0 ||
            geometry.encoded_width <= 0 || geometry.encoded_height <= 0 ||
            geometry.roi_x < 0 || geometry.roi_y < 0 ||
            geometry.roi_width <= 0 || geometry.roi_height <= 0 ||
            geometry.roi_x > geometry.source_width ||
            geometry.roi_y > geometry.source_height ||
            geometry.roi_width > geometry.source_width - geometry.roi_x ||
            geometry.roi_height > geometry.source_height - geometry.roi_y ||
            !std::isfinite(geometry.source_pixels_per_pixel_x) ||
            !std::isfinite(geometry.source_pixels_per_pixel_y) ||
            geometry.source_pixels_per_pixel_x <= 0.0 ||
            geometry.source_pixels_per_pixel_y <= 0.0) {
            benchmark::detail::set_error(error, "期望几何超出允许范围");
            return false;
        }
        error.clear();
        return true;
    } catch (...) {
        benchmark::detail::set_error(error, "校验基准参数时发生未知异常");
        return false;
    }
}

bool validate_benchmark_geometry(
        const RuntimeFrameGeometry& actual,
        const BenchmarkExpectedGeometry& expected,
        std::string& error) noexcept {
    try {
        if (actual.source_width == expected.source_width &&
            actual.source_height == expected.source_height &&
            actual.encoded_width == expected.encoded_width &&
            actual.encoded_height == expected.encoded_height &&
            actual.roi_width == expected.roi_width &&
            actual.roi_height == expected.roi_height &&
            same_double(actual.roi_x, static_cast<double>(expected.roi_x)) &&
            same_double(actual.roi_y, static_cast<double>(expected.roi_y)) &&
            same_double(actual.source_pixels_per_pixel_x,
                        expected.source_pixels_per_pixel_x) &&
            same_double(actual.source_pixels_per_pixel_y,
                        expected.source_pixels_per_pixel_y)) {
            error.clear();
            return true;
        }
        std::ostringstream message;
        message << "帧几何不符合契约: expected=source "
                << expected.source_width << 'x' << expected.source_height
                << ", encoded " << expected.encoded_width << 'x'
                << expected.encoded_height << ", roi=(" << expected.roi_x
                << ',' << expected.roi_y << ',' << expected.roi_width << 'x'
                << expected.roi_height << "), scale=("
                << expected.source_pixels_per_pixel_x << ','
                << expected.source_pixels_per_pixel_y << "), actual=source "
                << actual.source_width << 'x' << actual.source_height
                << ", encoded " << actual.encoded_width << 'x'
                << actual.encoded_height << ", roi=(" << actual.roi_x << ','
                << actual.roi_y << ',' << actual.roi_width << 'x'
                << actual.roi_height << "), scale=("
                << actual.source_pixels_per_pixel_x << ','
                << actual.source_pixels_per_pixel_y << ')';
        benchmark::detail::set_error(error, message.str());
        return false;
    } catch (...) {
        benchmark::detail::set_error(error, "校验帧几何时发生未知异常");
        return false;
    }
}

const char* expected_provider_name(BackendType backend) noexcept {
    switch (backend) {
        case BackendType::TENSORRT: return "TensorrtExecutionProvider";
        case BackendType::CUDA: return "CUDAExecutionProvider";
        case BackendType::DIRECTML: return "DmlExecutionProvider";
        case BackendType::OPENVINO: return "OpenVINOExecutionProvider";
        case BackendType::CPU: return "CPUExecutionProvider";
    }
    return "UnknownExecutionProvider";
}

std::string benchmark_usage() {
    return
        "XenBenchmark - 无界面 Runtime 正式基准入口\n\n"
        "用法:\n"
        "  XenBenchmark.exe --model <path> --backend <name> "
        "--report-prefix <path> [选项]\n\n"
        "必选:\n"
        "  --model PATH             ONNX 模型路径\n"
        "  --backend NAME           tensorrt/cuda/directml/openvino/cpu\n"
        "  --report-prefix PATH     成功后发布 PATH.csv 和 PATH.json\n\n"
        "进程协调:\n"
        "  --ready-file PATH        Runtime 就绪后原子发布，退出时删除\n"
        "  Ctrl+C/Ctrl+Break       setup 中请求会在 Runtime 前中止，正式阶段也中止且不发布本轮产物\n\n"
        "Provider 证据:\n"
        "  --provider-profile PATH  TensorRT/CUDA/OpenVINO 必选，独立 ORT trace JSON\n\n"
        "运行门槛:\n"
        "  --config PATH            可选 AppConfig INI\n"
        "  --output-format NAME     auto/channel_first/objectness/end_to_end\n"
        "  --warmup-samples N       warmup 成功样本数，默认 100\n"
        "  --minimum-samples N      正式成功样本数，默认 10000\n"
        "  --minimum-seconds N      正式最小时长，默认 300\n"
        "  --maximum-seconds N      启动后最大时限，默认 600\n\n"
        "几何契约:\n"
        "  --expect-source WxH      主机 FOV，默认 2560x1440\n"
        "  --expect-encoded WxH     编码帧，DXGI 默认 2560x1440\n"
        "  --expect-roi X,Y,W,H     主机 ROI，默认 1120,560,320,320\n"
        "  --expect-scale X,Y       ROI 像素到主机像素比例，默认 1,1\n\n"
        "推理开关:\n"
        "  --openvino-device NAME   OpenVINO 必选，gpu/cpu/npu\n"
        "  --fp16 on|off            TensorRT FP16，默认 on\n"
        "  --cuda-graph on|off      TensorRT CUDA Graph，默认 on\n"
        "  --gpu-preprocess on|off  CUDA 前处理，默认 on\n"
        "  --performance-probes on|off  NDI/Runtime 分段探针，默认 off\n"
        "  --d3d11-cuda-interop on|off  DXGI GPU-only 输入，默认 off\n"
        "  --d3d11-directml-interop on|off  DXGI→DML GPU-only 输入，默认 off\n"
        "  --help                   显示帮助\n";
}

