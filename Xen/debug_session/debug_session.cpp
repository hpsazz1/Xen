#include "debug_session/debug_session_internal.h"

#include <chrono>
#include <limits>
#include <stdexcept>
#include <thread>

namespace debug_session {
namespace {
using namespace auto_stop_probe_detail;
using namespace debug_session::detail;
using namespace std::chrono_literals;
} // namespace

Session::Session() : impl_(std::make_unique<Impl>()) { Log::register_module("debug_session",LogLevel::INFO); }
Session::~Session() {
    impl_->canceled = true;
    if (impl_->worker.valid()) impl_->worker.wait();
    impl_->hud.store(nullptr);
}
std::shared_ptr<const Snapshot> Session::snapshot() const noexcept { return impl_->view.load(); }
bool Session::busy() const noexcept {
    if (impl_->voice_load.valid()) return true;
    if (impl_->busy()) return true;
    if (!impl_->shutting_down) return false;
    std::lock_guard lock(impl_->hud_mutex);
    return static_cast<bool>(impl_->hud.load());
}
void Session::poll() noexcept {
    try {
        impl_->check_posture_cleanup();
        if (impl_->shutting_down) finish_voice(Context{},false);
        if (impl_->worker.valid() && impl_->worker.wait_for(0ms) == std::future_status::ready) impl_->worker.get();
        {
            std::lock_guard lock(impl_->hud_mutex);
            if (auto hud = impl_->hud.load()) {
                const auto close_sequence = hud->close_sequence();
                if (close_sequence != impl_->observed_hud_close_sequence) {
                    impl_->observed_hud_close_sequence = close_sequence;
                    if (snapshot()->busy) impl_->canceled = true;
                }
                if (hud->closed()) impl_->hud_requested = false;
                const bool requested = impl_->hud_requested.load();
                const bool visible = hud->visible();
                const std::string feedback = hud->failed() ? "HUD窗口创建或显示失败；显示故障不替代设备执行结果" :
                    hud->closed() ? "HUD已关闭；运行中的任务正在响应停止请求" : visible ? "HUD已显示；结束后保留" :
                    requested ? "正在显示HUD" : "HUD已隐藏；隐藏不会停止任务";
                if (snapshot()->hud_visible != visible || snapshot()->hud_requested != requested || snapshot()->hud_message != feedback)
                    impl_->update([&](Snapshot& s) { s.hud_visible = visible; s.hud_requested = requested; s.hud_message = feedback; });
                if (snapshot()->busy && hud->task_active())
                    if (auto live = hud->latest_analysis(); live && live != snapshot()->live)
                        impl_->update([&](Snapshot& s) { s.live = live; });
            }
        }
        if (impl_->shutting_down && !impl_->busy() && impl_->hud.load()) {
            impl_->launch(State::STOPPING,false,[this] {
                impl_->replace_hud();
                impl_->update([](Snapshot& s) { s.state = State::CANCELED; s.hud_visible = false; s.message = "后台资源已回收"; });
            });
        }
    } catch (...) {}
}
void Session::set_theme(UiTheme theme) noexcept {
    impl_->hud_theme = theme;
    std::lock_guard lock(impl_->hud_mutex);
    if (auto hud = impl_->hud.load()) hud->set_theme(theme);
}
void Session::request_shutdown() noexcept { impl_->shutting_down = true; cancel("应用关闭，正在清理"); poll(); }
void Session::cancel(const std::string& reason) noexcept {
    impl_->canceled = true;
    invalidate_repeat("测试模板已取消：" + reason);
    try {
        impl_->update([&](Snapshot& s) {
            if (s.busy) { s.state = State::STOPPING; s.message = reason; }
            else if (s.state == State::PREPARED) { s.state = State::CANCELED; s.prepared_id.clear(); s.message = "准备已取消"; }
        });
    } catch (...) {}
}

void Session::invalidate_repeat(const std::string& reason) noexcept {
    try { impl_->invalidate_repeat(reason); } catch (...) {}
}
bool Session::repeat(const Context& context) noexcept { return run_repeat(context,true); }
bool Session::run_repeat(const Context& context, bool keyboard_trigger) noexcept {
    try {
        const auto reject = [&](const char* message) {
            impl_->update([&](Snapshot& s) { s.message = message; }); return false;
        };
        if (impl_->shutting_down) return reject("应用正在关闭，快捷键测试未执行");
        if (busy()) return reject("已有调试任务正在执行，本次快捷键忽略，不排队");
        if (snapshot()->movement_voice_selected && (!context.map.valid ||
            context.map.context_epoch != snapshot()->movement_voice_epoch))
            return reject("语音方案地图已失效，请重新选择");
        if (keyboard_trigger && !context.config.keyboard.debug_test_enabled) return reject("调试测试快捷键开关未启用");
        const auto source = impl_->repeat_plan.load();
        if (!keyboard_trigger && (!source || !timeline_mode(source->request.mode) || !snapshot()->movement_test_enabled ||
            snapshot()->movement_test_mode != source->request.mode))
            return reject("请先启用当前页面测试并修正参数");
        if (!source || source->repeat_revision != impl_->repeat_revision.load() || !physical_mode(source->request.mode)) {
            const auto current=snapshot();
            // 无许可重按不能覆盖上组失败；保留原始原因供用户决定如何重新准备。
            if(current->state==State::FAILED || current->state==State::CLEANUP_UNKNOWN ||
                current->state==State::CANCELED) return false;
            if(current->state==State::COMPLETED && current->result &&
                current->result->value("mode",std::string{})=="capture" &&
                !current->result->value("candidate_path",std::string{}).empty())
                return reject("初始候选已生成；请回压枪页核对并保存候选，再测试或推进阶段，无需重复采集");
            if (!current->repeat_unavailable_reason.empty())
                return reject(current->repeat_unavailable_reason.c_str());
            return reject("没有有效测试模板，请先在调试页重新准备");
        }
        admit(context,source->request.mode);
        if (snapshot()->cleanup_unknown || context.device != source->context.device)
            return reject("设备或清理状态变化，请重新准备");
        if (!context.config.mouse.allow_send_input || !source->context.config.mouse.allow_send_input)
            return reject("设置中的物理输出未允许，请保存后重新准备");
        if ((recoil_mode(source->request.mode) || timeline_mode(source->request.mode)) &&
            (context.config.keyboard.debug_test_virtual_keys != source->context.config.keyboard.debug_test_virtual_keys ||
             context.config.keyboard.emergency_virtual_keys != source->context.config.keyboard.emergency_virtual_keys))
            return reject("测试键或紧急停止键已改变，请重新准备");
        auto work = *source;
        if (work.request.mode == Mode::GRENADE_TEST) work.context=context;
        if (work.request.mode == Mode::GRENADE_TEST) impl_->invalidate_grenade("本次人工投掷消耗旧对齐结果");
        if(single_use_recoil_mode(work.request.mode))invalidate_repeat("本次标定或采集许可已使用，请完成本组后重新准备");
        impl_->prepared.reset();
        const bool retain_grenade = work.request.mode == Mode::GRENADE_TEST;
        return impl_->launch(State::RUNNING,true,[this,work = std::move(work),keyboard_trigger]() mutable {
            std::shared_ptr<RuntimeGrenadeControl> control;
            if (work.request.mode==Mode::GRENADE_TEST) {
                control=borrow_grenade_control(work.context,impl_->canceled);
                if (control) work.context.output_permitted=[control]{return control->valid();};
            }
            work.directory = new_directory(work.request.output_root);
            const auto parent_id = work.id;
            work.id = work.directory.filename().string();
            write_document(work.directory / "prepare.json",{{"schema_version",1},{"prepared_id",work.id},
                {"repeat_of",parent_id},{"trigger",keyboard_trigger ? "USER_HOTKEY" : "USER_BUTTON"},{"code_identity",code_identity()},
                {"plan",work.plan},{"sampling",work.sampling},{"physical_output",true}});
            write_document(work.directory / timeline_report(work.request.mode),work.plan);
            write_document(work.directory / "sampling-settings.json",work.sampling);
            impl_->update([&](Snapshot& s) { s.prepared_id = work.id; s.report_directory = work.directory.string(); });
            try {
                impl_->run(work,true,physical_confirmation());
                if (control && snapshot()->cleanup_unknown) control->finish(false);
            } catch (const DebugRunFailure& error) {
                if (control && !error.output_not_started && !error.cleanup_confirmed) control->finish(false);
                throw;
            } catch (...) { if (control) control->finish(false);throw; }
        },retain_grenade);
    } catch (const std::exception& error) {
        try { impl_->update([&](Snapshot& s) { s.message = error.what(); }); } catch (...) {}
        return false;
    } catch (...) { return false; }
}

bool Session::dispatch(Action action, const Request& request, const Context& context,
    const std::string& prepared_id, bool allow_physical_output, const std::string& confirmation) noexcept {
    try {
        if (action == Action::CANCEL) { cancel(); return true; }
        if (action == Action::STOP_MOVEMENT_RECORDING) {
            if (!snapshot()->movement_recording) return false;
            impl_->movement_record_stop=true; return true;
        }
        if (action == Action::SHOW_HUD || action == Action::HIDE_HUD) {
            if (impl_->shutting_down) return false;
            const bool desired = action == Action::SHOW_HUD;
            impl_->hud_requested = desired;
            set_theme(context.config.ui.theme);
            if (desired) impl_->ensure_hud()->set_visible(true);
            else { std::lock_guard lock(impl_->hud_mutex); if (auto hud = impl_->hud.load()) hud->set_visible(false); }
            impl_->update([&](Snapshot& s) { s.hud_requested = desired;
                s.hud_message = desired ? "正在显示HUD；显示不会连接设备或开始任务" : "HUD已隐藏；任务继续"; });
            return true;
        }
        const auto reject = [&](const char* message) {
            impl_->update([&](Snapshot& s) { s.message = message; }); return false;
        };
        if (action == Action::NONE) return false;
        if (impl_->shutting_down || busy()) return reject("已有任务执行或正在关闭，本次请求未执行");
        poll();
        if (action == Action::START_MOVEMENT_RECORDING) {
            if (request.mode!=Mode::MOVEMENT_TEST || request.movement_record_motion_mode<0 || request.movement_record_motion_mode>2)
                return reject("身法录制参数无效");
            if (!context.input_recording_idle || !context.device || !context.device->output_owner_exclusive() ||
                context.config.mouse.backend!=MouseBackend::KMBOX_NET ||
                (context.device->status()!=MouseStatus::READY && context.device->status()!=MouseStatus::DISABLED))
                return reject("请连接KMBOX NET并结束其他输入录制");
            invalidate_repeat("身法录制中，回放测试已关闭");
            impl_->prepared.reset(); impl_->movement_record_stop=false;
            return impl_->launch(State::RUNNING,false,[this,request,context]{impl_->record_movement(request,context);});
        }
        if (action == Action::ENABLE_MOVEMENT_TEST) {
            if (!timeline_mode(request.mode)) return reject("只有身法或道具页面可以启用动作测试");
            admit(context,request.mode);
            if (snapshot()->cleanup_unknown || !context.config.mouse.allow_send_input)
                return reject("设备清理未确认或设置中的物理输出未允许");
            invalidate_repeat("已切换测试执行域");
            impl_->prepared.reset(); impl_->movement_binding = context;
            impl_->update([&](Snapshot& s) { s.movement_test_enabled = true; s.movement_test_mode = request.mode; });
            update_movement_draft(request,context);
            if (request.mode == Mode::GRENADE_TEST && context.config.keyboard.grenade_assist_enabled &&
                !snapshot()->grenade_selected_path.empty())
                impl_->guidance("selected","请按站位图定位，拿出道具后对齐",snapshot()->grenade_selected_path);
            return true;
        }
        if (action == Action::RUN_MOVEMENT_TEST) {
            if (snapshot()->movement_test_mode != request.mode) return reject("请先启用本页测试；另一页仍持有F11");
            if (!update_movement_draft(request,context)) return reject("请启用当前页面测试并修正草稿");
            return run_repeat(context,false);
        }
        if (action == Action::START) {
            if (!impl_->prepared || snapshot()->state != State::PREPARED || prepared_id != impl_->prepared->id)
                return reject("准备身份已失效，请重新准备后启动");
            auto work = *impl_->prepared;
            const bool physical = physical_mode(work.request.mode);
            if (snapshot()->cleanup_unknown && uses_device(work.request.mode)) return reject("设备清理未知，不能启动新任务");
            admit(context,work.request.mode);
            if (uses_device(work.request.mode) && context.device != work.context.device) return reject("设备连接已改变，请重新准备");
            if (physical && (!allow_physical_output || confirmation != physical_confirmation())) return reject("请勾选允许本次真实物理输出后点击启动");
            if (physical && (!work.context.config.mouse.allow_send_input || !context.config.mouse.allow_send_input)) return reject("设置中的物理输出未允许，请保存后重新准备");
            if (!physical && (allow_physical_output || !confirmation.empty())) return reject("离线及录制任务不接受物理输出授权");
            if(single_use_recoil_mode(work.request.mode))invalidate_repeat("本次标定或采集许可已使用，请完成本组后重新准备");
            impl_->prepared.reset();
            return impl_->launch(State::RUNNING,physical,[this,work,allow_physical_output,confirmation] {
                impl_->run(work,allow_physical_output,confirmation);
            });
        }
        if (snapshot()->cleanup_unknown && uses_device(request.mode)) return false;
        const bool movement_document = timeline_mode(request.mode) &&
            (action == Action::LIST_MOVEMENT_PLANS || action == Action::LOAD_PLAN ||
             action == Action::SAVE_PLAN || action == Action::DELETE_PLAN || action == Action::VALIDATE);
        if (action == Action::DELETE_PLAN) {
            if (request.mode != Mode::GRENADE_TEST || request.load_path.empty() ||
                request.load_path != snapshot()->grenade_selected_path)
                return reject("请先载入要删除的已保存道具方案");
            if (snapshot()->movement_test_mode == Mode::GRENADE_TEST)
                impl_->invalidate_repeat("当前道具正在归档，旧测试和蹲姿已取消");
            else impl_->invalidate_grenade("当前道具正在归档");
        }
        if (!movement_document) {
            impl_->prepared.reset();
            invalidate_repeat("新任务正在准备；旧测试模板已失效");
        } else if (action == Action::LOAD_PLAN && snapshot()->movement_test_mode == request.mode) {
            // 载入期间不留旧参数兜底；页面接收载入草稿后更新下一次测试。
            ++impl_->repeat_revision; impl_->repeat_plan.store(nullptr);
            if (request.mode == Mode::GRENADE_TEST) impl_->invalidate_grenade("正在载入新的道具方案");
            impl_->update([](Snapshot& s) { s.repeat_ready = false; s.repeat_unavailable_reason = "等待载入当前方案"; });
        }
        const auto repeat_revision = impl_->repeat_revision.load();
        if (timeline_mode(request.mode) && action == Action::SAVE_PLAN) {
            if (request.mode==Mode::GRENADE_TEST && request.grenade_update_selected && !request.movement_save_as &&
                (request.load_path.empty() || request.load_path!=snapshot()->grenade_selected_path))
                return reject("请先载入要更新的道具，再点更新当前道具");
            const auto current = request_plan(request);
            impl_->update([&](Snapshot& s) { current_plan(s,request.mode) = current; });
            if (request.mode == Mode::GRENADE_TEST) impl_->invalidate_grenade("道具保存后请重新对齐");
        }
        const auto grenade_epoch = impl_->grenade_epoch.load();
        impl_->update([](Snapshot& s) { s.prepared_id.clear(); });
        return impl_->launch(State::WORKING,false,[this,action,request,context,repeat_revision,grenade_epoch] {
            const auto refresh_movement_library = [&](const std::string& selected) {
                const auto entries = detail::list_movement_plans(timeline_library_root(request),request.output_root);
                impl_->update([&](Snapshot& s) {
                    auto& catalog = request.mode == Mode::GRENADE_TEST ? s.grenade_saved_plans : s.movement_saved_plans;
                    auto& path = request.mode == Mode::GRENADE_TEST ? s.grenade_selected_path : s.movement_selected_path;
                    auto& revision = request.mode == Mode::GRENADE_TEST ? s.grenade_catalog_revision : s.movement_catalog_revision;
                    catalog.clear();
                    for (const auto& entry : entries) catalog.push_back({entry.path,entry.name,entry.map,entry.voice_command,entry.raw_name});
                    path = selected; ++revision;
                });
            };
            if (timeline_mode(request.mode) && action == Action::LIST_MOVEMENT_PLANS) {
                refresh_movement_library(request.load_path);
                impl_->update([&](Snapshot& s) { s.state = State::COMPLETED; s.message = std::string("已刷新") + timeline_name(request.mode) + "方案列表"; });
                return;
            }
            if (action == Action::DELETE_PLAN) {
                std::string backup;
                try { backup = detail::archive_movement_plan(request.load_path,timeline_library_root(request)); }
                catch (const std::exception& error) {
                    impl_->update([&](Snapshot& s) {
                        // 文档归档失败不撤销另一页的测试许可；沿用保存失败的非物理反馈语义。
                        s.state = s.cleanup_unknown ? State::CLEANUP_UNKNOWN : State::COMPLETED;
                        s.message = error.what();
                    });
                    return;
                }
                refresh_movement_library({});
                movement::timeline::Plan reset;
                reset.name = "新道具方案";
                if (context.map.valid) {
                    reset.map = context.map.map_name;
                    if (context.map.local_team != weapon::Team::UNKNOWN)
                        reset.team = weapon::team_name(context.map.local_team);
                }
                movement::timeline::Action button; button.kind = movement::timeline::ActionKind::BUTTON;
                button.duration_ms = 1000; reset.actions.push_back(button);
                const auto draft = movement::timeline::plan_json(reset);
                impl_->update([&](Snapshot& s) {
                    s.grenade_current = draft; s.grenade_baseline = nullptr;
                    publish_loaded_plan(s,Mode::GRENADE_TEST,draft);
                    s.grenade_guidance_state = "hidden";
                    s.grenade_guidance_plan_id.clear(); s.grenade_guidance_reference_id.clear();
                    s.state = s.cleanup_unknown ? State::CLEANUP_UNKNOWN : State::COMPLETED;
                    s.message = "道具已删除并可恢复保留于：" + backup;
                    if (s.cleanup_unknown) s.message += "；蹲姿释放未确认，其他输出保持暂停";
                });
                return;
            }
            if (timeline_mode(request.mode) && action == Action::SAVE_PLAN) {
                const auto plan = request_plan(request);
                std::string path;
                try { path = detail::save_movement_plan(plan,request.load_path,request.movement_save_as,
                    timeline_library_root(request),request.mode==Mode::GRENADE_TEST && !request.grenade_update_selected); }
                catch (const std::exception& error) {
                    impl_->update([&](Snapshot& s) { s.state = State::COMPLETED; s.message = error.what(); });
                    return;
                }
                std::error_code comparison_error;
                const bool updated=!request.load_path.empty() && std::filesystem::equivalent(
                    std::filesystem::u8path(path),std::filesystem::u8path(request.load_path),comparison_error);
                refresh_movement_library(path);
                impl_->update([&](Snapshot& s) { baseline_plan(s,request.mode) = plan;
                    s.state = State::COMPLETED; s.message = std::string(timeline_name(request.mode)) +
                        (request.mode==Mode::GRENADE_TEST ? (updated?"方案已更新":"方案已新建") : "方案已保存") +
                        "，可从下拉框重新选择"; });
                if (request.mode == Mode::GRENADE_TEST && snapshot()->movement_test_enabled &&
                    snapshot()->movement_test_mode == request.mode) {
                    impl_->guidance("selected","方案已保存，请核对参考图是否匹配当前版本",path,grenade_epoch);
                }
                return;
            }
            if (action == Action::SAVE_WEAPON_TIMING) {
                auto catalog = weapon::default_timing_catalog();
                std::string error;
                const auto& configured_path = context.config.weapon_timing_file;
                const auto path = std::filesystem::u8path(configured_path);
                const bool default_missing = configured_path == "cache/recoil/weapon-timing.json" && !std::filesystem::exists(path);
                if (!default_missing && !weapon::load_timing_catalog(path,catalog,error))
                    throw std::runtime_error("保存前读取共享武器资料失败：" + error);
                const auto* selected = weapon::find_timing(catalog,request.weapon_id);
                if (!selected) throw std::runtime_error("未选择有效武器，未保存");
                if (!selected->enabled) throw std::runtime_error("所选武器已禁用，未保存");
                if (catalog.revision == (std::numeric_limits<std::uint64_t>::max)())
                    throw std::runtime_error("武器资料版本已达上限，未保存");
                // 每次从磁盘最新目录修改两字段，避免旧UI快照覆盖其他武器的修改。
                auto& profile = catalog.profiles[static_cast<std::size_t>(selected - catalog.profiles.data())];
                profile.shot_hold_ms = request.shot_hold_ms;
                profile.fire_interval_ms = request.fire_interval_ms;
                if (!weapon::valid_timing_catalog(catalog))
                    throw std::runtime_error("点射按住须为1–500ms，射击间隔须大于按住且不超过2000ms，未保存");
                ++catalog.revision;
                if (!weapon::save_timing_catalog(path,catalog,error)) throw std::runtime_error(error);
                impl_->update([&](Snapshot& s) { s.timing_catalog = catalog; s.timing_catalog_valid = true;
                    s.state = State::COMPLETED; s.message = "所选武器的点射按住和射击间隔已保存；请重新准备测试"; });
                return;
            }
            if (action == Action::LOAD_WEAPON_TIMING) {
                auto catalog = weapon::default_timing_catalog();
                std::string error;
                auto path = std::filesystem::u8path(request.load_path);
                const bool default_missing = request.load_path == "cache/recoil/weapon-timing.json" && !std::filesystem::exists(path);
                if (!default_missing && !weapon::load_timing_catalog(path,catalog,error)) throw std::runtime_error("点射资料读取失败");
                impl_->update([&](Snapshot& s) { s.timing_catalog = catalog; s.timing_catalog_valid = true;
                    s.state = State::COMPLETED; s.message = "共享资料已载入；带入草稿不会热改生产配置"; });
                return;
            }
            if (action == Action::LOAD_PLAN || action == Action::LOAD_SAMPLING || action == Action::LOAD_FIRE_SETTINGS) {
                const auto document = read_document(std::filesystem::u8path(request.load_path),
                    timeline_mode(request.mode) ? 16*1024*1024 : kDocumentLimit);
                const auto value = action == Action::LOAD_SAMPLING ? sampling_settings_json(parse_sampling_settings(document)) :
                    action == Action::LOAD_FIRE_SETTINGS ? make_fire_test_plan(document) :
                    timeline_mode(request.mode) ? request_plan([&] { auto r=request; r.plan_text=document.dump(); return r; }()) : validate_debug_plan(document);
                impl_->update([&](Snapshot& s) { if (action == Action::LOAD_SAMPLING) s.sampling = value; else s.plan = value;
                    if (action == Action::LOAD_SAMPLING) { s.draft_sampling = value; ++s.draft_sampling_revision; }
                    else { s.draft_plan = value; s.draft_plan_mode = action == Action::LOAD_FIRE_SETTINGS ? Mode::FIRE_TEST :
                        timeline_mode(request.mode) ? request.mode : Mode::COUNTERPULSE;
                        ++s.draft_plan_revision;
                        if (timeline_mode(request.mode)) publish_loaded_plan(s,request.mode,value);
                    }
                    s.state = State::COMPLETED; s.message = "文档已载入，请检查草稿并重新准备"; });
                if (timeline_mode(request.mode)) {
                    impl_->update([&](Snapshot& s) { baseline_plan(s,request.mode) = value; current_plan(s,request.mode) = value;
                        if (s.movement_test_mode == request.mode) s.movement_voice_selected = false; });
                    auto loaded = request; loaded.plan_text = value.dump();
                    update_movement_draft(loaded,context,false);
                    refresh_movement_library(request.load_path);
                    if (request.mode == Mode::GRENADE_TEST && snapshot()->movement_test_enabled &&
                        snapshot()->movement_test_mode == request.mode && !impl_->canceled.load())
                        impl_->guidance("selected","请按站位图定位，拿出道具后对齐",request.load_path,grenade_epoch);
                    impl_->update([&](Snapshot& s) { s.message = std::string(timeline_name(request.mode)) + "方案已载入，修改后可直接测试或保存"; });
                }
                return;
            }
            auto effective = request;
            if (action == Action::DERIVE_DEFAULTS) effective.mode = Mode::DERIVE_DEFAULTS;
            if (action == Action::DERIVE_PLAN) effective.mode = Mode::DERIVE_PLAN;
            if (action == Action::REEVALUATE && physical_mode(effective.mode)) throw std::runtime_error("离线重评拒绝物理模式");
            if (recoil_mode(effective.mode)) {
                throw std::runtime_error("旧墙面标定与调试流程已退役，请使用 recoil_schema3_harness.py");
            }
            auto plan = request_plan(effective);
            const auto sampling = request_sampling(effective);
            impl_->update([&](Snapshot& s) { s.plan = plan; s.sampling = sampling; s.result.reset(); });
            if (impl_->canceled) { impl_->update([](Snapshot& s) { s.state = State::CANCELED; }); return; }
            if (action == Action::VALIDATE) {
                impl_->update([](Snapshot& s) { s.state = State::COMPLETED; s.message = "参数校验通过；未创建或启动实际测试"; });
                return;
            }
            const auto directory = new_directory(effective.output_root);
            Impl::Prepared work{effective,context,plan,sampling,directory.filename().string(),directory};
            work.repeat_revision = repeat_revision;
            Json task{{"schema_version",1},{"prepared_id",work.id},{"plan",plan},{"sampling",sampling},
                {"code_identity",code_identity()},
                {"parent_run",effective.input_path},{"physical_output",false},{"state","PREPARED_NOT_LAUNCHED"}};
            write_document(directory / "prepare.json",task);
            if (!plan.empty()) write_document(directory / timeline_report(effective.mode),plan);
            write_document(directory / "sampling-settings.json",sampling);
            impl_->update([&](Snapshot& s) { s.report_directory = directory.string(); });
            if (action == Action::SAVE_PLAN) {
                impl_->update([](Snapshot& s) { s.state = State::COMPLETED; s.message = "计划已保存到独立目录"; }); return;
            }
            if (action == Action::PREPARE) {
                // Prepare不探测网络、不发送命令，只冻结已有连接与配置身份。
                if (effective.recording_duration_ms < 1000 || effective.recording_duration_ms > 120000 || effective.candidate_index < 0)
                    throw std::runtime_error("记录时长或候选索引越界");
                impl_->prepared = work;
                std::string admission;
                if (uses_device(effective.mode)) {
                    try { admit(context,effective.mode);
                        if (physical_mode(effective.mode) && !context.config.mouse.allow_send_input)
                            admission = "设置中的物理输出未允许，请保存后重新准备";
                    } catch (const std::exception& error) { admission = error.what(); }
                }
                if (!impl_->canceled && repeat_revision == impl_->repeat_revision.load() && physical_mode(effective.mode) && admission.empty())
                    impl_->repeat_plan.store(std::make_shared<const Impl::Prepared>(work));
                impl_->update([&](Snapshot& s) { s.state = State::PREPARED; s.prepared_id = work.id;
                    s.repeat_ready = repeat_revision == impl_->repeat_revision.load() && static_cast<bool>(impl_->repeat_plan.load());
                    if (s.repeat_ready) s.repeat_unavailable_reason.clear();
                    else if (repeat_revision == impl_->repeat_revision.load() && !impl_->canceled)
                        s.repeat_unavailable_reason = admission.empty() ? "当前为离线计划，不提供物理测试快捷键模板" : admission;
                    // revision变化时保留实际编辑/取消原因，后台完成不能用“已准备”掩盖它。
                    s.physical = physical_mode(effective.mode);
                    s.message = !s.repeat_ready && physical_mode(effective.mode) ?
                        "计划已保存，但不能启动：" + s.repeat_unavailable_reason : "已准备，等待本次前台启动；参数已冻结";
                });
                const auto readiness = snapshot();
                // 仅记录准备阶段事实，后续编辑不覆写原始准备证据，也不保存配置或设备参数。
                write_document(directory / "readiness.json",{{"schema_version",1},{"prepared_id",work.id},
                    {"scope","prepare_snapshot_not_live_permission"},{"ready",readiness->repeat_ready},
                    {"reason",readiness->repeat_unavailable_reason}});
            } else impl_->run(work,false,{});
        });
    } catch (const std::exception& error) {
        try { impl_->update([&](Snapshot& s) { s.message = error.what(); }); } catch (...) {}
        return false;
    } catch (...) { return false; }
}

bool Session::record_inputs(Runtime& runtime, const std::string& root, const Context& context) noexcept {
    try {
        if (impl_->shutting_down || busy() || snapshot()->cleanup_unknown || !context.input_recording_idle || !context.device) return false;
        return impl_->launch(State::RUNNING,false,[this,&runtime,root,context] {
            const auto directory = new_directory(root);
            if (!runtime.start_input_training(directory / "input",context.device)) throw std::runtime_error("输入记录未启动");
            impl_->update([&](Snapshot& s) { s.report_directory = (directory / "input").string(); s.message = "正在记录原始输入，停止后后台保存"; });
            while (!impl_->canceled) {
                auto training = runtime.snapshot().training;
                if (!training || training->status != input_training::Status::RECORDING) break;
                std::this_thread::sleep_for(20ms);
            }
            runtime.stop_input_training();
            auto training = runtime.snapshot().training;
            impl_->update([&](Snapshot& s) {
                if (training && input_training::stop_is_unconfirmed(training->status)) {
                    s.state = State::CLEANUP_UNKNOWN; s.cleanup_unknown = true;
                    s.message = "记录收尾尚未确认，不能开始新设备任务";
                } else if (training && training->status == input_training::Status::STOPPED) {
                    s.state = State::COMPLETED;
                    s.message = "输入记录结束；完整性以归档报告为准";
                } else {
                    s.state = State::FAILED;
                    s.message = training && training->status == input_training::Status::LIMIT ?
                        "输入记录达到预算，仅保留有限档案，不能认定完整记录" : "输入记录未成功归档；检查本组记录状态";
                }
            });
        });
    } catch (...) { return false; }
}
bool Session::load_inputs(Runtime& runtime, const std::string& directory) noexcept {
    try {
        if (impl_->shutting_down || busy()) return false;
        return impl_->launch(State::WORKING,false,[this,&runtime,directory] {
            if (!runtime.load_input_training(std::filesystem::u8path(directory))) throw std::runtime_error("离线记录未加载");
            while (!impl_->canceled) {
                auto training = runtime.snapshot().training;
                if (!training || training->status != input_training::Status::REPLAYING) break;
                std::this_thread::sleep_for(20ms);
            }
            if (impl_->canceled) runtime.stop_input_training();
            const auto training = runtime.snapshot().training;
            impl_->update([&](Snapshot& s) {
                s.report_directory = directory;
                if (training && input_training::stop_is_unconfirmed(training->status)) {
                    s.state = State::CLEANUP_UNKNOWN; s.cleanup_unknown = true;
                    s.message = "离线读取停止超时，后台资源尚未确认退出";
                } else if (training && training->status == input_training::Status::STOPPED) {
                    s.state = impl_->canceled ? State::CANCELED : State::COMPLETED;
                    s.message = impl_->canceled ? "离线输入读取已取消；未连接设备" : "离线输入读取已结束；未连接设备";
                } else {
                    s.state = State::FAILED;
                    s.message = training && training->status == input_training::Status::LIMIT ?
                        "离线档案包含预算截断，不能认定完整回看" : "离线输入读取失败；检查档案清单与原始文件";
                }
            });
        });
    } catch (...) { return false; }
}

} // namespace debug_session
