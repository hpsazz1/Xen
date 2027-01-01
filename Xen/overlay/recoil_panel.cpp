#include "overlay/recoil_panel.h"
#include "overlay/overlay.h"
#include "recoil/recoil_editor_job_internal.h"
#include "recoil/recoil_store.h"
#include "weapon/weapon_catalog.h"
#include "weapon/weapon_timing.h"

#include <imgui.h>
#include <misc/cpp/imgui_stdlib.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <vector>

namespace {
struct DisabledScope {
    bool disabled = false;
    explicit DisabledScope(bool value) : disabled(value) { if (disabled) ImGui::BeginDisabled(); }
    ~DisabledScope() { if (disabled) ImGui::EndDisabled(); }
};
const char* reason_text(RecoilReason reason) noexcept {
    switch (reason) {
    case RecoilReason::NONE: return "就绪";
    case RecoilReason::DISABLED: return "已关闭";
    case RecoilReason::INVALID_PROFILE: return "曲线无效";
    case RecoilReason::UNCALIBRATED: return "未确认可用";
    case RecoilReason::CONTEXT: return "等待运行条件";
    case RecoilReason::WAIT_RELEASE: return "请先松开开火键";
    case RecoilReason::RESET_UNVERIFIED: return "等待恢复确认";
    case RecoilReason::PROFILE_CHANGED: return "曲线已切换";
    case RecoilReason::RELEASED: return "已松开";
    case RecoilReason::CANCELED: return "已取消";
    case RecoilReason::LATE: return "调度超时";
    case RecoilReason::EXHAUSTED: return "弹序已结束";
    case RecoilReason::NOT_SENT: return "命令未发送";
    case RecoilReason::UNKNOWN_RECEIPT: return "设备回执未知";
    case RecoilReason::COMMAND_PENDING: return "命令等待确认";
    case RecoilReason::INVALID_TIME: return "时间异常";
    case RecoilReason::LIMIT: return "达到安全上限";
    }
    return "未知状态";
}
void help(const char* text) {
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 28.0f);
        ImGui::TextUnformatted(text);
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
}
void row(const char* label, const char* description) {
    ImGui::TableNextRow();
    ImGui::TableSetColumnIndex(0);
    ImGui::TextUnformatted(label);
    help(description);
    ImGui::TableSetColumnIndex(1);
    ImGui::SetNextItemWidth(-1);
}
bool form(const char* id) {
    if (!ImGui::BeginTable(id, 2, ImGuiTableFlags_SizingStretchProp)) return false;
    ImGui::TableSetupColumn("标签", ImGuiTableColumnFlags_WidthFixed, 150);
    ImGui::TableSetupColumn("值", ImGuiTableColumnFlags_WidthStretch);
    return true;
}
} // namespace

struct RecoilPanel::Impl {
    using Job = recoil_editor_detail::Job<std::shared_ptr<Impl>>;
    std::shared_ptr<Job> job;
    std::shared_ptr<std::atomic<bool>> job_cancellation;
    std::function<void()> pending_action;
    bool cancel_requested = false;
    bool working_copy = false;

    std::vector<RecoilStoredProfile> files;
    std::string selected_file;
    std::string manual_file;
    std::string status;
    RecoilProfile loaded_profile;
    bool loaded = false;

    weapon::TimingCatalog timing_catalog = weapon::default_timing_catalog();
    std::string timing_loaded_path, timing_path_draft, timing_status;
    std::size_t timing_selected = 0;
    bool timing_loaded = false, timing_valid = false, timing_dirty = false;

