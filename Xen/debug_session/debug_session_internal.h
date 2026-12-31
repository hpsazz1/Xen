#ifndef XEN_DEBUG_SESSION_INTERNAL_H
#define XEN_DEBUG_SESSION_INTERNAL_H

#include "debug_session/debug_session.h"
#include "auto_stop_probe/debug_runner.h"
#include "auto_stop_probe/counterpulse_internal.h"
#include "auto_stop_probe/counterpulse_hud.h"
#include "runtime/runtime.h"
#include "log/log.h"
#include "movement/timeline.h"
#include "movement/recording.h"
#include "debug_session/movement_library_internal.h"
#include "debug_session/grenade_posture_internal.h"
#include "source_context/source_context.h"
#include "grenade_alignment/grenade_alignment.h"
#include "radar/radar.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <future>
#include <mutex>
#include <optional>
#include <string>

namespace debug_session {

namespace detail {

inline constexpr std::size_t kDocumentLimit = 1024 * 1024;

Json parse_document(const std::string& text, std::size_t limit = kDocumentLimit);
Json code_identity();
bool plan_moves_player(const Json& plan);
Json read_document(const std::filesystem::path& path, std::size_t limit = kDocumentLimit);
void write_document(const std::filesystem::path& path, const Json& value);
std::filesystem::path new_directory(const std::string& root);
bool timeline_mode(Mode mode);
const char* timeline_name(Mode mode);
const char* timeline_report(Mode mode);
template<class T> auto& current_plan(T& s, Mode mode) { return mode == Mode::GRENADE_TEST ? s.grenade_current : s.movement_current; }
template<class T> auto& baseline_plan(T& s, Mode mode) { return mode == Mode::GRENADE_TEST ? s.grenade_baseline : s.movement_baseline; }
void publish_loaded_plan(Snapshot& s, Mode mode, const Json& plan);
std::string timeline_library_root(const Request& request);
Json request_plan(const Request& request);
Json request_sampling(const Request& request);
auto_stop_probe_detail::DebugRunMode run_mode(Mode mode);
bool recoil_mode(Mode mode);
bool single_use_recoil_mode(Mode mode);
bool physical_mode(Mode mode);
bool uses_device(Mode mode);
bool runtime_available(const Context& context, Mode mode);
std::shared_ptr<RuntimeGrenadeControl> borrow_grenade_control(const Context& context, std::atomic_bool& canceled);
grenade_alignment::SharedStream shared_stream(const std::shared_ptr<RuntimeGrenadeControl>& control);
void admit(const Context& context, Mode mode);
struct GrenadeStationCheck {
    std::uint64_t spawn_generation = 0;
    bool is_spawn_plan = false;
    bool needs_auto_walk = false;
    double target_x = 0.0;
    double target_y = 0.0;
    double initial_distance_u = 0.0;
};

struct GrenadeAutoWalkOutcome {
    bool arrived = false;
    bool canceled = false;
    bool cleanup_known = true;
    double final_distance_u = 0.0;
    int walk_steps = 0;
    std::string message;
};

bool same_spawn(const Context& context, std::uint64_t generation);
GrenadeStationCheck check_grenade_station(const Context& context, const Json& plan);
GrenadeAutoWalkOutcome run_grenade_auto_walk(
    const Context& context,
    double target_x,
    double target_y,
    double max_walk_radius_u,
    const std::function<bool()>& permitted,
    const std::function<void(const std::string&)>& on_status);

} // namespace detail

struct Session::Impl {
    std::atomic<std::shared_ptr<const Snapshot>> view{std::make_shared<const Snapshot>()};
    std::future<void> worker;
    std::atomic_bool canceled{false};
    std::atomic<std::shared_ptr<auto_stop_probe_detail::CounterpulseHud>> hud;
    std::mutex hud_mutex;
    std::atomic<bool> hud_requested{false};
    std::uint64_t observed_hud_close_sequence = 0;
    std::atomic<UiTheme> hud_theme{UiTheme::LIGHT};
    bool shutting_down = false;
    std::uint64_t generation = 0;
    struct Prepared {
        Request request;
        Context context;
        Json plan, sampling;
        std::string id;
        std::filesystem::path directory;
        std::uint64_t repeat_revision = 0;
    };
    std::optional<Prepared> prepared;
    std::optional<Context> movement_binding;
    std::atomic_bool movement_record_stop{false};
    std::atomic<std::shared_ptr<const Prepared>> repeat_plan;
    std::atomic_uint64_t repeat_revision{0};
    std::future<Json> voice_load;
    Request voice_request;
    std::uint64_t voice_revision = 0, voice_epoch = 0, voice_grenade_epoch = 0;
    std::atomic_uint64_t grenade_epoch{0};
    std::atomic_bool grenade_operation{false};
    std::atomic_bool grenade_assisted_operation{false};
    std::shared_ptr<std::atomic_bool> grenade_posture_fault = std::make_shared<std::atomic_bool>(false);
    struct AlignedGrenade {
        std::uint64_t epoch = 0, repeat_revision = 0;
        std::string reference_revision;
        Context context;
        std::shared_ptr<RuntimeGrenadeControl> control;
        std::shared_ptr<detail::GrenadePosture> posture;
        std::uint64_t spawn_generation = 0;
    };
    std::atomic<std::shared_ptr<const AlignedGrenade>> aligned_grenade;
    std::atomic<int> grenade_away_streak{0};
    void check_posture_cleanup() {
        if (!grenade_posture_fault->exchange(false)) return;
        canceled = true;
        update([](Snapshot& s) {
            s.cleanup_unknown = true; s.state = State::CLEANUP_UNKNOWN;
            s.repeat_ready = false; s.movement_test_enabled = false;
            s.message = "蹲姿释放未确认，其他输出保持暂停，请检查设备";
            s.grenade_guidance_state = "failed"; s.grenade_guidance_message = s.message;
        });
    }
    void guidance(const std::string& state, const std::string& message,
                  const std::string& path = {}, std::optional<std::uint64_t> expected_epoch = {}) {
        update([&](Snapshot& s) {
            if (expected_epoch && grenade_epoch.load() != *expected_epoch) return;
            s.grenade_guidance_state = state; s.grenade_guidance_message = message;
            if (!path.empty()) {
                const auto file = std::filesystem::u8path(path);
                const auto id = file.filename().u8string(), reference = file.stem().u8string();
                s.grenade_guidance_plan_id.assign(id.begin(), id.end());
                s.grenade_guidance_reference_id.assign(reference.begin(), reference.end());
            }
            ++s.grenade_guidance_revision;
        });
    }
    void invalidate_grenade(const std::string& reason) {
        ++grenade_epoch; aligned_grenade.store(nullptr);
        if (grenade_operation.load()) canceled = true;
        guidance("hidden", reason);
        check_posture_cleanup();
    }
    void invalidate_repeat(const std::string& reason) {
        ++repeat_revision;
        repeat_plan.store(nullptr);
        invalidate_grenade(reason);
        update([&](Snapshot& s) {
            s.repeat_ready = false; s.movement_test_enabled = false;
            s.movement_voice_selected = false;
            s.repeat_unavailable_reason = reason.empty() ? "测试模板已失效，请重新准备" : reason;
        });
    }
    void replace_hud(std::shared_ptr<auto_stop_probe_detail::CounterpulseHud> next = {}) {
        std::shared_ptr<auto_stop_probe_detail::CounterpulseHud> previous;
        { std::lock_guard lock(hud_mutex); previous = hud.exchange(std::move(next)); }
        // 最后引用只在调用本方法的后台线程释放；UI借用在同一短锁内结束。
    }

