#include "debug/debug_internal.h"
#include "runtime/statistics_internal.h"
#include "log/log.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <sstream>

namespace {

constexpr char kAimLockMarkerSuffix[] = ".aim-lock-active";
constexpr auto kAimLockMarkerHeartbeatInterval =
    std::chrono::milliseconds(250);

} // namespace

bool debug_sample_succeeded(
        const RuntimePipelineSample& sample) noexcept {
    return runtime::detail::pipeline_sample_succeeded(sample.detection_status,
        sample.aim_status, sample.mouse_status, sample.mouse_sent);
}

DebugReport::DebugReport() {
    Log::register_module("debug", LogLevel::INFO);
}

DebugReport::~DebugReport() {
    if (active_ || aim_lock_state_active_ || aim_lock_marker_published_) {
        aim_lock_state_active_ = false;
        remove_aim_lock_marker();
    }
}

bool DebugReport::remove_aim_lock_marker() noexcept {
    if (!config_.enable_lock_marker) return true;
    try {
        if (config_.json_path.empty()) {
            aim_lock_marker_published_ = false;
            return true;
        }
        std::error_code error;
        std::filesystem::remove(
            std::filesystem::u8path(config_.json_path + kAimLockMarkerSuffix),
            error);
        if (error) {
            // 删除失败时保留 published 状态，后续 inactive 样本会有界重试；
            // 脚本侧 lease 仍会让未刷新的旧 marker 自动失效。
            aim_lock_marker_published_ = true;
            return false;
        }
        aim_lock_marker_published_ = false;
        return true;
    } catch (...) {
        aim_lock_marker_published_ = true;
        return false;
    }
}

void DebugReport::update_aim_lock_marker(
        bool aim_lock_active, std::uint64_t sequence) noexcept {
    if (!config_.enable_lock_marker) return;
    const auto now = std::chrono::steady_clock::now();
    if (!aim_lock_active) {
        const bool transition = aim_lock_state_active_;
        aim_lock_state_active_ = false;
        if (transition ||
            (aim_lock_marker_published_ &&
             (aim_lock_marker_last_write_attempt_.time_since_epoch().count() ==
                  0 ||
              now - aim_lock_marker_last_write_attempt_ >=
                  kAimLockMarkerHeartbeatInterval))) {
            aim_lock_marker_last_write_attempt_ = now;
            remove_aim_lock_marker();
        }
        return;
    }

    if (!aim_lock_state_active_) {
        aim_lock_state_active_ = true;
        ++aim_lock_activation_epoch_;
        aim_lock_marker_last_write_attempt_ = {};
    } else if (aim_lock_marker_last_write_attempt_.time_since_epoch().count() !=
                   0 &&
               now - aim_lock_marker_last_write_attempt_ <
                   kAimLockMarkerHeartbeatInterval) {
        return;
    }
    aim_lock_marker_last_write_attempt_ = now;

    try {
        // activation epoch 区分轮询间隔内发生的 false→true；heartbeat
        // 让断流后遗留文件在脚本 lease 到期后自动 fail-closed。
        std::ostringstream marker;
        marker << "{\n"
               << "  \"schema\": 2,\n"
               << "  \"session_id\": \""
               << xen::debug::detail::json_escape(config_.session_id) << "\",\n"
               << "  \"gate\": \"AIM_LOCK_ACTIVE\",\n"
               << "  \"activation_epoch\": "
               << aim_lock_activation_epoch_ << ",\n"
               << "  \"sequence\": " << sequence << "\n"
               << "}\n";
        std::string ignored_error;
        aim_lock_marker_published_ = xen::debug::detail::write_atomically(
            config_.json_path + kAimLockMarkerSuffix,
            marker.str(), ignored_error);
        if (!aim_lock_marker_published_) remove_aim_lock_marker();
    } catch (...) {
        remove_aim_lock_marker();
    }
}