    std::shared_ptr<Impl> clone() const {
        auto copy = std::make_shared<Impl>(*this);
        copy->job.reset();
        copy->job_cancellation.reset();
        copy->pending_action = {};
        copy->cancel_requested = false;
        copy->working_copy = true;
        return copy;
    }
    void apply(Impl& next) {
        files = std::move(next.files);
        selected_file = std::move(next.selected_file);
        manual_file = std::move(next.manual_file);
        status = std::move(next.status);
        loaded_profile = std::move(next.loaded_profile);
        loaded = next.loaded;
        timing_catalog = std::move(next.timing_catalog);
        timing_loaded_path = std::move(next.timing_loaded_path);
        timing_path_draft = std::move(next.timing_path_draft);
        timing_status = std::move(next.timing_status);
        timing_selected = next.timing_selected;
        timing_loaded = next.timing_loaded;
        timing_valid = next.timing_valid;
        timing_dirty = next.timing_dirty;
    }
    void launch(std::function<void(Impl&)> work) {
        if (job) {
            pending_action = [this, work = std::move(work)]() mutable { launch(std::move(work)); };
            status = "后台任务尚未结束，等待完成后再执行新操作。";
            return;
        }
        auto copy = clone();
        cancel_requested = false;
        job_cancellation = std::make_shared<std::atomic<bool>>(false);
        job = Job::start(std::move(copy), [work = std::move(work)](std::shared_ptr<Impl>& ptr) mutable {
            if (ptr) work(*ptr);
        });
    }
    void poll() {
        if (!job || !job->ready()) return;
        const bool failed = job->failed();
        const bool canceled = cancel_requested;
        auto finished = std::move(job);
        job_cancellation.reset();
        cancel_requested = false;
        if (canceled) status = "已取消尚未开始的弹道任务。";
        else if (failed) status = "弹道后台任务失败；请检查文件或目录。";
        else apply(*finished->value);
        if (pending_action && !canceled) {
            auto next = std::move(pending_action);
            pending_action = {};
            next();
        }
    }

    void refresh(const RecoilConfig& config) {
        if (!working_copy) { launch([config](Impl& state) { state.refresh(config); }); return; }
        try {
            RecoilStore store(std::filesystem::u8path(config.profile_directory));
            if (store.list(files, status)) status = "已刷新曲线目录。";
        } catch (...) {
            status = "曲线目录无效。";
        }
    }
    void load_file(const RecoilConfig& config, const std::string& file) {
        if (!working_copy) { launch([config, file](Impl& state) { state.load_file(config, file); }); return; }
        try {
            RecoilStore store(std::filesystem::u8path(config.profile_directory));
            RecoilProfile profile;
            if (store.load(file, profile, status)) {
                selected_file = file;
                loaded_profile = std::move(profile);
                loaded = true;
                status = "已加载曲线摘要；活动索引未改变。";
            }
        } catch (...) {
            status = "曲线文件或目录无效。";
        }
    }
    void load_timing(const std::string& path) {
        if (!working_copy) { launch([path](Impl& state) { state.load_timing(path); }); return; }
        timing_loaded = true;
        timing_loaded_path = timing_path_draft = path;
        timing_valid = false;
        timing_dirty = false;
        std::error_code ec;
        const auto file = std::filesystem::u8path(path);
        const bool exists = std::filesystem::exists(file, ec);
        if (path.empty() || ec) { timing_status = "资料路径不可用，请修正路径后重新载入。"; return; }
        if (!exists) {
            timing_catalog = weapon::default_timing_catalog();
            timing_valid = true;
            timing_status = path == "cache/recoil/weapon-timing.json"
                ? "默认资料文件尚不存在，运行可直接使用33项内置实测资料；保存可生成独立资料文件。"
                : "自定义资料文件不存在，以下仅为内置草稿。必须先保存资料再启动运行，否则启动将拒绝。";
        } else {
            timing_valid = weapon::load_timing_catalog(file, timing_catalog, timing_status);
            if (timing_valid) timing_status = "已载入资料；界面编辑不会热改当前运行快照。";
        }
    }

