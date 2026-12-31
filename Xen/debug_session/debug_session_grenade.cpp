#include "debug_session/debug_session_internal.h"

#include <chrono>
#include <stdexcept>

namespace debug_session {
namespace {
using auto_stop_probe_detail::DebugRunFailure;
using namespace debug_session::detail;
using namespace std::chrono_literals;
} // namespace

bool Session::update_movement_draft(const Request& request, const Context& context, bool manual) noexcept {
    if (impl_->shutting_down || !timeline_mode(request.mode)) return false;
    const auto owns_test = [&] { const auto s = snapshot(); return s->movement_test_enabled && s->movement_test_mode == request.mode; };
    try {
        const auto plan = request_plan(request);
        const bool changed = current_plan(*snapshot(),request.mode) != plan;
        if (changed && request.mode == Mode::GRENADE_TEST) impl_->invalidate_grenade("道具内容已改变，请保存后重新选择与对齐");
        if (manual && changed && owns_test()) ++impl_->repeat_revision;
        impl_->update([&](Snapshot& s) {
            current_plan(s,request.mode) = plan;
            if (manual && changed && s.movement_test_mode == request.mode) s.movement_voice_selected = false;
        });
        // 编辑另一页只更新该页草稿，不能接管或撤销当前F11模板。
        if (!owns_test()) return false;
        const auto& binding = impl_->movement_binding;
        if (!binding || binding->device != context.device || !runtime_available(context,request.mode) || !context.input_recording_idle ||
            !context.cleanup_known || !context.config.mouse.allow_send_input ||
            binding->config.keyboard.debug_test_virtual_keys != context.config.keyboard.debug_test_virtual_keys ||
            binding->config.keyboard.emergency_virtual_keys != context.config.keyboard.emergency_virtual_keys) {
            invalidate_repeat("测试运行环境已改变，请重新启用"); return false;
        }
        // UI回填同一份已载入草稿不能撤销刚完成的对齐，也不创建新模板版本。
        if (const auto prior = impl_->repeat_plan.load(); request.mode == Mode::GRENADE_TEST && !changed && prior &&
            prior->request.mode == request.mode && prior->repeat_revision == impl_->repeat_revision.load() &&
            prior->plan == plan) return true;
        const auto revision = ++impl_->repeat_revision;
        impl_->repeat_plan.store(nullptr);
        impl_->update([](Snapshot& s) { s.repeat_ready = false; s.repeat_unavailable_reason = "当前草稿无效，请修正参数"; });
        Impl::Prepared work{request,context,plan,Json::object(),"timeline-session-" + std::to_string(revision),{}};
        work.repeat_revision = revision;
        impl_->repeat_plan.store(std::make_shared<const Impl::Prepared>(std::move(work)));
        impl_->update([&](Snapshot& s) {
            if (s.movement_test_enabled && s.movement_test_mode == request.mode) {
                s.repeat_ready = true; s.repeat_unavailable_reason.clear();
                if (!s.busy) s.message = std::string(timeline_name(request.mode)) + "测试已启用，修改参数后可直接测试";
            } else impl_->repeat_plan.store(nullptr);
        });
        return owns_test();
    } catch (...) {
        const bool owner = owns_test();
        if (owner) { ++impl_->repeat_revision; impl_->repeat_plan.store(nullptr); }
        try { impl_->update([&](Snapshot& s) {
            current_plan(s,request.mode) = Json();
            if (s.movement_test_mode == request.mode) s.movement_voice_selected = false;
            if (owner) { s.repeat_ready = false; s.repeat_unavailable_reason = "当前草稿无效，请修正参数"; }
        }); } catch (...) {}
        return false;
    }
}
void Session::update_map(const weapon::MapSnapshot& map) noexcept {
    try {
        const auto prior = snapshot();
        if (prior->movement_map.context_epoch == map.context_epoch && prior->movement_map.valid == map.valid) return;
        // 地图刷新只撤销已有图像引导，不连带打断人工F11时间线。
        if (prior->grenade_guidance_state != "hidden" || impl_->grenade_assisted_operation.load())
            impl_->invalidate_grenade("地图上下文已变化，请重新选择道具");
        if (prior->movement_voice_selected && (!map.valid || prior->movement_voice_epoch != map.context_epoch)) {
            ++impl_->repeat_revision; impl_->repeat_plan.store(nullptr);
            impl_->update([](Snapshot& s) {
                s.repeat_ready = false;
                s.movement_voice_selected = false;
                if (s.movement_test_mode == Mode::GRENADE_TEST) s.grenade_selected_path.clear();
                s.repeat_unavailable_reason = "语音方案的地图已失效，请重新选择";
            });
        }
        impl_->update([&](Snapshot& s) { s.movement_map = map; });
    } catch (...) {}
}
bool Session::select_voice(const Request& request, const Context& context) noexcept {
    try {
        const auto s = snapshot();
        if (busy() || impl_->voice_load.valid() || impl_->shutting_down || !timeline_mode(request.mode) ||
            s->movement_test_mode != request.mode || !s->movement_test_enabled || !context.map.valid ||
            current_plan(*s,request.mode) != baseline_plan(*s,request.mode) || !runtime_available(context,request.mode) || !context.input_recording_idle ||
            !context.cleanup_known || !context.config.mouse.allow_send_input) return false;
        admit(context, request.mode);
        if (request.mode == Mode::GRENADE_TEST) impl_->invalidate_grenade("正在选择新的道具方案");
        impl_->voice_request = request;
        impl_->voice_revision = impl_->repeat_revision.load();
        impl_->voice_epoch = context.map.context_epoch;
        impl_->voice_grenade_epoch = impl_->grenade_epoch.load();
        impl_->voice_load = std::async(std::launch::async, [request] {
            auto r = request;
            r.plan_text = read_document(std::filesystem::u8path(request.load_path),16*1024*1024).dump();
            return request_plan(r);
        });
        return true;
    } catch (...) { return false; }
}
bool Session::select_grenade(const Request& request, const Context& context) noexcept {
    try {
        if (request.mode!=Mode::GRENADE_TEST || busy() || impl_->voice_load.valid() || impl_->shutting_down ||
            !context.config.keyboard.grenade_assist_enabled || !context.map.valid ||
            !context.config.mouse.allow_send_input) return false;
        admit(context,Mode::GRENADE_TEST);
        const auto prior=snapshot();
        if (prior->grenade_current!=prior->grenade_baseline) return false;
        impl_->invalidate_repeat("OBS 菜单正在选择道具方案");
        impl_->movement_binding=context;
        impl_->update([](Snapshot& s){s.movement_test_enabled=true;s.movement_test_mode=Mode::GRENADE_TEST;});
        return select_voice(request,context);
    } catch (...) { return false; }
}
std::optional<bool> Session::finish_voice(const Context& context, bool still_current) noexcept {
    if (!impl_->voice_load.valid() || impl_->voice_load.wait_for(0ms) != std::future_status::ready) return {};
    try {
        const auto plan = impl_->voice_load.get();
        const auto s = snapshot();
        const auto& binding = impl_->movement_binding;
        const auto mode = impl_->voice_request.mode;
        if (!still_current || impl_->shutting_down || !s->movement_test_enabled || s->movement_test_mode != mode ||
            (mode == Mode::GRENADE_TEST && impl_->voice_grenade_epoch != impl_->grenade_epoch.load()) ||
            impl_->voice_revision != impl_->repeat_revision.load() || !context.map.valid ||
            impl_->voice_epoch != context.map.context_epoch || plan.value("map",std::string{}) != context.map.map_name ||
            !runtime_available(context,mode) || !context.input_recording_idle || !context.cleanup_known ||
            !context.config.mouse.allow_send_input || !binding || binding->device != context.device ||
            binding->config.keyboard.debug_test_virtual_keys != context.config.keyboard.debug_test_virtual_keys ||
            binding->config.keyboard.emergency_virtual_keys != context.config.keyboard.emergency_virtual_keys ||
            current_plan(*s,mode) != baseline_plan(*s,mode)) return false;
        admit(context, mode);
        auto request = impl_->voice_request; request.plan_text = plan.dump();
        if (!update_movement_draft(request,context,false)) return false;
        impl_->update([&](Snapshot& next) {
            next.draft_plan = plan; next.draft_plan_mode = mode; ++next.draft_plan_revision;
            publish_loaded_plan(next,mode,plan);
            baseline_plan(next,mode) = plan; current_plan(next,mode) = plan;
            auto& path = mode == Mode::GRENADE_TEST ? next.grenade_selected_path : next.movement_selected_path;
            auto& revision = mode == Mode::GRENADE_TEST ? next.grenade_catalog_revision : next.movement_catalog_revision;
            path = request.load_path; ++revision;
            next.movement_voice_selected = true; next.movement_voice_epoch = context.map.context_epoch;
            next.message = "语音方案已载入，下一次测试使用当前方案";
        });
        if (mode == Mode::GRENADE_TEST)
            impl_->guidance("selected","请按图自行站位、转向，拿出道具后按 ↑ 视觉精对",request.load_path);
        return true;
    } catch (...) { return false; }
}
void Session::cancel_grenade(const std::string& reason) noexcept {
    try {
        const auto s = snapshot();
        if (s->movement_test_mode != Mode::GRENADE_TEST) return;
        const bool owns_worker = impl_->grenade_operation.load();
        if (s->busy && s->physical && !owns_worker) return;
        impl_->invalidate_grenade(reason);
        // 局部取消只结束道具任务，保留当前已启用方案；全局cancel另行撤销许可。
        impl_->update([&](Snapshot& next) {
            if (!next.cleanup_unknown) next.message = reason;
            if (next.busy && owns_worker) next.state = State::STOPPING;
        });
    } catch (...) {}
}
void Session::maintain_grenade(const Context& context, bool input_healthy) noexcept {
    try {
        impl_->check_posture_cleanup();
        const auto s = snapshot();
        // F11人工试投先隐藏引导，不依赖图像辅助开关、GSI或参考图。
        if (s->grenade_guidance_state == "hidden" && !impl_->grenade_assisted_operation.load() &&
            !impl_->aligned_grenade.load()) return;
        if (!s->movement_test_enabled || s->movement_test_mode != Mode::GRENADE_TEST ||
            !context.config.keyboard.grenade_assist_enabled || !input_healthy || !runtime_available(context,Mode::GRENADE_TEST) ||
            !context.input_recording_idle || !context.cleanup_known || !context.config.mouse.allow_send_input ||
            !context.map.valid || s->grenade_current.value("map",std::string{}) != context.map.map_name ||
            !impl_->movement_binding || impl_->movement_binding->device != context.device) {
            cancel_grenade("道具辅助上下文已失效，请重新选择与对齐");
            return;
        }
        const auto ready = impl_->aligned_grenade.load();
        if (ready && (ready->epoch != impl_->grenade_epoch.load() ||
             !same_spawn(context,ready->spawn_generation) ||
             ready->context.map.context_epoch != context.map.context_epoch ||
             ready->repeat_revision != impl_->repeat_revision.load() ||
             ready->context.config.aim.counts_per_pixel_x != context.config.aim.counts_per_pixel_x ||
             ready->context.config.aim.counts_per_pixel_y != context.config.aim.counts_per_pixel_y)) {
            cancel_grenade("对齐参数或地图已改变，请重新对齐");
            return;
        }
        if (ready && ready->posture && !ready->posture->valid()) {
            cancel_grenade("源端焦点或蹲姿控制已失效，已释放蹲姿，请重新找点"); return;
        }
        // 只在等待下键时响应人工移动；执行中的W/SPACE由同一时间线管理，不能误判冲突。
        // 站姿或蹲姿对齐完成后，一旦玩家主动移动(WASD/Space)或离开点位 >10u，必须立即清掉残留的 aligned 状态，
        // 让玩家回到站位后重新按上键，避免用旧对齐身份投掷。
        if (ready && !impl_->grenade_operation.load()) {
            if (ready->posture) {
                InputSnapshot input;
                if (!context.device->poll_input(input) || !input.state_valid) {
                    cancel_grenade("等待投掷时设备输入失效，已释放蹲姿"); return;
                }
                for (int key : {0x57,0x41,0x53,0x44,0x20,0x01,0x02})
                    if (input.virtual_keys[static_cast<std::size_t>(key)]) {
                        cancel_grenade("人工移动或按钮输入取消等待，已释放蹲姿"); return;
                    }
            } else {
                bool moved_away = false;
                if (context.radar && !ready->spawn_generation) {
                    if (const auto pos = context.radar->latest_position(); pos && pos->valid) {
                        const auto source = impl_->repeat_plan.load();
                        if (source) {
                            if (const auto dist = plan_station_distance(source->plan, pos->world_x, pos->world_y);
                                dist && *dist > 25.0) {
                                if (impl_->grenade_away_streak.fetch_add(1) + 1 >= 3) {
                                    moved_away = true;
                                }
                            } else {
                                impl_->grenade_away_streak.store(0);
                            }
                        }
                    }
                }
                if (!moved_away && context.device) {
                    InputSnapshot input;
                    if (context.device->poll_input(input) && input.state_valid) {
                        for (int key : {0x57,0x41,0x53,0x44,0x20})
                            if (input.virtual_keys[static_cast<std::size_t>(key)]) {
                                moved_away = true;
                                break;
                            }
                    }
                }
                if (moved_away) {
                    impl_->grenade_away_streak.store(0);
                    LOG_INFO("debug_session", "道具等待投掷已取消：已离开对齐点位");
                    cancel_grenade("已离开对齐点位，已解除等待状态");
                    return;
                }
            }
        }
    } catch (...) { cancel_grenade("道具辅助上下文不可用"); }
}
bool Session::align_grenade(const Context& context) noexcept {
    try {
        const auto s = snapshot();
        const auto source = impl_->repeat_plan.load();
        if (busy() || impl_->shutting_down) return false;
        if (!context.config.keyboard.grenade_assist_enabled || !s->movement_test_enabled ||
            s->movement_test_mode != Mode::GRENADE_TEST || !source ||
            source->request.mode != Mode::GRENADE_TEST || source->repeat_revision != impl_->repeat_revision.load() ||
            s->grenade_selected_path.empty() || s->grenade_current != s->grenade_baseline ||
            !context.map.valid || s->grenade_current.value("map",std::string{}) != context.map.map_name)
            throw std::runtime_error("请先启用道具辅助，保存并选择当前地图方案");
        admit(context,Mode::GRENADE_TEST);
        if (!context.config.mouse.allow_send_input || !source->context.config.mouse.allow_send_input ||
            source->context.device != context.device) throw std::runtime_error("道具输出许可或设备已变化，请重新启用");
        impl_->aligned_grenade.store(nullptr);
        impl_->grenade_away_streak.store(0);
        impl_->check_posture_cleanup();
        if (snapshot()->cleanup_unknown) throw std::runtime_error("蹲姿释放未确认，不能开始新的对齐");
        const auto station = check_grenade_station(context, source->plan);
        const auto spawn_generation = station.spawn_generation;
        const auto epoch = ++impl_->grenade_epoch;
        const auto revision = impl_->repeat_revision.load();
        const auto path = s->grenade_selected_path;
        impl_->guidance("aligning", station.needs_auto_walk ? "正在自动走位到位；WASD/左键取消" : "正在对齐；左键取消", path);
        LOG_INFO("debug_session", "道具手动精对开始 path={} epoch={} spawn_gen={} auto_walk={} dist={:.1f}",
                 path, epoch, spawn_generation, station.needs_auto_walk, station.initial_distance_u);
        return impl_->launch(State::RUNNING,true,[this,context,source,epoch,revision,path,spawn_generation,station] {
            std::shared_ptr<RuntimeGrenadeControl> control;
            std::shared_ptr<detail::GrenadePosture> posture;
            const auto permitted = [this,epoch,revision,&control,&posture,&context,spawn_generation] {
                return !impl_->canceled.load() && impl_->grenade_epoch.load() == epoch &&
                    same_spawn(context,spawn_generation) &&
                    impl_->repeat_revision.load() == revision && (!control || control->valid()) &&
                    (!posture || posture->valid());
            };
            try {
                const auto reference = grenade_alignment::load_reference(std::filesystem::u8path(path),source->plan);
                control=borrow_grenade_control(context,impl_->canceled);
                if (!permitted()) return;
                Json auto_walk_evidence = {{"executed", false}};
                if (station.needs_auto_walk) {
                    const auto walk = run_grenade_auto_walk(
                        context, station.target_x, station.target_y,
                        context.config.grenade_alignment.auto_walk_radius_units,
                        permitted,
                        [this, epoch, path](const std::string& status) {
                            impl_->guidance("aligning", status, path, epoch);
                        });
                    auto_walk_evidence = {
                        {"executed", true},
                        {"arrived", walk.arrived},
                        {"canceled", walk.canceled},
                        {"cleanup_known", walk.cleanup_known},
                        {"initial_distance_u", station.initial_distance_u},
                        {"final_distance_u", walk.final_distance_u},
                        {"walk_steps", walk.walk_steps},
                        {"message", walk.message},
                    };
                    LOG_INFO("debug_session",
                             "道具自动走位结束 path={} arrived={} canceled={} cleanup_known={} dist={:.1f}->{:.1f} steps={} msg={}",
                             path, walk.arrived, walk.canceled, walk.cleanup_known,
                             station.initial_distance_u, walk.final_distance_u, walk.walk_steps, walk.message);
                    if (!walk.cleanup_known) {
                        if (control) control->finish(false);
                        impl_->grenade_posture_fault->store(true);
                        impl_->update([&](Snapshot& next) {
                            next.cleanup_unknown = true;
                            next.state = State::FAILED;
                            next.message = "道具自动走位键盘释放未确认，已锁存故障";
                        });
                        impl_->guidance("failed", "键盘释放未确认，已停止", {}, epoch);
                        return;
                    }
                    if (!walk.arrived) {
                        if (impl_->grenade_epoch.load() != epoch) return;
                        impl_->guidance(walk.canceled ? "hidden" : "failed", walk.message, {}, epoch);
                        impl_->update([&](Snapshot& next) {
                            if (impl_->grenade_epoch.load() != epoch) return;
                            next.state = walk.canceled ? State::CANCELED : State::FAILED;
                            next.message = walk.message;
                        });
                        return;
                    }
                    impl_->guidance("aligning", "走位到位，正在视觉精对；左键取消", path, epoch);
                }
                const bool crouch = source->plan.value("crouch",false);
                if (crouch) {
                    if (!control) throw std::runtime_error("蹲姿自动找点需要先启动Runtime，以保持同一输入控制链");
                    const auto fault = impl_->grenade_posture_fault;
                    posture = std::make_shared<detail::GrenadePosture>(context.device,
                        [control]{return control->source_snapshot();},[control]{return control->valid();},
                        [control,fault](bool known){if(!known) fault->store(true);control->finish(known);});
                    if (!posture->start()) throw std::runtime_error("未能建立可信蹲姿，请确认游戏聚焦和设备状态");
                }
                const auto directory = new_directory(source->request.output_root);
                impl_->update([&](Snapshot& next){next.report_directory=directory.string();});
                auto stream = shared_stream(control);
                stream.settle_before_alignment = crouch;
                // 预匹配只观测共同纹理。蹲姿过渡或首帧不可用时，精对仍逐帧复核。
                const auto image_probe = grenade_alignment::probe_image(reference,context.config,stream);
                const Json image_probe_evidence={{"valid",image_probe.valid},
                    {"shift_x",image_probe.shift.x},{"shift_y",image_probe.shift.y},
                    {"error_x",image_probe.error.x},{"error_y",image_probe.error.y},
                    {"patch_mode",image_probe.patch_mode},{"score",image_probe.score}};
                LOG_INFO("grenade_alignment","图像预匹配 valid={} mode={} error=({},{}) score={}",
                    image_probe.valid,image_probe.patch_mode,image_probe.error.x,image_probe.error.y,image_probe.score);
                const auto result = grenade_alignment::run(reference,context.config,context.device,impl_->canceled,false,permitted,std::move(stream));
                if (result.emergency_stop) cancel("急停键已取消对齐并撤销测试许可");
                auto evidence = result.evidence;
                if (spawn_generation) evidence["spawn_generation"]=spawn_generation;
                evidence["auto_walk"] = auto_walk_evidence;
                evidence["image_probe"] = image_probe_evidence;
                evidence["code_identity"] = code_identity(); evidence["plan"] = source->plan;
                evidence["reference_revision"] = reference.revision;
                evidence["aligned"] = result.aligned; evidence["canceled"] = result.canceled;
                evidence["error"] = result.error; evidence["physical_validation_passed"] = false;
                write_document(directory/"grenade-alignment.json",evidence);
                if (impl_->grenade_epoch.load() != epoch) return;
                const bool aligned = result.aligned && permitted();
                if (aligned) {
                    auto published = std::make_shared<const Impl::AlignedGrenade>(
                        Impl::AlignedGrenade{epoch,revision,reference.revision,context,posture?control:nullptr,posture,spawn_generation});
                    impl_->aligned_grenade.store(published);
                    // 取消可穿过最后一次许可检查；发布后再核对，只撤销本次持蹲所有权。
                    if (!permitted()) {
                        impl_->aligned_grenade.compare_exchange_strong(published,{});
                        return;
                    }
                }
                impl_->guidance(aligned?"aligned":result.canceled?"hidden":"failed",
                    aligned?"对齐完成，按住下键拉环，松开投掷":result.error,{},epoch);
                LOG_INFO("debug_session", "道具手动精对结束 path={} epoch={} aligned={} canceled={} error={}",
                         path, epoch, aligned, result.canceled, result.error);
                impl_->update([&](Snapshot& next) {
                    if (impl_->grenade_epoch.load() != epoch) return;
                    next.state = result.canceled ? State::CANCELED : aligned ? State::COMPLETED : State::FAILED;
                    next.message = aligned ? "对齐完成，等待按住下键拉环，松开投掷" : result.error;
                    next.result = std::make_shared<const Json>(evidence);
                });
            } catch (const std::exception& error) {
                if (impl_->grenade_epoch.load() != epoch) return;
                impl_->guidance("failed",error.what(),{},epoch);
                impl_->update([&](Snapshot& next){if(impl_->grenade_epoch.load()==epoch){next.state=State::FAILED;next.message=error.what();}});
            }
        },true,true);
    } catch (const std::exception& error) {
        try {
            LOG_WARN("debug_session", "道具对齐前置拦截：{}", error.what());
            impl_->invalidate_grenade(error.what());
            if (snapshot()->cleanup_unknown) return false;
            impl_->guidance("failed",error.what(),snapshot()->grenade_selected_path);
            impl_->update([&](Snapshot& s){s.message=error.what();});
        } catch (...) {}
        return false;
    } catch (...) { return false; }
}
bool Session::throw_grenade(const Context& context) noexcept {
    try {
        const auto ready = impl_->aligned_grenade.load();
        const auto source = impl_->repeat_plan.load();
        const auto s = snapshot();
        if (busy() || impl_->shutting_down) return false;
        if (!ready || !source || !context.config.keyboard.grenade_assist_enabled ||
            !s->movement_test_enabled || s->movement_test_mode != Mode::GRENADE_TEST ||
            s->grenade_guidance_state != "aligned" || ready->epoch != impl_->grenade_epoch.load() ||
            !same_spawn(context,ready->spawn_generation) ||
            ready->repeat_revision != impl_->repeat_revision.load() ||
            !context.map.valid || ready->context.map.context_epoch != context.map.context_epoch ||
            source->plan.value("map",std::string{}) != context.map.map_name)
            throw std::runtime_error("尚未完成当前道具对齐，请先按上键");
        admit(context,Mode::GRENADE_TEST);
        if (!context.config.mouse.allow_send_input || context.device != ready->context.device)
            throw std::runtime_error("输出许可或设备已改变，请重新对齐");
        impl_->aligned_grenade.store(nullptr); // 下键只消费一次，重复按键不排队。
        impl_->guidance("hidden","正在投掷");
        auto work = *source; work.context = context;
        return impl_->launch(State::RUNNING,true,[this,ready,work=std::move(work)]() mutable {
            std::shared_ptr<RuntimeGrenadeControl> control;
            struct FinishPosture {
                std::shared_ptr<detail::GrenadePosture> posture;
                ~FinishPosture(){if(posture) posture->finish();}
            } finish_posture{ready->posture};
            const auto permitted = [this,ready,&control,&work] {
                return !impl_->canceled.load() && impl_->grenade_epoch.load()==ready->epoch &&
                    same_spawn(work.context,ready->spawn_generation) &&
                    impl_->repeat_revision.load()==ready->repeat_revision && (!control || control->valid()) &&
                    (!ready->posture || ready->posture->valid());
            };
            bool entered_execution = false;
            bool execution_returned = false;
            bool early_pin_release = false;
            try {
                control=ready->posture ? ready->control : borrow_grenade_control(work.context,impl_->canceled);
                if (!permitted()) throw DebugRunFailure("蹲姿或道具上下文已失效，请重新找点",true);
                if (control) work.context.output_permitted=[control]{return control->valid();};
                work.directory = new_directory(work.request.output_root);
                const auto parent_id = work.id;
                work.id = work.directory.filename().string();
                write_document(work.directory/"prepare.json",{{"schema_version",1},{"prepared_id",work.id},
                    {"repeat_of",parent_id},{"trigger","GRENADE_ALIGN_THROW"},{"code_identity",code_identity()},
                    {"plan",work.plan},{"sampling",work.sampling},{"physical_output",true}});
                write_document(work.directory/timeline_report(work.request.mode),work.plan);
                write_document(work.directory/"sampling-settings.json",work.sampling);
                impl_->update([&](Snapshot& next){next.report_directory=work.directory.string();next.prepared_id=work.id;});
                entered_execution = true;
                // 上键对齐成功后，下键直接消费对齐结果并执行方案；不再做二次画面复核。
                // 只有含后续跳投/移动动作的方案才保留按住拉环；纯左右键投掷按下即完整执行。
                // 按住下键进入拉环并保持，松开下键才执行后续投掷动作；去掉的只是下键前的画面复核。
                // 首次输出前复核确认代际。执行中的 W/跳跃会主动离位，不能中断动作时间线。
                std::function<bool()> check_spawn;
                std::function<bool()> in_freezetime;
                if (ready->spawn_generation) {
                    check_spawn = permitted;
                    if (work.context.radar) {
                        const auto radar = work.context.radar;
                        in_freezetime = [radar] { return radar->in_freezetime(); };
                    }
                }
                impl_->run_movement(work,{},check_spawn,true,&early_pin_release,in_freezetime);
                execution_returned = true;
                if (control && snapshot()->cleanup_unknown) control->finish(false);
                if (early_pin_release && permitted() && !snapshot()->cleanup_unknown) {
                    finish_posture.posture.reset();
                    impl_->aligned_grenade.store(ready);
                    if (!permitted()) {
                        auto expected = ready;
                        impl_->aligned_grenade.compare_exchange_strong(expected, {});
                        if (ready->posture) ready->posture->finish();
                    }
                    impl_->guidance("aligned","松开下键过早，请按住下键拉环，松开投掷",{},ready->epoch);
                } else {
                    if (ready->posture) ready->posture->finish();
                    const auto result = snapshot();
                    if (control && result->cleanup_unknown) control->finish(false);
                    if (result->state == State::FAILED || result->state == State::CLEANUP_UNKNOWN)
                        impl_->guidance("failed",result->message,{},ready->epoch);
                    // 完成后持续隐藏；轮询端即使错过投掷中间态，也不能恢复已消费的提示。
                    else impl_->guidance("hidden",
                        result->state==State::CANCELED?"本次投掷已取消":
                        plan_moves_player(work.plan)?
                            "投掷动作已完成；含移动键，站位已改变，下次找点前请回到站位点":
                            "投掷动作已完成；下次先按上键找点",{},ready->epoch);
                    if (result->state != State::CANCELED && plan_moves_player(work.plan))
                        LOG_INFO("debug_session","投掷动作包含移动键，站位已改变；下次找点前请回到站位点");
                }
            } catch (const DebugRunFailure& error) {
                if (control && !error.output_not_started && !error.cleanup_confirmed) control->finish(false);
                impl_->guidance("failed",error.what(),{},ready->epoch);
                throw;
            } catch (const std::exception& error) {
                if (control && entered_execution && !(execution_returned && !snapshot()->cleanup_unknown)) control->finish(false);
                impl_->guidance("failed",error.what(),{},ready->epoch);
                // 执行后的写报告异常不得伪装成零输出；只继承已经确认的清理事实。
                throw DebugRunFailure(error.what(),!entered_execution,
                    execution_returned && !snapshot()->cleanup_unknown);
            }
        },true,true);
    } catch (const std::exception& error) {
        try {
            LOG_WARN("debug_session", "道具投掷前置拦截：{}", error.what());
            impl_->invalidate_grenade(error.what());
            if (snapshot()->cleanup_unknown) return false;
            impl_->guidance("failed",error.what(),snapshot()->grenade_selected_path);
            impl_->update([&](Snapshot& s){s.message=error.what();});
        } catch (...) {}
        return false;
    } catch (...) { return false; }
}

} // namespace debug_session