    std::shared_ptr<auto_stop_probe_detail::CounterpulseHud> ensure_hud() {
        std::lock_guard lock(hud_mutex);
        auto current = hud.load();
        if (!current) {
            current = std::make_shared<auto_stop_probe_detail::CounterpulseHud>(
                auto_stop_probe_detail::SamplingSettings{},false,true,hud_theme.load(),hud_requested.load());
            hud.store(current);
        }
        return current;
    }

    template<class F> void update(F&& fn) {
        auto prior = view.load();
        for (;;) {
            auto next = std::make_shared<Snapshot>(*prior);
            fn(*next);
            std::shared_ptr<const Snapshot> immutable = std::move(next);
            if (view.compare_exchange_weak(prior, immutable)) return;
        }
    }
    bool busy() const { return view.load()->busy || (worker.valid() && worker.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready); }
    template<class F> bool launch(State state, bool physical, F&& fn, bool retain_timeline = false,
                                 bool assisted_grenade = false) {
        if (busy()) return false;
        if (worker.valid()) {
            if (worker.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) return false;
            worker.get();
        }
        canceled = false;
        grenade_operation = retain_timeline;
        grenade_assisted_operation = assisted_grenade;
        const auto current = ++generation;
        update([&](Snapshot& s) { s.state = state; s.busy = true; s.physical = physical;
            // generation与结果同次发布，不能让新准备代次携带上一次完成结果。
            s.generation = current; s.message = "后台处理中"; s.live.reset(); s.result.reset(); });
        try {
            worker = std::async(std::launch::async, [this, current, physical, retain_timeline, fn = std::forward<F>(fn)]() mutable {
                try { fn(); }
                catch (const auto_stop_probe_detail::DebugRunFailure& error) {
                    update([&](Snapshot& s) {
                        if (s.generation != current) return;
                        if (!error.output_not_started && !error.cleanup_confirmed && physical) s.cleanup_unknown = true;
                        s.state = s.cleanup_unknown ? State::CLEANUP_UNKNOWN : (canceled ? State::CANCELED : State::FAILED);
                        s.message = error.what();
                    });
                }
                catch (...) {
                    // 原始异常可能含外部文件内容，界面只发布固定原因；详细原生报告也须脱敏。
                    update([&](Snapshot& s) {
                        if (s.generation != current) return;
                        s.state = physical || s.cleanup_unknown ? State::CLEANUP_UNKNOWN : (canceled ? State::CANCELED : State::FAILED);
                        if (physical) s.cleanup_unknown = true;
                        s.message = physical ? "任务失败，设备释放状态不能确认；检查本组报告" : "任务未完成；请检查参数、来源与本组报告";
                    });
                }
                update([&](Snapshot& s) { if (s.generation == current) {
                    s.busy = false; s.movement_recording = false;
                    if (retain_timeline && canceled && !s.cleanup_unknown) s.state = State::CANCELED;
                    if (canceled && s.state == State::PREPARED) {
                        s.state = State::CANCELED; s.prepared_id.clear(); s.message = "准备已取消，已生成文件仅留档";
                    }
                    if (s.cleanup_unknown || (!retain_timeline &&
                        (canceled || s.state == State::CANCELED || s.state == State::FAILED))) {
                        repeat_plan.store(nullptr); s.repeat_ready = false; s.movement_test_enabled = false;
                        s.repeat_unavailable_reason = s.message;
                    }
                } });
                grenade_operation = false;
                grenade_assisted_operation = false;
            });
            return true;
        } catch (...) {
            grenade_operation = false;
            grenade_assisted_operation = false;
            update([](Snapshot& s) { s.state = State::FAILED; s.busy = false; s.message = "后台任务创建失败"; });
            return false;
        }
    }
    void record_movement(const Request& request, const Context& context);
    void run_movement(const Prepared& work, const std::function<void()>& before_execute = {},
                      const std::function<bool()>& start_permitted = {},
                      bool hold_to_pin = false, bool* early_pin_release_out = nullptr,
                      const std::function<bool()>& in_freezetime = {});
    void run(Prepared work, bool allow, const std::string& confirmation);
};

} // namespace debug_session

#endif // XEN_DEBUG_SESSION_INTERNAL_H