    void settings(const RuntimeSnapshot& snapshot, AppConfig& config) {
        auto& c = config.recoil;
        if (form("recoil_settings")) {
            row("启用压枪", "在射击、GSI武器和已验证弹道匹配时补偿；启用本身不移动。");
            ImGui::Checkbox("##recoil_enabled", &c.enabled);
            row("Aim 混合模式", "开启时压枪弹序独占 Y，Aim 继续 X；结束后恢复 Aim Y。");
            ImGui::Checkbox("##recoil_mixed", &c.mixed_aim);
            row("游戏灵敏度", "与实际游戏灵敏度保持一致（须匹配弹道曲线）。");
            ImGui::InputDouble("##recoil_sensitivity", &c.sensitivity, 0, 0, "%.4f");
            row("蹲姿缩放", "按住蹲键（默认左Ctrl）按比例缩放压枪输出（小数残差守恒；默认关闭，开启前请靶场实测）。");
            ImGui::Checkbox("##recoil_crouch_scale_enabled", &c.crouch_scale_enabled);
            {
                DisabledScope crouch_disabled(!c.crouch_scale_enabled);
                row("蹲姿缩放系数", "范围 0.50～1.00，默认 0.85；对应键码在 config.ini 的 crouch_virtual_key 配置。");
                ImGui::InputDouble("##recoil_crouch_scale", &c.crouch_scale, 0.01, 0.05, "%.2f");
                if (std::isfinite(c.crouch_scale))
                    c.crouch_scale = std::clamp(c.crouch_scale, kRecoilCrouchScaleMin, kRecoilCrouchScaleMax);
                else
                    c.crouch_scale = 0.85;
            }
            ImGui::EndTable();
        }
        std::string missing;
        const auto require = [&missing](bool valid, const char* name) {
            if (!valid) { if (!missing.empty()) missing += "、"; missing += name; }
        };
        require(config.mouse.backend == MouseBackend::KMBOX_NET, "KMBOX NET 后端（设置）");
        require(config.gsi.enabled, "启用 GSI（设置 / GSI自动武器识别配置）");
        require(std::isfinite(c.sensitivity) && c.sensitivity > 0, "游戏灵敏度");
        require(!c.profile_directory.empty(), "曲线目录");
        if (!missing.empty()) ImGui::TextWrapped("配置缺项：%s。", missing.c_str());
        ImGui::TextWrapped("武器：%s（%s）", weapon::display_name(snapshot.weapon_snapshot.canonical_id).data(),
            weapon::status_name(snapshot.weapon_snapshot.status));
        if (!snapshot.recoil_profile_status.empty())
            ImGui::TextWrapped("曲线匹配：%s", snapshot.recoil_profile_status.c_str());
        if (snapshot.recoil_telemetry_available) {
            const char* detail = reason_text(snapshot.recoil.reason);
            if (snapshot.recoil.reason == RecoilReason::CONTEXT) {
                switch (snapshot.recoil.context_block) {
                case RecoilContextBlock::INPUT_UNHEALTHY: detail = "等待KMBOX原始输入监听就绪"; break;
                case RecoilContextBlock::NOT_FOCUSED: detail = "游戏不在前台"; break;
                case RecoilContextBlock::PROFILE_CONDITIONS: detail = "GSI武器、弹药或曲线匹配条件未满足"; break;
                case RecoilContextBlock::PERMISSION: detail = "物理输出许可未满足"; break;
                case RecoilContextBlock::GENERATION: detail = "上下文已更换，请松开按键后重试"; break;
                default: break;
                }
            }
            ImGui::TextWrapped("压枪状态：%s；已确认 X %.2f / Y %.2f counts", detail,
                snapshot.recoil.confirmed_x, snapshot.recoil.confirmed_y);
        } else {
            ImGui::TextUnformatted("本会话暂无压枪执行记录。");
        }
    }
    void calibration_settings(AppConfig& config) {
        auto& c = config.recoil;
        if (!ImGui::CollapsingHeader("压枪基础配置", ImGuiTreeNodeFlags_DefaultOpen)) return;
        if (form("recoil_calibration_settings")) {
            row("曲线目录", "默认使用cache/recoil/profiles；按武器读取active.json活动版本。");
            ImGui::InputText("##recoil_directory", &c.profile_directory);
            row("游戏灵敏度", "与实际游戏设置一致；启用曲线时须与曲线记录匹配。");
            ImGui::InputDouble("##recoil_sensitivity", &c.sensitivity, 0, 0, "%.4f");
            ImGui::EndTable();
        }
    }
    void connections(AppConfig& config) {
        if (!ImGui::CollapsingHeader("GSI自动武器识别配置")) return;
        auto& g = config.gsi;
        if (form("gsi_settings")) {
            row("启用GSI", "武器上下文来源，不是逐发、前台或停稳证据。");
            ImGui::Checkbox("##gsi_enabled", &g.enabled);
            row("Xen接收地址", "填写运行Xen的电脑地址；双机时为辅机IP。127.0.0.1仅适用于本机同跑。");
            ImGui::InputText("##gsi_bind", &g.bind_address);
            row("接收端口", "游戏GSI配置需指向此HTTP接收端口。");
            int port = g.port;
            if (ImGui::InputInt("##gsi_port", &port)) g.port = static_cast<std::uint16_t>(std::clamp(port, 1, 65535));
            row("游戏机IPv4", "只接受这台电脑发送的GSI；这里不是辅机地址。");
            ImGui::InputText("##gsi_peer", &g.allowed_peer_ipv4);
            row("上下文有效期 / ms", "同一源时间的重复包不续命。");
            ImGui::InputInt("##gsi_ttl", &g.ttl_ms);
            row("请求超时 / ms", "限制HTTP接收时间。");
            ImGui::InputInt("##gsi_timeout", &g.request_timeout_ms);
            ImGui::EndTable();
        }
        if (g.bind_address != "0.0.0.0" && g.bind_address != "127.0.0.1" && !g.bind_address.empty())
            ImGui::TextWrapped("游戏端GSI URI：http://%s:%u/gsi", g.bind_address.c_str(), static_cast<unsigned>(g.port));
        else
            ImGui::TextWrapped("双机使用时，游戏端URI须填写辅机实际IP，不能填写127.0.0.1或0.0.0.0。");
    }
    void profile_library(const RuntimeSnapshot& snapshot, AppConfig& config) {
        ImGui::TextWrapped("采集与标定请使用 scripts/recoil_schema3_harness.py（配合 recoil_capture_schema3.py 生成/采用/回滚）。");
        if (ImGui::Button("刷新曲线目录")) refresh(config.recoil);
        ImGui::SameLine();
        if (ImGui::Button("加载当前武器活动版本")) {
            auto lookup = config.recoil;
            const auto weapon_id = snapshot.weapon_snapshot.canonical_id;
            launch([lookup, weapon_id](Impl& state) {
                RecoilStore store(std::filesystem::u8path(lookup.profile_directory));
                auto p = store.resolve(lookup, weapon_id, state.status);
                if (p) { state.selected_file.clear(); state.loaded_profile = *p; state.loaded = true; }
            });
        }
        if (ImGui::BeginCombo("已保存版本", selected_file.empty() ? "选择磁盘版本" : selected_file.c_str())) {
            for (const auto& file : files)
                if (ImGui::Selectable(file.file.c_str(), selected_file == file.file)) load_file(config.recoil, file.file);
            ImGui::EndCombo();
        }
        ImGui::InputText("文件名", &manual_file);
        ImGui::SameLine();
        if (ImGui::Button("加载文件")) load_file(config.recoil, manual_file);
        if (!loaded) {
            ImGui::TextUnformatted("尚未加载曲线。");
            return;
        }
        ImGui::TextWrapped("武器：%s | ID：%s | r%llu | schema%u | %s",
            weapon::display_name(loaded_profile.weapon_id).data(),
            loaded_profile.id.c_str(),
            static_cast<unsigned long long>(loaded_profile.revision),
            loaded_profile.schema_version,
            loaded_profile.schema_version == 3 ? "离散事件" : "累计曲线");
        if (loaded_profile.schema_version == 3) {
            ImGui::Text("离散事件数：%zu | 灵敏度：%s",
                loaded_profile.events.size(),
                loaded_profile.calibration.sensitivity ? std::to_string(*loaded_profile.calibration.sensitivity).c_str() : "未记录");
        } else {
            ImGui::Text("累计节点数：%zu | 灵敏度：%s",
                loaded_profile.points.size(),
                loaded_profile.calibration.sensitivity ? std::to_string(*loaded_profile.calibration.sensitivity).c_str() : "未记录");
        }
        ImGui::BeginDisabled(selected_file.empty());
        if (ImGui::Button("设为该武器活动版本")) {
            const auto directory = config.recoil.profile_directory;
            launch([directory](Impl& state) {
                RecoilStore store(std::filesystem::u8path(directory));
                RecoilProfile saved;
                if (store.load(state.selected_file, saved, state.status) &&
                    store.set_active(saved.weapon_id, state.selected_file, state.status))
                    state.status = "已更新活动索引；下次新会话生效。";
            });
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button("回退该武器活动版本")) {
            const auto directory = config.recoil.profile_directory;
            launch([directory](Impl& state) {
                RecoilStore store(std::filesystem::u8path(directory));
                if (store.rollback(state.loaded_profile.weapon_id, state.status))
                    state.status = "已回退活动索引；下次新会话生效。";
            });
        }
    }
    void timing_settings(const RuntimeSnapshot& snapshot, AppConfig& config, bool can_edit) {
        if (!ImGui::CollapsingHeader("武器点射资料", ImGuiTreeNodeFlags_DefaultOpen)) return;
        if (!timing_loaded || timing_loaded_path != config.weapon_timing_file) {
            load_timing(config.weapon_timing_file);
            ImGui::TextUnformatted("正在后台载入武器资料。");
            return;
        }
        ImGui::TextWrapped("自动扳机使用共享GSI识别到的武器点射资料，独立于压枪开关。修改资料在下一次启动运行时生效。");
        ImGui::TextWrapped("当前GSI武器：%s（%s）", weapon::display_name(snapshot.weapon_snapshot.canonical_id).data(),
            weapon::status_name(snapshot.weapon_snapshot.status));
        const auto& active_timing = snapshot.trigger.context;
        if (snapshot.state == RuntimeState::RUNNING && snapshot.trigger_telemetry_available &&
            active_timing.timing_required && active_timing.timing_valid && active_timing.valid &&
            active_timing.generation != 0 && !active_timing.timing_weapon_id.empty()) {
            ImGui::TextWrapped("运行实际点射资料：%s / r%llu；按住 %dms，按下间隔 %dms。",
                weapon::display_name(active_timing.timing_weapon_id).data(),
                static_cast<unsigned long long>(active_timing.timing_catalog_revision),
                active_timing.shot_hold_ms, active_timing.fire_interval_ms);
        } else {
            ImGui::TextWrapped("运行点射资料：当前未启用或上下文无效；下方为配置草稿。");
        }
        {
            DisabledScope disabled(!can_edit);
            if (form("weapon_timing_settings")) {
                row("资料文件", "回车应用路径并加载资料；损坏文件不静默回退。");
                if (ImGui::InputText("##weapon_timing_file", &timing_path_draft, ImGuiInputTextFlags_EnterReturnsTrue)) {
                    config.weapon_timing_file = timing_path_draft;
                    load_timing(config.weapon_timing_file);
                }
                ImGui::EndTable();
            }
            if (ImGui::Button("重新载入武器资料")) load_timing(config.weapon_timing_file);
        }
        if (!timing_status.empty()) ImGui::TextWrapped("%s", timing_status.c_str());
        if (!timing_valid) return;
        ImGui::Text("资料版本：%llu；来源：%s%s", static_cast<unsigned long long>(timing_catalog.revision),
            weapon::timing_catalog_source().data(), timing_dirty ? "；有未保存编辑" : "");
        if (ImGui::BeginCombo("查看/编辑武器", weapon::display_name(timing_catalog.profiles[timing_selected].canonical_id).data())) {
            for (std::size_t i = 0; i < timing_catalog.profiles.size(); ++i)
                if (ImGui::Selectable(weapon::display_name(timing_catalog.profiles[i].canonical_id).data(), timing_selected == i))
                    timing_selected = i;
            ImGui::EndCombo();
        }
        auto& profile = timing_catalog.profiles[timing_selected];
        {
            DisabledScope disabled(!can_edit);
            if (form("weapon_timing_profile")) {
                row("按住时长 / ms", "范围1至500ms。");
                timing_dirty |= ImGui::InputInt("##weapon_timing_hold", &profile.shot_hold_ms);
                row("按下间隔 / ms", "须大于按住时长且不超过2000ms。");
                timing_dirty |= ImGui::InputInt("##weapon_timing_interval", &profile.fire_interval_ms);
                ImGui::EndTable();
            }
            const bool valid = weapon::valid_timing_catalog(timing_catalog);
            if (!valid) ImGui::TextWrapped("参数无效：按住须为1至500ms，间隔须大于按住且不超过2000ms。");
            DisabledScope invalid(!valid || timing_catalog.revision == std::numeric_limits<std::uint64_t>::max());
            if (ImGui::Button("保存武器点射资料")) {
                auto saved = timing_catalog;
                ++saved.revision;
                const auto path = config.weapon_timing_file;
                launch([saved, path](Impl& state) {
                    if (weapon::save_timing_catalog(std::filesystem::u8path(path), saved, state.timing_status)) {
                        state.timing_catalog = saved;
                        state.timing_dirty = false;
                        state.timing_status = "资料已原子保存；下次启动运行读取新版本。";
                    }
                });
            }
        }
    }
};

