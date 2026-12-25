#ifndef XEN_DEBUG_DEBUG_INTERNAL_H
#define XEN_DEBUG_DEBUG_INTERNAL_H

#include "debug/debug.h"
#include "debug/session_statistics_internal.h"

#include <filesystem>
#include <sstream>
#include <string>
#include <vector>

namespace xen::debug::detail {

void set_error(std::string& output, const std::string& value) noexcept;

DebugReportSummary make_summary(
    const std::vector<RuntimePipelineSample>& samples,
    std::uint64_t report_dropped,
    std::uint64_t runtime_dropped);

std::string csv_escape(const std::string& value);
std::string json_escape(const std::string& value);
const char* bool_name(bool value) noexcept;

std::string auto_stop_metadata_json(
    const AutoStopConfig& config,
    const AutoStopSnapshot& snapshot);
std::string aim_external_motion_events_json(
    const RuntimeAimMotionEvidence& evidence);
std::string trigger_metadata_json(
    const TriggerConfig& config,
    const RuntimeSnapshot& runtime);
std::string aim_config_json(const AimConfig& config);

const char* track_state_name(TrackState state) noexcept;
const char* runtime_state_name(RuntimeState state) noexcept;
const char* capture_status_name(CaptureStatus status) noexcept;

void append_json_timing(std::ostringstream& output,
                        const char* name,
                        const DebugTimingSummary& timing,
                        bool last);
void append_csv_timing(std::ostringstream& output,
                       const char* name,
                       const DebugTimingSummary& timing);
void append_csv_queue_depth(std::ostringstream& output,
                            const DebugQueueDepthSummary& summary);
void append_csv_coverage(std::ostringstream& output,
                         const DebugCoverageSummary& coverage);
void append_json_queue_depth(std::ostringstream& output,
                             const DebugQueueDepthSummary& summary);
void append_json_coverage(std::ostringstream& output,
                          const DebugCoverageSummary& coverage);
void append_csv_snapshot(std::ostringstream& output,
                         const RuntimeSnapshot& snapshot);
void append_json_snapshot(std::ostringstream& output,
                          const RuntimeSnapshot& snapshot);

std::string path_to_utf8(const std::filesystem::path& path);
bool write_atomically(const std::string& path,
                      const std::string& content,
                      std::string& error) noexcept;
bool publish_report_pair(const std::string& csv_path,
                         const std::string& csv_content,
                         const std::string& json_path,
                         const std::string& json_content,
                         std::string& error) noexcept;

std::string serialize_debug_csv(
    const DebugReportConfig& config,
    const DebugReportSummary& summary,
    const RuntimeSnapshot& final_snapshot,
    const std::vector<RuntimePipelineSample>& samples);

std::string serialize_debug_json(
    const DebugReportConfig& config,
    const DebugReportSummary& summary,
    const RuntimeSnapshot& final_snapshot,
    const SessionStatistics& session_statistics,
    const std::vector<RuntimePipelineSample>& samples);

} // namespace xen::debug::detail

#endif // XEN_DEBUG_DEBUG_INTERNAL_H
