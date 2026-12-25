#define NOMINMAX
#define WIN32_LEAN_AND_MEAN

#include <Windows.h>

#ifdef ERROR
#undef ERROR
#endif

#include "benchmark/benchmark_private.h"
#include "debug/debug.h"

#include <charconv>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

namespace benchmark::detail {

bool ReadyFileGuard::publish(const RuntimeSnapshot& snapshot,
             const AppConfig& config,
             const BenchmarkOptions& options,
             std::string& error) noexcept {
    if (path_.empty()) return true;
    try {
        const auto target = std::filesystem::u8path(path_);
        if (std::filesystem::exists(target)) {
            set_error(error, "ready-file 目标已存在，拒绝覆盖: " + path_);
            return false;
        }
        auto temporary = target;
        temporary += ".tmp." + std::to_string(
            static_cast<unsigned long long>(GetCurrentProcessId()));
        if (std::filesystem::exists(temporary)) {
            set_error(error, "ready-file 临时目标已存在，拒绝覆盖");
            return false;
        }

        // ready 只声明接收端已经能够收帧；首帧到达前不能把期望几何
        // 冒充实际帧几何，因此字段明确命名为 expected_geometry。
        const auto& geometry = options.expected_geometry;
        std::ofstream output(
            temporary, std::ios::binary | std::ios::trunc);
        if (!output) {
            set_error(error, "无法创建 ready-file 临时文件: " + path_);
            return false;
        }
        output << "{\n"
               << "  \"schema\": 1,\n"
               << "  \"ready\": true,\n"
               << "  \"pid\": " << GetCurrentProcessId() << ",\n"
               << "  \"runtime_state\": \""
               << RuntimeStateName(snapshot.state) << "\",\n"
               << "  \"provider\": \"" << snapshot.provider << "\",\n"
               << "  \"capture_backend\": \""
               << CaptureBackendName(config.capture.backend) << "\",\n"
               << "  \"expected_geometry\": {"
               << "\"source_width\": " << geometry.source_width
               << ", \"source_height\": " << geometry.source_height
               << ", \"encoded_width\": " << geometry.encoded_width
               << ", \"encoded_height\": " << geometry.encoded_height
               << ", \"roi_x\": " << geometry.roi_x
               << ", \"roi_y\": " << geometry.roi_y
               << ", \"roi_width\": " << geometry.roi_width
               << ", \"roi_height\": " << geometry.roi_height
               << "}\n}\n";
        output.flush();
        output.close();
        if (!output.good()) {
            std::error_code ignored;
            std::filesystem::remove(temporary, ignored);
            set_error(error, "写入 ready-file 临时文件失败: " + path_);
            return false;
        }
        if (!MoveFileExW(
                temporary.c_str(), target.c_str(),
                MOVEFILE_WRITE_THROUGH)) {
            const DWORD win32_error = GetLastError();
            std::error_code ignored;
            std::filesystem::remove(temporary, ignored);
            set_error(error, "ready-file 原子发布失败，Win32Error=" +
                std::to_string(win32_error));
            return false;
        }
        owned_ = true;
        return true;
    } catch (const std::exception& exception) {
        set_error(error, std::string("发布 ready-file 异常: ") +
                          exception.what());
        return false;
    } catch (...) {
        set_error(error, "发布 ready-file 时发生未知异常");
        return false;
    }
}


void ReadyFileGuard::remove() noexcept {
    if (!owned_ || path_.empty()) return;
    try {
        std::error_code ignored;
        std::filesystem::remove(std::filesystem::u8path(path_), ignored);
    } catch (...) {
    }
    owned_ = false;
}


bool rewrite_report_samples_dropped(
        const std::string& path,
        benchmark::detail::ReportFileFormat format,
        std::uint64_t omitted_sample_count,
        std::string& error) noexcept {
    if (omitted_sample_count == 0) return true;
    std::filesystem::path temporary;
    try {
        const auto target = std::filesystem::u8path(path);
        if (!std::filesystem::is_regular_file(target)) {
            set_error(error, "staging 报告不存在: " + path);
            return false;
        }
        temporary = target;
        temporary += ".retention.tmp." +
            std::to_string(static_cast<unsigned long long>(
                GetCurrentProcessId()));
        if (std::filesystem::exists(temporary)) {
            set_error(error, "staging 补写临时目标已存在");
            return false;
        }

        std::ifstream input(target, std::ios::binary);
        std::ofstream output(
            temporary, std::ios::binary | std::ios::trunc);
        if (!input || !output) {
            set_error(error, "无法打开 staging 报告或补写临时文件");
            return false;
        }
        std::size_t matches = 0;
        std::string line;
        std::string rewritten;
        while (std::getline(input, line)) {
            if (benchmark::detail::rewrite_report_samples_dropped_line(
                    line, format, omitted_sample_count, rewritten)) {
                ++matches;
                output << rewritten << '\n';
            } else {
                output << line << '\n';
            }
        }
        output.flush();
        const bool input_complete = input.eof();
        input.close();
        output.close();
        if (!input_complete || !output.good() || matches != 1) {
            std::error_code ignored;
            std::filesystem::remove(temporary, ignored);
            set_error(error,
                "staging 报告补写失败或省略计数标记不唯一");
            return false;
        }
        if (!MoveFileExW(
                temporary.c_str(), target.c_str(),
                MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            const DWORD win32_error = GetLastError();
            std::error_code ignored;
            std::filesystem::remove(temporary, ignored);
            set_error(error, "staging 报告补写发布失败，Win32Error=" +
                              std::to_string(win32_error));
            return false;
        }
        temporary.clear();
        std::uint64_t verified = 0;
        if (!benchmark::detail::read_report_samples_dropped(
                path, format, verified, error) ||
            verified != omitted_sample_count) {
            if (error.empty()) {
                set_error(error, "staging 报告省略计数回读不一致");
            }
            return false;
        }
        error.clear();
        return true;
    } catch (const std::exception& exception) {
        set_error(error, std::string("补写 staging 报告异常: ") +
                          exception.what());
    } catch (...) {
        set_error(error, "补写 staging 报告时发生未知异常");
    }
    if (!temporary.empty()) {
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
    }
    return false;
}

bool move_benchmark_report_file(
        void*,
        const std::filesystem::path& source,
        const std::filesystem::path& target,
        std::uint32_t& win32_error) noexcept {
    if (MoveFileExW(
            source.c_str(), target.c_str(), MOVEFILE_WRITE_THROUGH)) {
        win32_error = ERROR_SUCCESS;
        return true;
    }
    win32_error = GetLastError();
    return false;
}

bool remove_benchmark_report_file(
        void*,
        const std::filesystem::path& path,
        std::error_code& error) noexcept {
    return std::filesystem::remove(path, error);
}

bool publish_benchmark_reports_impl(
        const std::string& csv_staging_path,
        const std::string& json_staging_path,
        const std::string& csv_path,
        const std::string& json_path,
        const benchmark::detail::BenchmarkReportPublishFileAdapter& adapter,
        std::string& error) noexcept {
    try {
        if (!adapter.move_file || !adapter.remove_file) {
            set_error(error, "Benchmark 报告发布 adapter 不完整");
            return false;
        }
        const auto csv_staging =
            std::filesystem::u8path(csv_staging_path);
        const auto json_staging =
            std::filesystem::u8path(json_staging_path);
        const auto csv_target = std::filesystem::u8path(csv_path);
        const auto json_target = std::filesystem::u8path(json_path);
        if (!std::filesystem::is_regular_file(csv_staging) ||
            !std::filesystem::is_regular_file(json_staging) ||
            std::filesystem::exists(csv_target) ||
            std::filesystem::exists(json_target)) {
            set_error(error, "staging 报告不完整或正式目标已存在");
            return false;
        }
        std::uint32_t win32_error = ERROR_SUCCESS;
        if (!adapter.move_file(
                adapter.context, csv_staging, csv_target, win32_error)) {
            set_error(error, "CSV 正式报告发布失败，Win32Error=" +
                              std::to_string(win32_error));
            return false;
        }
        win32_error = ERROR_SUCCESS;
        if (!adapter.move_file(
                adapter.context, json_staging, json_target, win32_error)) {
            std::error_code rollback_error;
            (void)adapter.remove_file(
                adapter.context, csv_target, rollback_error);
            set_error(error, "JSON 正式报告发布失败，Win32Error=" +
                              std::to_string(win32_error));
            if (rollback_error) {
                append_cleanup_error(
                    error, csv_path,
                    "code=" + std::to_string(rollback_error.value()) +
                        ", message=" + rollback_error.message());
            }
            return false;
        }
        error.clear();
        return true;
    } catch (const std::exception& exception) {
        set_error(error, std::string("发布正式报告异常: ") +
                          exception.what());
        return false;
    } catch (...) {
        set_error(error, "发布正式报告时发生未知异常");
        return false;
    }
}

bool BenchmarkFileTestAccess::ready_lifecycle(
        const BenchmarkOptions& options, const RuntimeSnapshot& snapshot,
        const AppConfig& config, std::string& error) noexcept {
    ReadyFileGuard ready(options.ready_file_path);
    return ready.publish(snapshot, config, options, error);
}

bool BenchmarkFileTestAccess::rewrite_retention(
        const std::string& path, ReportFileFormat format,
        std::uint64_t omitted, std::string& error) noexcept {
    return rewrite_report_samples_dropped(path, format, omitted, error);
}

void remove_benchmark_outputs(
        const std::string& csv_staging_path,
        const std::string& json_staging_path,
        const std::string& provider_profile_path,
        const std::string& provider_staging_path,
        const std::string& staging_directory,
        const std::string& provider_staging_directory,
        std::string& error) noexcept {
    const auto remove = [&](const std::string& path) noexcept {
        if (path.empty()) return;
        try {
            std::error_code cleanup_error;
            (void)std::filesystem::remove(
                std::filesystem::u8path(path), cleanup_error);
            if (cleanup_error) {
                append_cleanup_error(
                    error, path,
                    "code=" + std::to_string(cleanup_error.value()) +
                        ", message=" + cleanup_error.message());
            }
        } catch (const std::exception& exception) {
            append_cleanup_error(
                error, path, exception.what());
        } catch (...) {
            append_cleanup_error(
                error, path, "unknown exception");
        }
    };
    try {
        const std::string debug_temporary_suffix = ".tmp." +
            std::to_string(static_cast<unsigned long long>(
                GetCurrentProcessId()));
        const std::string retention_temporary_suffix =
            ".retention.tmp." +
            std::to_string(static_cast<unsigned long long>(
                GetCurrentProcessId()));
        for (const auto* staging_path : {
                 &csv_staging_path, &json_staging_path}) {
            if (staging_path->empty()) continue;
            remove(*staging_path);
            remove(*staging_path + debug_temporary_suffix);
            remove(*staging_path + retention_temporary_suffix);
        }
        remove(provider_profile_path);
        remove(provider_staging_path);
        remove(provider_staging_directory);
        // 只移除本次独占创建的空目录，不递归处理未知文件。
        remove(staging_directory);
    } catch (...) {
        append_cleanup_error(
            error, "<benchmark-outputs>",
            "cleanup sequence exception");
    }
}

bool read_report_samples_dropped(
        const std::string& path,
        benchmark::detail::ReportFileFormat format,
        std::uint64_t& value,
        std::string& error) noexcept {
    try {
        std::ifstream input(std::filesystem::u8path(path), std::ios::binary);
        if (!input) {
            set_error(error, "无法回读 staging 报告省略计数: " + path);
            return false;
        }
        const std::string_view prefix =
            format == benchmark::detail::ReportFileFormat::CSV
            ? "# report_samples_dropped,"
            : "  \"report_samples_dropped\": ";
        std::size_t matches = 0;
        std::uint64_t parsed_value = 0;
        std::string line;
        while (std::getline(input, line)) {
            if (!line.starts_with(prefix)) continue;
            std::string_view encoded(line);
            encoded.remove_prefix(prefix.size());
            if (format == benchmark::detail::ReportFileFormat::JSON) {
                if (encoded.empty() || encoded.back() != ',') {
                    set_error(error,
                        "staging JSON 省略计数行格式非法");
                    return false;
                }
                encoded.remove_suffix(1);
            }
            std::uint64_t candidate = 0;
            const auto [end, result] = std::from_chars(
                encoded.data(), encoded.data() + encoded.size(), candidate);
            if (result != std::errc{} ||
                end != encoded.data() + encoded.size()) {
                set_error(error, "staging 报告省略计数不是 uint64");
                return false;
            }
            parsed_value = candidate;
            ++matches;
        }
        if (!input.eof() || matches != 1) {
            set_error(error,
                "staging 报告必须且只能包含一条省略计数元数据");
            return false;
        }
        value = parsed_value;
        error.clear();
        return true;
    } catch (const std::exception& exception) {
        set_error(error, std::string("回读 staging 报告异常: ") +
                          exception.what());
        return false;
    } catch (...) {
        set_error(error, "回读 staging 报告时发生未知异常");
        return false;
    }
}


bool publish_benchmark_reports(
        const std::string& csv_staging_path,
        const std::string& json_staging_path,
        const std::string& csv_path,
        const std::string& json_path,
        std::string& error) noexcept {
    BenchmarkReportPublishFileAdapter adapter;
    adapter.move_file = move_benchmark_report_file;
    adapter.remove_file = remove_benchmark_report_file;
    return publish_benchmark_reports_with_adapter(
        csv_staging_path, json_staging_path,
        csv_path, json_path, adapter, error);
}

bool publish_benchmark_reports_with_adapter(
        const std::string& csv_staging_path,
        const std::string& json_staging_path,
        const std::string& csv_path,
        const std::string& json_path,
        const BenchmarkReportPublishFileAdapter& adapter,
        std::string& error) noexcept {
    if (fail_if_benchmark_stop_requested(error)) return false;
    return publish_benchmark_reports_impl(
        csv_staging_path, json_staging_path,
        csv_path, json_path, adapter, error);
}

bool finalize_report(
        DebugReport& report,
        const RuntimeSnapshot& final_snapshot,
        const DebugCoverageSummary& coverage,
        const FormalSampleSummary& formal_summary,
        std::uint64_t phase_formal_samples,
        bool performance_probes_enabled,
        CaptureBackend capture_backend,
        std::string& error) noexcept {
    if (fail_if_benchmark_stop_requested(error)) return false;
    if (!report.finalize(final_snapshot, error, &coverage)) return false;
    if (fail_if_benchmark_stop_requested(error)) return false;

    const auto& summary = report.summary();
    const std::uint64_t formal_samples =
        formal_summary.formal_sample_count;
    const std::size_t retained_samples =
        formal_summary.retained_sample_count;
    const bool probe_summary_valid = performance_probes_enabled
        ? summary.pipeline_complete.sample_count == retained_samples &&
          summary.runtime_handoff.sample_count == retained_samples &&
          (capture_backend != CaptureBackend::NDI ||
           (summary.ndi_receive_call.sample_count == retained_samples &&
            summary.ndi_video_queue_depth.sample_count > 0))
        : summary.pipeline_complete.sample_count == 0 &&
          summary.runtime_handoff.sample_count == 0 &&
          summary.ndi_receive_call.sample_count == 0 &&
          summary.ndi_video_queue_depth.sample_count == 0;
    if (phase_formal_samples == formal_samples &&
        formal_summary.successful_samples == formal_samples &&
        formal_summary.failed_samples == 0 &&
        static_cast<std::uint64_t>(retained_samples) +
                formal_summary.omitted_sample_count == formal_samples &&
        summary.sample_count == retained_samples &&
        summary.successful_samples == retained_samples &&
        summary.failed_samples == 0 &&
        summary.report_samples_dropped == 0 &&
        summary.runtime_samples_dropped == 0 &&
        summary.coverage.available &&
        summary.coverage.formal.sample_count == formal_samples &&
        probe_summary_valid) {
        return true;
    }
    set_error(error, "staging 报告汇总不符合有界留样契约");
    return false;
}

} // namespace benchmark::detail
