#ifndef XEN_CONFIG_STORE_H
#define XEN_CONFIG_STORE_H

#include "config/config.h"

#include <cstdint>
#include <string>

// 三态配置容器：显式隔离 UI 编辑草稿（draft）、已校验落盘配置（committed）与当前运行态（active）。
class ConfigStore final {
public:
    void initialize(const AppConfig& loaded) {
        draft_ = loaded;
        committed_ = loaded;
        active_ = loaded;
        draft_revision_ = 1;
        committed_revision_ = 1;
        active_revision_ = 1;
    }

    AppConfig& draft() noexcept { return draft_; }
    const AppConfig& draft() const noexcept { return draft_; }
    const AppConfig& committed() const noexcept { return committed_; }
    const AppConfig& active() const noexcept { return active_; }

    void mark_draft_modified() noexcept { ++draft_revision_; }
    std::uint64_t draft_revision() const noexcept { return draft_revision_; }
    std::uint64_t committed_revision() const noexcept { return committed_revision_; }
    std::uint64_t active_revision() const noexcept { return active_revision_; }

    bool has_uncommitted_changes() const noexcept {
        return draft_revision_ != committed_revision_;
    }
    bool has_pending_runtime_changes() const noexcept {
        return committed_revision_ != active_revision_;
    }

    // 先做全量校验，再原子落盘；失败时不污染 committed_ 与磁盘既有文件。
    bool commit_draft(const std::string& path, std::string& error,
                      bool override_diagnostics_preference = false,
                      bool diagnostics_preference = false) {
        AppConfig candidate = draft_;
        if (override_diagnostics_preference) {
            candidate.runtime.diagnostics_enabled = diagnostics_preference;
        }
        if (!validate_app_config(candidate, error)) return false;
        if (!save_app_config(path, candidate, error)) return false;
        committed_ = candidate;
        committed_revision_ = draft_revision_;
        return true;
    }

    void revert_draft() {
        draft_ = committed_;
        draft_revision_ = committed_revision_;
    }

    void activate_committed() {
        active_ = committed_;
        active_revision_ = committed_revision_;
    }

    void sync_active(const AppConfig& running) {
        active_ = running;
        active_revision_ = committed_revision_;
    }

private:
    AppConfig draft_;
    AppConfig committed_;
    AppConfig active_;
    std::uint64_t draft_revision_ = 0;
    std::uint64_t committed_revision_ = 0;
    std::uint64_t active_revision_ = 0;
};

#endif // XEN_CONFIG_STORE_H
