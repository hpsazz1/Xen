#ifndef XEN_BENCHMARK_BENCHMARK_PRIVATE_H
#define XEN_BENCHMARK_BENCHMARK_PRIVATE_H

#include "benchmark/benchmark.h"
#include "benchmark/benchmark_internal.h"
#include "runtime/runtime.h"

#include <string>
#include <string_view>

namespace benchmark::detail {

void set_error(std::string& output, const std::string& value) noexcept;
void append_cleanup_error(
    std::string& error,
    std::string_view path,
    std::string_view detail) noexcept;
bool fail_if_benchmark_stop_requested(std::string& error) noexcept;

bool validate_performance_probe_sample(
    const RuntimePipelineSample& sample,
    CaptureBackend capture_backend,
    bool probes_enabled,
    std::string& error) noexcept;

bool validate_runtime_snapshot(
    const RuntimeSnapshot& snapshot,
    const BenchmarkOptions& options,
    bool require_frame,
    std::string& error) noexcept;

bool setup_production_provider_profile(
    void* context,
    const DetectorConfig& runtime_config,
    const std::string& output_path,
    const char* expected_provider,
    std::string& error) noexcept;

bool rewrite_report_samples_dropped(
    const std::string& path,
    ReportFileFormat format,
    std::uint64_t omitted_sample_count,
    std::string& error) noexcept;

class ReadyFileGuard {
public:
    explicit ReadyFileGuard(const std::string& path) noexcept : path_(path) {}

    ReadyFileGuard(const ReadyFileGuard&) = delete;
    ReadyFileGuard& operator=(const ReadyFileGuard&) = delete;

    ~ReadyFileGuard() noexcept {
        remove();
    }

    bool publish(const RuntimeSnapshot& snapshot,
                 const AppConfig& config,
                 const BenchmarkOptions& options,
                 std::string& error) noexcept;

    void remove() noexcept;

private:
    const std::string& path_;
    bool owned_ = false;
};

} // namespace benchmark::detail

#endif // XEN_BENCHMARK_BENCHMARK_PRIVATE_H