RecoilPanel::RecoilPanel() : impl_(std::make_unique<Impl>()) {}
RecoilPanel::~RecoilPanel() = default;
void RecoilPanel::poll() noexcept {
    try { impl_->poll(); }
    catch (...) { impl_->status = "后台结果应用失败；请重新加载已保存资料。"; }
}
bool RecoilPanel::busy() const noexcept { return impl_->job || impl_->pending_action; }
void RecoilPanel::request_cancel() noexcept {
    if (impl_->job_cancellation) impl_->job_cancellation->store(true);
    if (impl_->pending_action) {
        impl_->pending_action = {};
        impl_->status = "已取消尚未开始的弹道任务。";
        return;
    }
    if (!impl_->job) return;
    impl_->cancel_requested = true;
    impl_->job->cancel();
}
void RecoilPanel::render(const RuntimeSnapshot& snapshot, AppConfig& config, bool can_edit) noexcept {
    try {
        poll();
        if (busy()) { ImGui::TextUnformatted("弹道任务正在后台处理；完成后可继续编辑。"); return; }
        DisabledScope disabled(!can_edit || busy());
        impl_->settings(snapshot, config);
        if (!snapshot.recoil_archive.error.empty())
            ImGui::TextWrapped("射击归档异常：%s；详细状态见调试 / 运行诊断。", snapshot.recoil_archive.error.c_str());
        if (!impl_->status.empty()) ImGui::TextWrapped("%s", impl_->status.c_str());
    } catch (...) { impl_->status = "弹道面板操作失败；请检查文件与数据。"; }
}
void RecoilPanel::render_connections(AppConfig& config, bool can_edit) noexcept {
    try {
        DisabledScope disabled(!can_edit);
        impl_->connections(config);
    } catch (...) { impl_->status = "GSI配置面板操作失败。"; }
}
void RecoilPanel::render_diagnostics(const RuntimeSnapshot& snapshot) noexcept {
    try {
        const auto& a = snapshot.recoil_archive;
        if (a.acquisition_run_id.empty()) {
            ImGui::TextUnformatted("本会话暂无射击归档。");
            return;
        }
        ImGui::TextWrapped("射击归档：%s；完整 %llu / 不完整 %llu；%s", a.available ? "可用" : "不可用",
            static_cast<unsigned long long>(a.complete_batches),
            static_cast<unsigned long long>(a.incomplete_batches), a.directory.c_str());
        if (!a.error.empty()) ImGui::TextWrapped("归档错误：%s", a.error.c_str());
    } catch (...) { impl_->status = "射击归档状态显示失败。"; }
}
void RecoilPanel::render_tools(const RuntimeSnapshot& snapshot, AppConfig& config, bool can_edit,
    OverlayActions& actions, const debug_session::Snapshot*) noexcept {
    try {
        poll();
        ImGui::TextUnformatted("弹道工具与射击归档");
        if (busy()) {
            if (actions.debug_action == debug_session::Action::CANCEL) request_cancel();
            ImGui::TextUnformatted("正在后台处理文件；完成后退出。");
            if (ImGui::Button("请求取消弹道任务")) request_cancel();
            return;
        }
        {
            DisabledScope disabled(!can_edit || busy());
            const auto prior_sensitivity = config.recoil.sensitivity;
            const auto prior_directory = config.recoil.profile_directory;
            impl_->calibration_settings(config);
            if (prior_sensitivity != config.recoil.sensitivity || prior_directory != config.recoil.profile_directory)
                actions.debug_plan_edited = true;
            if (ImGui::CollapsingHeader("曲线库与活动版本", ImGuiTreeNodeFlags_DefaultOpen))
                impl_->profile_library(snapshot, config);
            impl_->timing_settings(snapshot, config, can_edit);
        }
        if (!impl_->status.empty()) ImGui::TextWrapped("%s", impl_->status.c_str());
    } catch (...) { impl_->status = "弹道工具操作失败；请检查文件与数据。"; }
}