bool DebugReport::start(const DebugReportConfig& config,
                        std::string& error) noexcept {
    try {
        if (config.csv_path.empty() || config.json_path.empty()) {
            xen::debug::detail::set_error(error, "Debug 报告 CSV/JSON 路径不能为空");
            return false;
        }
        if (config.max_samples == 0 || config.max_samples > 100000) {
            xen::debug::detail::set_error(error, "Debug 报告样本容量必须在 1..100000");
            return false;
        }
        if (active_ || aim_lock_state_active_ ||
            aim_lock_marker_published_) {
            aim_lock_state_active_ = false;
            remove_aim_lock_marker();
        }
        // 进入重置后任何分配失败都必须保持inactive，禁止旧聚合状态混入新会话。
        active_ = false;
        config_ = config;
        samples_.clear();
        samples_.reserve(config.max_samples);
        session_statistics_ = std::make_unique<xen::debug::detail::SessionStatistics>();
        sample_head_ = 0;
        summary_ = {};
        report_samples_dropped_ = 0;
        aim_lock_activation_epoch_ = 0;
        aim_lock_marker_last_write_attempt_ = {};
        aim_lock_state_active_ = false;
        remove_aim_lock_marker();
        last_error_.clear();
        active_ = true;
        error.clear();
        LOG_DEBUG("debug", "Debug 报告已开始: csv={}, json={}, capacity={}",
                 config_.csv_path, config_.json_path, config_.max_samples);
        return true;
    } catch (...) {
        remove_aim_lock_marker();
        active_ = false;
        xen::debug::detail::set_error(error, "Debug 报告初始化时发生未知异常");
        return false;
    }
}

void DebugReport::ingest(
        std::span<const RuntimePipelineSample> samples) noexcept {
    if (!active_) return;
    // 聚合器无分配且不抛出；即使原始留样失败，已交付的全程计数仍完整。
    for (const auto& sample : samples) session_statistics_->observe(sample);
    std::size_t retained = 0;
    try {
        for (const auto& sample : samples) {
            update_aim_lock_marker(
                sample.aim_lock_active, sample.sequence);
            if (samples_.size() == config_.max_samples) {
                samples_[sample_head_] = sample;
                sample_head_ = (sample_head_ + 1) % samples_.size();
                ++report_samples_dropped_;
            } else {
                samples_.push_back(sample);
            }
            ++retained;
        }
    } catch (...) {
        session_statistics_->record_raw_ingest_failure(samples.size() - retained);
        // 原始留样未提交的余批单列，不冒充Runtime丢样或报告正常尾窗省略。
    }
}

bool DebugReport::finalize(const RuntimeSnapshot& final_snapshot,
                           std::string& error,
                           const DebugCoverageSummary* coverage) noexcept {
    aim_lock_state_active_ = false;
    remove_aim_lock_marker();
    if (!active_) {
        xen::debug::detail::set_error(error, "Debug 报告尚未开始");
        return false;
    }
    try {
        // 汇总和序列化沿用时间序。发布失败后仍允许继续采集和重试，
        // 因而归序后立即复位，不能等发布成功才清除环索引。
        if (sample_head_ != 0) {
            std::rotate(samples_.begin(), samples_.begin() + sample_head_,
                        samples_.end());
            sample_head_ = 0;
        }
        summary_ = xen::debug::detail::make_summary(
            samples_, report_samples_dropped_,
            final_snapshot.debug_samples_dropped);
        if (coverage) summary_.coverage = *coverage;
        const std::string csv_content = xen::debug::detail::serialize_debug_csv(
            config_, summary_, final_snapshot, samples_);
        const std::string json_content = xen::debug::detail::serialize_debug_json(
            config_, summary_, final_snapshot, *session_statistics_, samples_);

        std::string publish_error;
        if (!xen::debug::detail::publish_report_pair(
                config_.csv_path, csv_content, config_.json_path, json_content,
                publish_error)) {
            xen::debug::detail::set_error(error, publish_error);
            xen::debug::detail::set_error(last_error_, publish_error);
            return false;
        }
        active_ = false;
        error.clear();
        last_error_.clear();
        LOG_DEBUG("debug", "Debug 报告已发布: samples={}, success={}, failed={}",
                 summary_.sample_count, summary_.successful_samples,
                 summary_.failed_samples);
        return true;
    } catch (const std::exception& exception) {
        xen::debug::detail::set_error(error, std::string("Debug 报告生成异常: ") +
                          exception.what());
        xen::debug::detail::set_error(last_error_, error);
        return false;
    } catch (...) {
        xen::debug::detail::set_error(error, "Debug 报告生成时发生未知异常");
        xen::debug::detail::set_error(last_error_, error);
        return false;
    }
}

bool DebugReport::active() const noexcept {
    return active_;
}

const DebugReportSummary& DebugReport::summary() const noexcept {
    return summary_;
}

std::string DebugReport::last_error() const {
    return last_error_;
}
