#include "auto_stop/auto_stop_worker.h"
#include "movement/movement.h"
#include <algorithm>
#include <chrono>
#include <deque>
#include <iostream>
#include <future>
#include <initializer_list>
#include <string_view>
#include <source_location>
#include <thread>
#include <utility>
#include <vector>

namespace {
using Clock = std::chrono::steady_clock;
std::int64_t clock_ns() { return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count(); }
void require(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
template<class Predicate> void wait_for(Predicate predicate,
        const std::source_location source = std::source_location::current()) {
    const auto limit = Clock::now() + std::chrono::seconds(2);
    while (!predicate()) {
        if (Clock::now() >= limit) throw std::runtime_error(std::string("worker专项等待超时: ") +
            source.file_name() + ":" + std::to_string(source.line()));
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}
// 有界窗口测试不能依赖sleep：Windows默认定时粒度可让20ms睡成30ms以上，直接越过40ms窗口。
void spin_for(std::chrono::milliseconds duration) {
    const auto end = Clock::now() + duration;
    while (Clock::now() < end) std::this_thread::yield();
}
class Fake final : public IMouseController {
public:
    struct BackendCall {
        Fake& owner;
        explicit BackendCall(Fake& fake) : owner(fake) {
            const int count = ++owner.active_backend_calls;
            auto maximum = owner.max_backend_calls.load();
            while (maximum < count && !owner.max_backend_calls.compare_exchange_weak(maximum, count)) {}
        }
        ~BackendCall() { --owner.active_backend_calls; }
    };
    bool open() noexcept override { return true; }
    MouseMoveReceipt move(const MouseMoveCommand&) noexcept override {
        BackendCall call(*this);
        ++moves;
        MouseMoveReceipt result; result.succeeded = true; result.backend_completed_at = Clock::now(); return result;
    }
    std::vector<InputReportEvent> movement_reports;
    bool movement_subscribed = false;
    void movement_report(int wheel) {
        std::lock_guard lock(mutex);
        InputReportEvent event; event.state_valid = true; event.epoch = 1;
        event.sequence = movement_reports.size() + 1; event.received_at_steady_ns = clock_ns();
        event.raw_wheel = static_cast<std::int16_t>(wheel); movement_reports.push_back(event);
    }
    bool set_movement_report_subscription(bool enabled) noexcept override {
        std::lock_guard lock(mutex); movement_subscribed = enabled; return true;
    }
    bool read_movement_reports(InputReportCursor& cursor, InputReportBatch& batch) noexcept override {
        std::lock_guard lock(mutex); batch = {}; batch.subscribed = movement_subscribed;
        batch.epoch = 1; batch.final_sequence = movement_reports.size(); batch.status = InputMonitorStatus::READY;
        if (cursor.epoch != 1) cursor = {1, 0};
        for (const auto& event : movement_reports) {
            if (event.sequence > cursor.sequence && batch.count < batch.events.size()) {
                batch.events[batch.count++] = event; cursor.sequence = event.sequence;
            }
        }
        return true;
    }
    bool output_owner_exclusive() const noexcept override { return true; }
    bool supports_wasd_keyboard() const noexcept override { return true; }
    bool poll_input(InputSnapshot& input) noexcept override {
        if (before_poll) before_poll();
        std::unique_lock<std::mutex> lock(mutex);
        input = {}; input.status = healthy ? InputMonitorStatus::READY : InputMonitorStatus::FAILURE;
        input.state_valid = healthy;
        input.sequence = sequence;
        input.virtual_keys[5] = activation;
        input.virtual_keys[0x23] = end;
        for (std::size_t key = 0; key < extra_keys.size(); ++key)
            input.virtual_keys[key] = input.virtual_keys[key] || extra_keys[key];
        input.virtual_keys['W'] = (held & 1) != 0;
        input.virtual_keys['A'] = (held & 2) != 0;
        input.virtual_keys['S'] = (held & 4) != 0;
        input.virtual_keys['D'] = (held & 8) != 0;
        if (input.virtual_keys[1]) ++left_down_polls; else ++left_up_polls;
        if (!input.virtual_keys['1']) ++rescue_key_up_polls;
        const bool inject_release = release_after_poll.exchange(false);
        const auto inject_press = press_after_poll.exchange(0);
        lock.unlock();
        if (inject_release) physical(0);
        if (inject_press) physical(static_cast<std::uint8_t>(inject_press));
        return true;
    }
    bool set_wasd_event_subscription(bool value) noexcept override {
        std::lock_guard<std::mutex> lock(mutex); subscribed = value; ++subscriptions; return true;
    }
    bool read_wasd_events(WasdEventCursor& cursor, WasdEventBatch& batch) noexcept override {
        if (before_wasd_read) before_wasd_read();
        std::lock_guard<std::mutex> lock(mutex); batch = {}; batch.subscribed = subscribed; batch.gap = gap;
        // 与生产环形历史一致：读取只推进调用方游标，不破坏其它游标的事件。
        cursor.epoch = input_epoch;
        for (const auto& event : events) if (event.sequence > cursor.sequence && batch.count < batch.events.size()) {
            batch.events[batch.count++] = event; cursor.sequence = event.sequence;
        }
        delivered_sequence = std::max(delivered_sequence, cursor.sequence);
        return true;
    }
    KeyboardReceipt acknowledged() noexcept {
        KeyboardReceipt result; result.datagram_sent = true; result.disposition = KeyboardDisposition::ACKNOWLEDGED;
        result.backend_completed_at = result.protocol_ack_received_at = Clock::now(); return result;
    }
    KeyboardReceipt set_wasd_keyboard(std::uint8_t mask) noexcept override {
        BackendCall call(*this);
        std::unique_lock<std::mutex> lock(mutex); software.push_back(mask); current_software = mask;
        software_started.push_back(Clock::now());
        if (mask != 0 && reverse_ack_delay_ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(reverse_ack_delay_ms));
        auto result = acknowledged();
        software_ack.push_back(result.protocol_ack_received_at);
        if (software_fail_at == software.size()) result.disposition = KeyboardDisposition::APPLICATION_UNKNOWN;
        auto callback = software.size() == 1 ? after_first_software : std::function<void()>{};
        lock.unlock();
        if (callback) callback();
        return result;
    }
    KeyboardReceipt set_wasd_mask(std::uint8_t key, bool masked) noexcept override {
        BackendCall call(*this);
        std::unique_lock<std::mutex> lock(mutex); masks.push_back(masked ? key : 0);
        if (masked) installed_masks |= key; else installed_masks &= ~key;
        const auto index = masks.size();
        const bool fail = mask_fail_at == index;
        auto callback = after_mask;
        lock.unlock();
        if (callback) callback(index);
        auto result = acknowledged();
        if (fail) result.disposition = KeyboardDisposition::APPLICATION_UNKNOWN;
        return result;
    }
    KeyboardReceipt cleanup_wasd_keyboard() noexcept override {
        BackendCall call(*this);
        std::unique_lock<std::mutex> lock(mutex); ++cleanup_checks;
        cleanup_started.push_back(Clock::now());
        if (installed_masks == 0 && current_software == 0) {
            KeyboardReceipt result; result.disposition = KeyboardDisposition::ACKNOWLEDGED; return result;
        }
        auto callback = std::exchange(before_cleanup, {});
        lock.unlock();
        if (callback) callback();
        lock.lock();
        ++cleanups; auto receipt = acknowledged();
        cleanup_at = Clock::now();
        if (cleanup_fails) receipt.disposition = KeyboardDisposition::APPLICATION_UNKNOWN;
        else { installed_masks = 0; current_software = 0; }
        if (physical_during_cleanup >= 0) {
            held = static_cast<std::uint8_t>(physical_during_cleanup);
            events.push_back({held, true, 1, ++sequence, clock_ns()});
            physical_during_cleanup = -1;
        }
        if (cleanup_report_mode != 0) {
            // 真实监听会重复报告同一按住状态；只有事实断裂才应中断归还。
            const int mode = cleanup_report_mode;
            cleanup_report_mode = 0;
            if (mode == 2) ++sequence;
            const auto timestamp = mode == 5 ? events.back().received_at_steady_ns - 1 : clock_ns();
            events.push_back({held, mode != 3, mode == 4 ? 2u : 1u, ++sequence, timestamp});
        }
        return receipt;
    }
    void close() noexcept override { ++closes; }
    MouseStatus status() const noexcept override { return MouseStatus::READY; }
    std::string last_error() const override { return {}; }
    void physical(std::uint8_t mask) {
        std::lock_guard<std::mutex> lock(mutex); held = mask;
        events.push_back({mask, true, input_epoch, ++sequence, clock_ns()});
    }
    void physical_batch(std::initializer_list<std::uint8_t> masks) {
        std::lock_guard<std::mutex> lock(mutex);
        for (const auto mask : masks) {
            held = mask;
            events.push_back({mask, true, input_epoch, ++sequence, clock_ns()});
        }
    }
    bool drained() { std::lock_guard<std::mutex> lock(mutex); return delivered_sequence == sequence; }
    bool has_software() { std::lock_guard<std::mutex> lock(mutex); return !software.empty(); }
    bool has_cleanup() { std::lock_guard<std::mutex> lock(mutex); return cleanups != 0; }
    bool has_masks() { std::lock_guard<std::mutex> lock(mutex); return !masks.empty(); }
    bool released() { std::lock_guard<std::mutex> lock(mutex); return current_software == 0 && installed_masks == 0; }
    std::vector<int> reports() { std::lock_guard<std::mutex> lock(mutex); return software; }
    Clock::time_point cleaned_at() { std::lock_guard<std::mutex> lock(mutex); return cleanup_at; }
    std::mutex mutex;
    std::atomic<bool> release_after_poll{false};
    std::atomic<int> press_after_poll{0};
    std::atomic<int> active_backend_calls{0}, max_backend_calls{0}, moves{0};
    std::deque<WasdEvent> events;
    std::vector<int> software, masks;
    std::vector<Clock::time_point> software_started, software_ack;
    std::vector<Clock::time_point> cleanup_started;
    int reverse_ack_delay_ms = 0;
    std::array<bool, 256> extra_keys{};
    std::uint64_t sequence = 0, delivered_sequence = 0, input_epoch = 1;
    std::uint8_t held = 0, installed_masks = 0, current_software = 0;
    bool healthy = true, subscribed = false, gap = false, cleanup_fails = false, end = false, activation = true;
    std::size_t software_fail_at = 0, mask_fail_at = 0;
    int cleanups = 0, cleanup_checks = 0, subscriptions = 0;
    int physical_during_cleanup = -1;
    int cleanup_report_mode = 0;
    std::uint64_t rescue_key_up_polls = 0;
    std::uint64_t left_down_polls = 0, left_up_polls = 0;
    std::function<void()> before_poll;
    std::function<void()> after_first_software;
    std::function<void()> before_wasd_read;
    std::function<void()> before_cleanup;
    std::function<void(std::size_t)> after_mask;
    std::atomic<int> closes{0};
    Clock::time_point cleanup_at{};
};
void publish_present_target(AutoStopWorker& worker, Clock::time_point deadline) {
    worker.publish_tracking_target(deadline);
    worker.publish_target(deadline);
}
void bounded_aim_transaction_wait() {
    AutoStopOutputArbiter arbiter;
    auto owner = arbiter.try_enter_cleanup();
    require(owner.owns_lock(), "等待测试须先占用真实事务门");
    std::promise<void> entered;
    auto started = entered.get_future();
    auto waiting = std::async(std::launch::async, [&] {
        entered.set_value();
        auto opportunity = arbiter.enter_aim_until(Clock::now() + std::chrono::milliseconds(200));
        return opportunity.owns_lock();
    });
    started.wait();
    const auto waiting_status = waiting.wait_for(std::chrono::milliseconds(5));
    owner.unlock();
    require(waiting_status == std::future_status::timeout && waiting.get(),
        "Aim须等待短事务完成后进入，不能遇忙立即拒绝");
    require(arbiter.aim_skips() == 0 && arbiter.snapshot().sources[0].acquired == 1,
        "健康事务等待不能制造跳过计数");

    auto held = arbiter.try_enter_cleanup();
    auto expired = std::async(std::launch::async, [&] {
        OutputArbiterRejection reason{};
        auto opportunity = arbiter.enter_aim_until(Clock::now() + std::chrono::milliseconds(5), &reason);
        return !opportunity.owns_lock() && reason == OutputArbiterRejection::LOCK_BUSY;
    });
    require(expired.get(), "在途事务超出deadline必须明确退出");
    held.unlock();
    require(!arbiter.enter_aim_until({}).owns_lock(), "无效或过期deadline不得开始发送");

    auto fault_owner = arbiter.try_enter_cleanup();
    std::promise<void> fault_entered;
    auto fault_started = fault_entered.get_future();
    auto fault_waiter = std::async(std::launch::async, [&] {
        fault_entered.set_value();
        OutputArbiterRejection reason{};
        auto opportunity = arbiter.enter_aim_until(Clock::now() + std::chrono::milliseconds(200), &reason);
        return !opportunity.owns_lock() && reason == OutputArbiterRejection::OUTPUT_FAULT;
    });
    fault_started.wait();
    arbiter.latch_output_fault();
    fault_owner.unlock();
    require(fault_waiter.get(), "等锁期间出现故障不能在锁释放后误放行");
    require(arbiter.try_enter_cleanup().owns_lock(), "故障后仍可进入清理事务");

    // 验证清理超时默认匹配命令超时(320ms)，不会在 45ms 短争用下误触 20ms 假超时
    {
        AutoStopOutputArbiter cleanup_arbiter;
        cleanup_arbiter.set_cleanup_timeout_ms(120);
        auto blocker = cleanup_arbiter.try_enter_aim();
        require(blocker.owns_lock(), "清理超时测试先占用输出门");
        auto releaser = std::async(std::launch::async, [&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(45));
            blocker.unlock();
        });
        auto entered = cleanup_arbiter.try_enter_cleanup();
        releaser.get();
        require(entered.owns_lock(), "匹配命令超时的 try_enter_cleanup 必须等待 45ms 后成功进入");
    }
}

void hud_manual_release_contracts(int selected_mode = -1) {
    using namespace std::chrono_literals;
    // 保持足够真实按键历史；原固定时序的零时长按下/松开fixture不能代表HUD已有运动。
    for (const int rearm_mode : {0, 1, 2, 3}) {
        if (selected_mode >= 0 && rearm_mode != selected_mode) continue;
        const bool rearm = rearm_mode != 0;
        auto fake = std::make_shared<Fake>(); fake->activation = false;
        auto arbiter = std::make_shared<AutoStopOutputArbiter>();
        std::atomic<bool> reverse_read_waiting{false}, resume_reverse_read{false};
        if (rearm_mode == 3) fake->before_wasd_read = [&] {
            if (reverse_read_waiting.load()) return;
            const auto reports = fake->reports();
            if (std::find(reports.begin(), reports.end(), 4) == reports.end()) return;
            // 下一轮读事件前worker已归还上一事务；主线程因此能确定取得输出门。
            reverse_read_waiting = true;
            const auto deadline = Clock::now() + 2s;
            while (!resume_reverse_read.load() && Clock::now() < deadline) std::this_thread::sleep_for(1ms);
        };
        std::atomic<std::uint64_t> id{0};
        AutoStopWorker worker(fake, arbiter, [] { return true; },
            [&] { return ++id; }, [] { return true; });
        AutoStopConfig config{true, 0}; config.experimental_hud_model = true;
        require(worker.start(config), "HUD manual无绑定启动");
        fake->physical(0); wait_for([&] { return fake->drained(); });
        fake->physical(1); wait_for([&] { return fake->drained(); });
        std::this_thread::sleep_for(220ms);
        require(fake->reports().empty(), "HUD人工方向持续按住且无目标不得先制动");
        fake->physical(0);
        wait_for([&] { const auto reports = fake->reports(); return std::find(reports.begin(), reports.end(), 4) != reports.end(); });
        if (rearm) {
            // 固定D真实按下晚于快照、早于事件读取，不能靠调度恰巧避开旧快照。
            if (rearm_mode == 2) fake->press_after_poll = 8;
            else if (rearm_mode == 3) {
                // 阻塞最终零报告的事务准入，等worker已申请后才按D；固定发送前复核窗口。
                wait_for([&] { return reverse_read_waiting.load(); });
                auto held = arbiter->try_enter_cleanup();
                resume_reverse_read = true;
                require(held.owns_lock(), "发送前复核须先占用输出事务门");
                auto inject = std::async(std::launch::async, [&] {
                    wait_for([&] {
                        OutputArbiterRejection rejection;
                        auto attempt = arbiter->try_enter_aim(OutputArbiterSource::AIM, &rejection);
                        return rejection == OutputArbiterRejection::AUXILIARY_PENDING;
                    });
                    fake->physical(8);
                });
                inject.get();
                held.unlock();
            }
            else fake->physical(8);
            wait_for([&] { return fake->has_cleanup(); });
            const auto before = fake->reports().size();
            // W模型自然减速上界400ms；不把残余W误称作错误继承或先强制模型清零。
            std::this_thread::sleep_for(450ms);
            require(fake->reports().size() == before, "HUD manual取消后新D持续按住不得再输出");
            fake->physical(0);
            wait_for([&] { const auto reports = fake->reports(); return std::find(reports.begin(), reports.end(), 2) != reports.end(); });
        }
        wait_for([&] { std::lock_guard lock(fake->mutex); return fake->cleanup_checks >= (rearm ? 3 : 2); });
        require(!fake->has_masks() && worker.estimated_completion_id() == 0,
            "HUD manual不得屏蔽真实方向或授予扳机完成编号");
        {
            std::lock_guard lock(fake->mutex);
            std::vector<int> nonzero;
            for (const int value : fake->software) if (value) nonzero.push_back(value);
            require(nonzero == (rearm ? std::vector<int>{4, 2} : std::vector<int>{4}),
                "HUD manual下一次真实释放建立新方向，不重放旧释放");
            const auto n = fake->software.size();
            require(n >= 3 && fake->software.back() == 0 && fake->software[n - 2] == (rearm ? 2 : 4),
                "HUD manual最终反向必须有全UP报告");
            require(fake->software_started[n - 1] >= fake->software_ack[n - 2] + 60ms,
                "HUD长持manual须按满幅零点计划，不能使用固定40ms");
            require(fake->cleanup_started.back() >= fake->software_ack.back() + 18ms,
                "HUD manual归还仍等待最终UP ACK后18ms");
        }
        const auto count = fake->reports().size();
        fake->physical(0); wait_for([&] { return fake->drained(); });
        std::this_thread::sleep_for(30ms);
        require(fake->reports().size() == count, "HUD重复全松不补发已消费人工释放");
        worker.stop();
    }
}

void manual_release_contracts(bool hud_reference = false) {
    if (hud_reference) { hud_manual_release_contracts(); return; }
    using namespace std::chrono_literals;
    {
        auto fake = std::make_shared<Fake>(); fake->activation = false;
        std::atomic<std::uint64_t> id{0};
        AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
            [&] { return ++id; }, [] { return true; });
        require(worker.start(AutoStopConfig{true, 0}), "跨快照松键回归启动");
        fake->physical(0); wait_for([&] { return fake->drained(); });
        fake->physical(1); wait_for([&] { return fake->drained(); });
        // 固定交错：快照仍为W DOWN，紧接着事件流出现W UP，不能丢弃唯一释放边沿。
        fake->release_after_poll = true;
        wait_for([&] { const auto reports = fake->reports(); return std::find(reports.begin(), reports.end(), 4) != reports.end(); });
        worker.stop();
    }
    // 无目标、无允许键绑定也消费真实全松；仍有任一WASD按住时不制动。
    for (const auto masks : {std::array<std::uint8_t, 3>{1, 0, 4}, {8, 0, 2}, {2, 0, 8}, {4, 0, 1},
             {9, 8, 2}, {9, 1, 4}, {9, 0, 6}}) {
        auto fake = std::make_shared<Fake>(); fake->activation = false;
        auto arbiter = std::make_shared<AutoStopOutputArbiter>();
        std::atomic<std::uint64_t> id{0};
        AutoStopWorker worker(fake, arbiter, [] { return true; }, [&] { return ++id; }, [] { return true; });
        AutoStopConfig config{true, 0};
        require(worker.start(config), "manual无绑定启动失败");
        fake->physical(0); wait_for([&] { return fake->drained(); });
        fake->physical(masks[0]); wait_for([&] { return fake->drained(); });
        require(fake->reports().empty(), "manual按下不得提前反向");
        fake->physical(masks[1]);
        if (masks[1] != 0) {
            wait_for([&] { return fake->drained(); });
            std::this_thread::sleep_for(10ms);
            require(fake->reports().empty() && !fake->has_masks(),
                "W+D变为D或W时仍有人为方向，必须不制动");
            fake->physical(0);
        }
        wait_for([&] { const auto reports = fake->reports(); return std::find(reports.begin(), reports.end(), masks[2]) != reports.end(); });
        require(!fake->has_masks() && worker.estimated_completion_id() == 0,
            "manual不得屏蔽物理键或授予扳机估计资格");
        wait_for([&] { std::lock_guard lock(fake->mutex); return fake->cleanup_checks >= 2; });
        {
            std::lock_guard lock(fake->mutex);
            const auto reverse = std::find(fake->software.begin(), fake->software.end(), masks[2]);
            const auto index = static_cast<std::size_t>(reverse - fake->software.begin());
            require(std::count_if(fake->software.begin(), fake->software.end(), [](int mask) { return mask != 0; }) == 1,
                "manual单个释放边沿只能产生一段反向");
            require(index + 1 < fake->software.size() && fake->software[index + 1] == 0,
                "manual反向后必须发送软件零报告");
            require(fake->software_started[index + 1] >= fake->software_ack[index] + 40ms,
                "manual持有时间必须从反向ACK起算");
            require(fake->cleanup_started.back() >= fake->software_ack[index + 1] + 18ms,
                "manual归还清理必须保留释放ACK后的等待");
            require(fake->held == 0 && fake->installed_masks == 0,
                "manual仅全松后动作且不得安装物理屏蔽");
        }
        const auto before_repeat = fake->reports().size();
        fake->physical(0); wait_for([&] { return fake->drained(); });
        std::this_thread::sleep_for(70ms);
        require(fake->reports().size() == before_repeat && worker.estimated_completion_id() == 0,
            "重复相同键态不得重触发manual或迟授开火资格");
        worker.stop();
    }

    // 同批快速变化只使用最后释放的D；按住热键但没有目标也不得禁用manual。
    {
        auto fake = std::make_shared<Fake>(); fake->activation = true;
        std::atomic<std::uint64_t> id{0};
        AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
            [&] { return ++id; }, [] { return true; });
        AutoStopConfig config{true, 5};
        require(worker.start(config), "manual同批边沿启动失败");
        fake->physical(0); wait_for([&] { return fake->drained(); });
        fake->physical_batch({9, 8, 0});
        wait_for([&] { std::lock_guard lock(fake->mutex); return fake->cleanup_checks >= 2; });
        const auto reports = fake->reports();
        require(std::count(reports.begin(), reports.end(), 2) == 1 &&
            std::count_if(reports.begin(), reports.end(), [](int mask) { return mask != 0; }) == 1,
            "同批W+D到D到全松只能轻点A，不能累积已释放W的反向");
        require(!fake->has_masks() && worker.estimated_completion_id() == 0,
            "热键按住但无目标的manual仍不得安装屏蔽或授予开火");
        worker.stop();
    }
    // 3.3：GSI 未持枪/切刀/投掷物/死亡/失信时禁止松键急停误发反向按键；恢复有效持枪后正常触发。
    {
        auto fake = std::make_shared<Fake>(); fake->activation = false;
        std::atomic<std::uint64_t> id{0};
        std::atomic<bool> weapon_valid{false};
        std::atomic<bool> session_trusted{true};
        AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
            [&] { return ++id; }, [] { return true; }, [&] {
                AutoStopWeaponContext ctx;
                ctx.required = true;
                ctx.valid = weapon_valid.load();
                ctx.generation = 1;
                ctx.canonical_id = ctx.valid ? "weapon_ak47" : "weapon_knife";
                ctx.trust_generation = 1;
                ctx.session_trusted = session_trusted.load();
                ctx.stop_required = true;
                return ctx;
            });
        AutoStopConfig config{true, 0};
        require(worker.start(config), "manual持枪约束回归启动失败");
        fake->physical(0); wait_for([&] { return fake->drained(); });
        // 切刀/投掷物：valid=false, session_trusted=true
        fake->physical(1); wait_for([&] { return fake->drained(); });
        fake->physical(0); wait_for([&] { return fake->drained(); });
        std::this_thread::sleep_for(40ms);
        require(fake->reports().empty() && worker.snapshot().requests == 0,
            "切刀或投掷物未持有效枪械时松键不得触发反向按键");
        // 死亡或切屏失信：valid=false, session_trusted=false
        session_trusted.store(false);
        fake->physical(8); wait_for([&] { return fake->drained(); });
        fake->physical(0); wait_for([&] { return fake->drained(); });
        std::this_thread::sleep_for(40ms);
        require(fake->reports().empty() && worker.snapshot().requests == 0,
            "死亡或切屏失信时松键不得触发反向按键");
        // 恢复健康持枪（AK-47）并等待自动恢复完成后，松键急停恢复触发反向按键。
        session_trusted.store(true);
        weapon_valid.store(true);
        wait_for([&] {
            const auto s = worker.snapshot();
            return s.weapon_context.valid && !s.recovery_pending;
        });
        fake->physical(1); wait_for([&] { return fake->drained(); });
        fake->physical(0);
        wait_for([&] { const auto reports = fake->reports(); return std::find(reports.begin(), reports.end(), 4) != reports.end(); });
        worker.stop();
    }
    // 取消反向的新D按下仍是下一轮合法arm，松D后应反A。
    {
        auto fake = std::make_shared<Fake>(); fake->activation = false;
        std::atomic<std::uint64_t> id{0};
        AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
            [&] { return ++id; }, [] { return true; });
        AutoStopConfig config{true, 0}; config.counter_hold_ms = 200;
        require(worker.start(config), "manual取消后重新arm启动失败");
        fake->physical(0); wait_for([&] { return fake->drained(); });
        fake->physical(1); wait_for([&] { return fake->drained(); });
        fake->physical(0); wait_for([&] { const auto reports = fake->reports(); return std::find(reports.begin(), reports.end(), 4) != reports.end(); });
        fake->physical(8); wait_for([&] { return fake->has_cleanup(); });
        const auto while_held = fake->reports().size();
        std::this_thread::sleep_for(20ms);
        require(fake->reports().size() == while_held, "新方向D保持期间不得反向");
        fake->physical(0);
        wait_for([&] { const auto reports = fake->reports(); return std::find(reports.begin(), reports.end(), 2) != reports.end(); });
        wait_for([&] { std::lock_guard lock(fake->mutex); return fake->cleanup_checks >= 3; });
        std::vector<int> nonzero;
        for (const int report : fake->reports()) if (report) nonzero.push_back(report);
        require(nonzero == std::vector<int>{4, 2} && !fake->has_masks(),
            "manual新按键取消后，下一次真实全松必须建立新反向且不继承旧方向");
        worker.stop();
    }
    // 等待通道时快速D按下又松开不能被最终全松快照掩盖。
    {
        auto fake = std::make_shared<Fake>(); fake->activation = false;
        auto arbiter = std::make_shared<AutoStopOutputArbiter>();
        std::atomic<std::uint64_t> id{0};
        AutoStopWorker worker(fake, arbiter, [] { return true; }, [&] { return ++id; }, [] { return true; });
        AutoStopConfig config{true, 0};
        require(worker.start(config), "manual等待期间复核启动失败");
        fake->physical(0); wait_for([&] { return fake->drained(); });
        fake->physical(1); wait_for([&] { return fake->drained(); });
        auto in_flight = arbiter->try_enter_cleanup();
        require(in_flight.owns_lock(), "manual复核必须真实占住输出通道");
        fake->physical(0); wait_for([&] { return id.load() > 0; });
        fake->physical_batch({8, 0});
        in_flight.unlock();
        wait_for([&] { return fake->drained(); });
        std::this_thread::sleep_for(100ms);
        const auto reports = fake->reports();
        require(std::none_of(reports.begin(), reports.end(), [](int mask) { return mask != 0; }),
            "等锁期间发生新DOWN到UP后，旧manual不得依据最终全松快照发出");
        require(!fake->has_masks() && worker.estimated_completion_id() == 0,
            "等待后取消不得安装屏蔽或授予开火");
        worker.stop();
    }

    // 旧显式构造、缺少focused、旧模型模式、未见健康全松都不得伪造manual。
    for (int mode = 0; mode < 7; ++mode) {
        auto fake = std::make_shared<Fake>(); fake->activation = false;
        std::atomic<std::uint64_t> id{0};
        std::function<std::uint64_t()> allocate;
        std::function<bool()> focused;
        if (mode != 0) allocate = [&] { return ++id; };
        if (mode != 1) focused = [] { return true; };
        AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; }, allocate, focused);
        AutoStopConfig config{mode != 4, 0}; config.use_counterpulse_timing = mode != 2;
        require(worker.start(config), "manual边界构造启动失败");
        if (mode != 3) fake->physical(0);
        if (mode != 4 && mode != 3) wait_for([&] { return fake->drained(); });
        fake->physical(mode == 6 ? 5 : 1);
        if (mode != 4) wait_for([&] { return fake->drained(); });
        if (mode == 5) { std::lock_guard lock(fake->mutex); fake->gap = true; }
        fake->physical(0);
        if (mode != 4) wait_for([&] { return fake->drained(); });
        std::this_thread::sleep_for(70ms);
        require(fake->reports().empty() && !fake->has_masks(), "manual缺资格不得输出");
        worker.stop();
    }

    // 新人工方向、暂停、失焦、事件缺口、End和共享故障应尽快停止当前反向。
    for (int ending = 0; ending < 6; ++ending) {
        auto fake = std::make_shared<Fake>(); fake->activation = false;
        auto arbiter = std::make_shared<AutoStopOutputArbiter>();
        std::atomic<std::uint64_t> id{0}; std::atomic<bool> focused{true};
        AutoStopWorker worker(fake, arbiter, [] { return true; }, [&] { return ++id; }, [&] { return focused.load(); });
        AutoStopConfig config{true, 0}; config.counter_hold_ms = 200;
        require(worker.start(config), "manual取消启动失败");
        fake->physical(0); wait_for([&] { return fake->drained(); });
        fake->physical(1); wait_for([&] { return fake->drained(); });
        fake->physical(0); wait_for([&] { const auto reports = fake->reports(); return std::find(reports.begin(), reports.end(), 4) != reports.end(); });
        if (ending == 0) fake->physical(8);
        else if (ending == 1) worker.set_paused(true);
        else if (ending == 2) focused = false;
        else if (ending == 3) { std::lock_guard lock(fake->mutex); fake->gap = true; }
        else if (ending == 4) { std::lock_guard lock(fake->mutex); fake->end = true; }
        else arbiter->latch_output_fault();
        wait_for([&] { return fake->has_cleanup(); });
        require(fake->released() && worker.estimated_completion_id() == 0 && !fake->has_masks(),
            "manual取消须清掉软件键且不接管物理方向");
        {
            std::lock_guard lock(fake->mutex);
            const auto reverse = std::find(fake->software.begin(), fake->software.end(), 4);
            const auto index = static_cast<std::size_t>(reverse - fake->software.begin());
            require(fake->cleanup_at < fake->software_ack[index] + 200ms,
                "manual取消不能等完整反向时长才清理");
        }
        const auto reports = fake->reports().size();
        std::this_thread::sleep_for(30ms);
        require(fake->reports().size() == reports, "manual取消后不能补发旧边沿");
        worker.stop();
    }

    // 按键急停接管内的真实释放不排队补发manual。
    {
        auto fake = std::make_shared<Fake>(); fake->activation = false;
        std::atomic<std::uint64_t> id{0};
        AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
            [&] { return ++id; }, [] { return true; });
        AutoStopConfig config{true, 5};
        require(worker.start(config), "manual抑制启动失败");
        fake->physical(0); wait_for([&] { return fake->drained(); });
        fake->physical(1); wait_for([&] { return fake->drained(); });
        publish_present_target(worker, Clock::now() + 1s);
        { std::lock_guard lock(fake->mutex); fake->activation = true; }
        wait_for([&] { return fake->has_masks() && fake->has_software(); });
        fake->physical(0); wait_for([&] { return fake->drained(); });
        { std::lock_guard lock(fake->mutex); fake->activation = false; }
        wait_for([&] { return fake->has_cleanup(); });
        const auto reports = fake->reports().size();
        std::this_thread::sleep_for(100ms);
        require(fake->reports().size() == reports, "按键急停接管期间的释放不得延迟补发manual");
        worker.stop();
    }
    // manual反向时，用户重新按方向并获得热键与目标资格，应先清理再安装屏蔽。
    {
        auto fake = std::make_shared<Fake>(); fake->activation = false;
        std::atomic<std::uint64_t> id{0};
        std::atomic<bool> cleaned_before_mask{true};
        AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
            [&] { return ++id; }, [] { return true; });
        AutoStopConfig config{true, 5}; config.counter_hold_ms = 200;
        require(worker.start(config), "manual抢占启动失败");
        fake->physical(0); wait_for([&] { return fake->drained(); });
        fake->physical(9); wait_for([&] { return fake->drained(); });
        fake->physical(0); wait_for([&] { const auto reports = fake->reports(); return std::find(reports.begin(), reports.end(), 6) != reports.end(); });
        { std::lock_guard lock(fake->mutex);
            fake->after_mask = [&](std::size_t) { if (!fake->has_cleanup()) cleaned_before_mask = false; };
        }
        publish_present_target(worker, Clock::now() + 1s);
        { std::lock_guard lock(fake->mutex); fake->activation = true; }
        fake->physical(8);
        wait_for([&] { return fake->has_masks(); });
        require(cleaned_before_mask && fake->has_cleanup(), "热键抢占manual必须先清理旧软件键再安装屏蔽");
        worker.stop();
    }
}

void ready(AutoStopWorker& worker, const std::shared_ptr<Fake>& fake) {
    fake->physical(0);
    wait_for([&] { return worker.snapshot().status == AutoStopStatus::READY; });
    fake->physical(1);
    wait_for([&] { return fake->drained(); });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
}
}
void manual_fire_retains_stop_contracts() {
    for (int ending = 0; ending < 8; ++ending) {
        auto fake = std::make_shared<Fake>();
        auto arbiter = std::make_shared<AutoStopOutputArbiter>();
        std::atomic<std::uint64_t> id{0}, generation{1};
        std::atomic<bool> valid{true}, focused{true}, block_context{false}, context_entered{false};
        AutoStopWorker worker(fake, arbiter, [] { return true; }, [&] { return ++id; },
            [&] { return focused.load(); }, [&] {
                if (block_context.load()) {
                    context_entered = true;
                    while (block_context.load()) std::this_thread::yield();
                }
                return AutoStopWeaponContext{true, valid.load(), generation.load(), "ak47"};
            });
        AutoStopConfig config{true, 5}; config.cycle_enabled = true;
        require(worker.start(config), "人工开火保持回归启动");
        ready(worker, fake);
        publish_present_target(worker, Clock::now() + std::chrono::seconds(2));
        worker.publish_tracking_target(Clock::now() + std::chrono::seconds(2));
        wait_for([&] { return worker.estimated_completion_id() != 0; });
        const auto stop_id = worker.estimated_completion_id();
        require(!worker.retain_for_manual_fire(stop_id), "没有物理左键不得声明人工接管");
        { std::lock_guard lock(fake->mutex); fake->extra_keys[1] = true; }
        require(!worker.retain_for_manual_fire(stop_id + 1), "人工接管不能冒用其他请求");
        require(worker.retain_for_manual_fire(stop_id), "物理左键可接管当前已完成急停");
        require(!worker.resume_movement(stop_id, Clock::now()), "人工保持拒绝点射归还");
        { std::lock_guard lock(fake->mutex); fake->extra_keys[1] = false; fake->activation = false; }
        worker.publish_target({}, AutoStopBlockReason::CROSSHAIR_OUTSIDE_TARGET);
        const auto deadline = Clock::now() + std::chrono::milliseconds(650);
        while (Clock::now() < deadline) {
            worker.publish_tracking_target(Clock::now() + std::chrono::milliseconds(50));
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
        }
        require(!fake->released() && worker.estimated_completion_id() == stop_id &&
            worker.snapshot().cycle_count == 0, "人工接管后松开两个键仍保持原急停且不归还移动");
        if (ending == 0) worker.publish_tracking_target({});
        if (ending == 1) worker.publish_tracking_target(Clock::now() - std::chrono::milliseconds(1));
        if (ending == 2) valid = false; // Runtime将换弹、死亡映射为无效武器上下文。
        if (ending == 3) ++generation;
        if (ending == 4) focused = false;
        if (ending == 5) worker.cancel(stop_id);
        if (ending == 6) { std::lock_guard lock(fake->mutex); fake->end = true; }
        if (ending == 7) {
            // 阻塞在外部上下文读取，不占worker mutex；主线程仍能发布真实期限。
            worker.publish_tracking_target(Clock::now() + std::chrono::seconds(1));
            block_context = true;
            wait_for([&] { return context_entered.load(); });
            const auto expired_at = Clock::now() + std::chrono::milliseconds(20);
            worker.publish_tracking_target(expired_at);
            std::this_thread::sleep_until(expired_at + std::chrono::milliseconds(1));
            worker.publish_tracking_target(Clock::now() + std::chrono::seconds(1));
            block_context = false;
        }
        wait_for([&] {
            if (ending >= 2) worker.publish_tracking_target(Clock::now() + std::chrono::milliseconds(50));
            return fake->released() && worker.estimated_completion_id() == 0;
        });
        require(worker.snapshot().requests == 1 && worker.snapshot().cycle_count == 0,
            "人工保持结束只清理原请求，不恢复点射周期或分配新请求");
        worker.stop();
    }
}

void target_loss_releases_hold(bool hud_reference = false) {
    using namespace std::chrono_literals;
    for (int mode = 0; mode < 5; ++mode) {
        auto fake = std::make_shared<Fake>();
        std::atomic<std::uint64_t> id{0};
        AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
            [&] { return ++id; }, [] { return true; });
        AutoStopConfig config{true, 5}; config.cycle_enabled = true;
        config.experimental_hud_model = hud_reference;
        require(worker.start(config), "目标消失回归启动");
        ready(worker, fake);
        worker.publish_tracking_target(Clock::now() + 1s);
        publish_present_target(worker, Clock::now() + 1s);
        wait_for([&] { return worker.estimated_completion_id() != 0; });
        const auto previous_id = worker.estimated_completion_id();
        // 仅准星离开准入范围仍有真实人物：不应归还正在持有的急停。
        worker.publish_target({}, AutoStopBlockReason::CROSSHAIR_OUTSIDE_TARGET);
        std::this_thread::sleep_for(15ms);
        require(!fake->released(), "仅离开准入范围不能冒充目标消失");
        if (mode >= 3) {
            { std::lock_guard lock(fake->mutex); fake->before_cleanup = [&] {
                worker.publish_tracking_target({});
                if (mode == 4) worker.publish_tracking_target(Clock::now() + 1s);
            }; }
            require(worker.resume_movement(previous_id, Clock::now()), "目标消失穿插已确认点射归还");
        } else worker.publish_tracking_target(mode == 0 ? Clock::time_point{} : Clock::now() + 10ms);
        if (mode == 2) {
            std::lock_guard lock(fake->mutex); fake->cleanup_fails = true;
        }
        const auto deadline = Clock::now() + 200ms;
        while (Clock::now() < deadline && (mode == 2 ? !worker.snapshot().cleanup_unknown : !fake->released()))
            std::this_thread::sleep_for(1ms);
        require(worker.estimated_completion_id() == 0 &&
            (mode == 2 ? worker.snapshot().cleanup_unknown : fake->released()),
            "持续许可键下目标消失或跟踪过期必须撤销急停并尝试归还方向键");
        if (mode != 2) {
            require(!worker.snapshot().recovery_pending, "正常目标消失清理ACK后不要求松许可键");
            worker.publish_tracking_target(Clock::now() + 1s);
            publish_present_target(worker, Clock::now() + 1s);
            wait_for([&] { return worker.estimated_completion_id() > previous_id; });
        } else {
            worker.publish_tracking_target(Clock::now() + 1s);
            publish_present_target(worker, Clock::now() + 1s);
            std::this_thread::sleep_for(20ms);
            require(worker.snapshot().status == AutoStopStatus::FAULT && worker.estimated_completion_id() == 0,
                "清理UNKNOWN后新目标不能解除故障或重复制动");
        }
        worker.stop();
    }
}

void tracking_target_loss_hold() {
    using namespace std::chrono_literals;
    for (const bool hud_reference : {false, true}) {
        auto fake = std::make_shared<Fake>();
        std::atomic<std::uint64_t> id{0};
        AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
            [&] { return ++id; }, [] { return true; });
        AutoStopConfig config{true, 5}; config.cycle_enabled = true;
        config.experimental_hud_model = hud_reference;
        worker.set_diagnostics_enabled(true);
        require(worker.start(config), "目标丢失有界保持启动失败");
        ready(worker, fake);
        publish_present_target(worker, Clock::now() + 2s);
        wait_for([&] { return worker.estimated_completion_id() != 0; });
        const auto first_id = worker.estimated_completion_id();
        const auto reports_before = fake->reports();
        // 单帧闪烁：丢失期间资格归零，但短窗口内恢复目标沿用同一制动。
        worker.publish_tracking_target({});
        require(worker.estimated_completion_id() == 0, "目标丢失期间不得继续提供估计开火资格");
        spin_for(5ms);
        publish_present_target(worker, Clock::now() + 2s);
        require(worker.estimated_completion_id() == first_id && !fake->has_cleanup() &&
            fake->reports() == reports_before && worker.snapshot().canceled == 0,
            "短窗口内恢复目标必须沿用同一制动，不取消、不重建、不归还方向");
        // 真正丢失超过有界窗口：窗口内仍保持制动，窗口结束才撤销并归还。
        worker.publish_tracking_target({});
        require(worker.estimated_completion_id() == 0, "目标丢失后估计资格必须立即归零");
        spin_for(5ms);
        require(!fake->released(), "有界窗口内必须保持制动和方向接管");
        wait_for([&] { return fake->released() && worker.estimated_completion_id() == 0; });
        // 只按事件顺序验证契约：丢失必须取消原请求，且此后无新目标时不得重新分配请求。
        std::uint64_t lost_sequence = 0;
        for (const auto& event : worker.execution_log().events)
            if (event.kind == AutoStopExecutionKind::CANCELED && std::string_view(event.reason) == "tracking_target_lost")
                lost_sequence = event.sequence;
        require(lost_sequence != 0, "有界保持结束必须记录tracking_target_lost取消原因");
        for (const auto& event : worker.execution_log().events)
            require(!(event.kind == AutoStopExecutionKind::REQUEST_STARTED && event.sequence > lost_sequence),
                "目标丢失取消后不得在无新目标时重新分配请求");
        // 恢复目标后重新准入并分配新请求。
        publish_present_target(worker, Clock::now() + 2s);
        wait_for([&] { return worker.estimated_completion_id() > first_id; });
        require(fake->reports().size() > reports_before.size(), "恢复目标后必须重新制动");
        // 跟踪先撤销，扳机随后确认UP并归还旧编号。不要等到自动重核后才检查取消归因。
        const auto second_id = worker.estimated_completion_id();
        worker.publish_tracking_target({});
        require(!worker.estimated_completion_id(), "跟踪失效时旧资格必须归零");
        worker.cancel(second_id);
        wait_for([&] { return fake->released() && worker.snapshot().canceled >= 2; });
        bool lost = false;
        for (const auto& event : worker.execution_log().events) {
            if (event.kind != AutoStopExecutionKind::CANCELED || event.request_id != second_id) continue;
            lost = std::string_view(event.reason) == "tracking_target_lost";
            if (!lost) std::cerr << "跟踪撤销后UP取消原因=" << event.reason << '\n';
        }
        require(lost && !worker.snapshot().recovery_pending,
            "跟踪撤销窗口中的同编号UP应按普通失去目标清理");
        worker.stop();
    }
}

void weapon_without_stop_skips_braking() {
    using namespace std::chrono_literals;
    auto fake = std::make_shared<Fake>();
    std::atomic<std::uint64_t> id{0};
    std::atomic<bool> stop_required{false};
    AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
        [&] { return ++id; }, [] { return true; }, [&] {
            AutoStopWeaponContext context;
            context.required = true;
            context.valid = true;
            context.generation = 1;
            context.canonical_id = "weapon_smg";
            context.trust_generation = 1;
            context.session_trusted = true;
            context.stop_required = stop_required.load();
            return context;
        });
    AutoStopConfig config{true, 5}; config.cycle_enabled = true;
    require(worker.start(config), "跑打武器跳过急停回归启动");
    ready(worker, fake);
    fake->physical(2);
    wait_for([&] { return fake->drained(); });
    publish_present_target(worker, Clock::now() + 2s);
    std::this_thread::sleep_for(80ms);
    require(worker.snapshot().requests == 0 && !fake->has_masks() && !fake->has_cleanup() && fake->released(),
        "冲锋枪/霰弹枪目标存在时不得建立急停或屏蔽方向键");
    // 切回步枪类：急停恢复，目标合格时重新建立完整制动。
    stop_required = true;
    wait_for([&] { return worker.snapshot().weapon_context.stop_required; });
    publish_present_target(worker, Clock::now() + 2s);
    wait_for([&] { return worker.estimated_completion_id() != 0; });
    require(worker.snapshot().requests >= 1, "切回步枪类后应恢复急停");
    worker.stop();
}

void trigger_idle_contracts() {
    auto fake = std::make_shared<Fake>();
    std::atomic<std::uint64_t> id{0};
    const auto test_thread = std::this_thread::get_id();
    std::atomic<int> inject{0};
    fake->before_wasd_read = [&] {
        if (std::this_thread::get_id() != test_thread) return;
        const int mode = inject.exchange(0);
        if (mode == 1) fake->physical(0);
        if (mode == 2) fake->physical_batch({2, 0});
    };
    AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
        [&] { return ++id; }, [] { return true; });
    AutoStopConfig config{true, 5};
    require(worker.start(config), "扳机空闲消费屏障回归启动");
    fake->physical(0);
    InputSnapshot input;
    wait_for([&] { fake->poll_input(input); return worker.idle_for_trigger(input); });
    // 鼠标全量序号与WASD游标不是同一时间线，不能要求两者逐报告相等。
    input.sequence += 100000;
    wait_for([&] { return worker.idle_for_trigger(input); });
    inject = 1;
    wait_for([&] { return worker.idle_for_trigger(input); });
    require(inject == 0, "重复零报告须经副游标验证且不永久阻塞原地扳机");
    inject = 2;
    bool accepted_unprocessed = false;
    wait_for([&] {
        const bool accepted = worker.idle_for_trigger(input);
        if (inject == 0) { accepted_unprocessed = accepted; return true; }
        return false;
    });
    require(!accepted_unprocessed, "新按下再松开不能被最终零键洗掉未消费事件");
    wait_for([&] { return worker.snapshot().requests == 1 && fake->released() &&
        worker.snapshot().status != AutoStopStatus::BRAKING; });
    wait_for([&] { fake->poll_input(input); return worker.idle_for_trigger(input); });
    require(worker.estimated_completion_id() == 0 && !worker.snapshot().cleanup_unknown,
        "人工松键制动及清理完成即恢复空闲，不要求独立急停完成ID");
    input.virtual_keys[0x23] = true;
    require(!worker.idle_for_trigger(input), "原地不能绕过End急停");
    input.virtual_keys[0x23] = false;
    input.virtual_keys[0x51] = true;
    require(!worker.idle_for_trigger(input), "原地不能绕过救援按键");
    input.virtual_keys[0x51] = false;
    worker.set_paused(true);
    require(!worker.idle_for_trigger(input), "原地不能绕过暂停");
    worker.stop();
    require(!worker.idle_for_trigger(input), "停止owner不再发布空闲事实");
}

void hud_trigger_idle_after_weapon_cleanup() {
    using namespace std::chrono_literals;
    auto fake = std::make_shared<Fake>();
    std::atomic<std::uint64_t> id{0};
    AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
        [&] { return ++id; }, [] { return true; }, [] {
            return AutoStopWeaponContext{true, true, 1, "ak47", 67, true};
        });
    AutoStopConfig config{true, 5};
    config.experimental_hud_model = true;
    config.release_virtual_keys = {51};
    require(worker.start(config), "HUD近期松键空闲资格回归启动");
    fake->physical(0);
    InputSnapshot input;
    wait_for([&] { fake->poll_input(input); return worker.idle_for_trigger(input); });
    require(worker.snapshot().requests == 0 && fake->reports().empty(), "真实初始零无需额外制动或固定等待");
    fake->physical(1);
    wait_for([&] { return fake->drained(); });
    std::this_thread::sleep_for(220ms);
    // 可信切枪清理会清除旧松键武装，却继续承接真实W输入；不能随后补发旧W反向。
    { std::lock_guard lock(fake->mutex); fake->extra_keys[51] = true; }
    wait_for([&] { return worker.snapshot().rescue_succeeded == 1; });
    require(!worker.snapshot().recovery_pending && fake->released(), "可信切枪清理须保留健康连续输入");
    { std::lock_guard lock(fake->mutex); fake->extra_keys[51] = false; }
    const auto reports_before_release = fake->reports();
    const auto released_at = Clock::now();
    fake->physical(0);
    wait_for([&] { return fake->drained(); });
    std::this_thread::sleep_until(released_at + 104ms);
    fake->poll_input(input);
    require(!worker.idle_for_trigger(input), "真实方向全松104ms仍有模型余量，不能伪造无需急停资格");
    require(worker.snapshot().requests == 0 && fake->reports() == reports_before_release && fake->released(),
        "旧松键边沿不得补反向，也不得为等待自然减速新增请求或输出");
    wait_for([&] { fake->poll_input(input); return worker.idle_for_trigger(input); });
    require(worker.snapshot().requests == 0 && worker.estimated_completion_id() == 0 &&
        fake->reports() == reports_before_release && fake->released(),
        "模型自然归零后恢复原地资格，不伪造制动完成编号且不增加键盘输出");
    worker.stop();
}

void hud_threshold_worker_contracts() {
    using namespace std::chrono_literals;
    for (bool calibrated : {false, true}) {
        auto fake = std::make_shared<Fake>();
        std::atomic<std::uint64_t> id{0};
        AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
            [&] { return ++id; }, [] { return true; }, [] {
                return AutoStopWeaponContext{true, true, 1, "ak47", 67, true};
            });
        AutoStopConfig config{true, 5};
        config.experimental_hud_model = config.calibrated_speed_shadow = true;
        config.ak47_stable_speed = calibrated ? 65 : 0;
        require(worker.start(config), "标定制动专项启动失败");
        fake->physical(0);
        wait_for([&] { return worker.snapshot().speed_shadow_model_valid; });
        // 快照刚读完即出现新方向，下一次轮询核对后仍应能建立运动证据。
        fake->press_after_poll = 8;
        wait_for([&] { return worker.snapshot().speed_shadow_horizontal_speed >= 200; });
        publish_present_target(worker, Clock::now() + 2s);
        wait_for([&] { return worker.estimated_completion_id() != 0; });
        const auto state = worker.snapshot();
        require(state.ak47_target_speed == (calibrated ? 60 : 0),
            "生产 Worker 须将当前 AK 身份与实测档传递到横移请求");
        require(!state.fire_permitted && !state.stop_evidence_available &&
            state.completion_ready_ns - state.counter_release_ack_ns == 18000000 &&
            fake->reports() == std::vector<int>({0, 2, 0}),
            "满速横移保留反向、归零与等待，不授予独立开火许可");
        worker.stop();
        require(fake->released(), "标定专项结束必须归还按键");
    }
}

void hud_threshold_worker_rechecks_speed() {
    using namespace std::chrono_literals;
    auto fake = std::make_shared<Fake>();
    std::atomic<std::uint64_t> id{0};
    AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
        [&] { return ++id; }, [] { return true; }, [] {
            return AutoStopWeaponContext{true, true, 1, "ak47", 67, true};
        });
    AutoStopConfig config{true, 5};
    config.experimental_hud_model = config.calibrated_speed_shadow = true;
    config.ak47_stable_speed = 69;
    require(worker.start(config), "标定复核专项启动失败");
    fake->physical(0);
    wait_for([&] {
        const auto s = worker.snapshot();
        return s.speed_shadow_model_valid && s.speed_shadow_mode_stable;
    });
    // 在 Worker 本轮读取输入快照前发布目标：方向键按下后的下一轮才具备完整一致的方向证据。
    fake->before_poll = [&] {
        bool pressed = false;
        {
            std::lock_guard lock(fake->mutex);
            pressed = fake->held == 8;
        }
        if (pressed) publish_present_target(worker, Clock::now() + 3s);
    };
    fake->press_after_poll = 8;
    wait_for([&] {
        const auto s = worker.snapshot();
        return s.ak47_threshold_used && worker.estimated_completion_id() != 0;
    });
    fake->before_poll = {};
    const auto state = worker.snapshot();
    require(state.ak47_target_speed == 64 && state.ak47_threshold_used &&
        state.speed_shadow_horizontal_speed <= 64.0 && fake->reports() == std::vector<int>({0}),
        "短横移应由标定阈值免反向完成，并携带本次目标");
    require(worker.estimated_completion_id() != 0, "达标影子有效时估计完成编号可用");
    {
        std::lock_guard lock(fake->mutex);
        fake->extra_keys[0x10] = true;
    }
    wait_for([&] { return worker.estimated_completion_id() == 0; });
    require(worker.snapshot().ak47_threshold_used && worker.snapshot().status == AutoStopStatus::ESTIMATED,
        "模式过渡只撤销估计完成编号，不伪造完成或重新制动");
    {
        std::lock_guard lock(fake->mutex);
        fake->extra_keys[0x10] = false;
    }
    wait_for([&] { return worker.estimated_completion_id() != 0; });
    {
        std::lock_guard lock(fake->mutex);
        fake->end = true;
    }
    wait_for([&] { return worker.estimated_completion_id() == 0; });
    worker.stop();
    require(fake->released(), "标定复核专项结束必须归还按键");
}

void hud_threshold_worker_ack_window_recheck() {
    using namespace std::chrono_literals;
    auto fake = std::make_shared<Fake>();
    std::atomic<std::uint64_t> id{0};
    AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
        [&] { return ++id; }, [] { return true; }, [] {
            return AutoStopWeaponContext{true, true, 1, "ak47", 67, true};
        });
    AutoStopConfig config{true, 5};
    config.experimental_hud_model = config.calibrated_speed_shadow = true;
    config.ak47_stable_speed = 69;
    require(worker.start(config), "ACK窗口复核专项启动失败");
    fake->physical(0);
    wait_for([&] {
        const auto s = worker.snapshot();
        return s.speed_shadow_model_valid && s.speed_shadow_mode_stable;
    });
    fake->after_first_software = [&] {
        std::lock_guard lock(fake->mutex);
        fake->extra_keys[0x10] = true;
    };
    fake->before_poll = [&] {
        bool pressed = false;
        {
            std::lock_guard lock(fake->mutex);
            pressed = fake->held == 8;
        }
        if (pressed) publish_present_target(worker, Clock::now() + 3s);
    };
    fake->press_after_poll = 8;
    wait_for([&] { return !fake->reports().empty(); });
    fake->after_first_software = {};
    fake->before_poll = {};
    wait_for([&] { return fake->reports().size() >= 2; });
    const auto reports = fake->reports();
    const auto state = worker.snapshot();
    require(reports[0] == 0 && reports[1] == 2 && !state.ak47_threshold_used && state.ak47_target_speed == 0,
        "首个零报告发送窗口内按下模式键，不得免反向越过阈值，必须回退旧反向流程");
    worker.stop();
    require(fake->released(), "ACK窗口复核专项结束必须归还按键");
}

void hud_speed_shadow_snapshot_contracts() {
    using namespace std::chrono_literals;
    auto fake = std::make_shared<Fake>();
    std::atomic<std::uint64_t> id{0};
    AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
        [&] { return ++id; }, [] { return true; }, [] {
            return AutoStopWeaponContext{true, true, 1, "ak47", 67, true};
        });
    AutoStopConfig config{true, 5};
    config.experimental_hud_model = true;
    config.calibrated_speed_shadow = true;
    require(worker.start(config), "P4速度影子worker启动失败");
    fake->physical(0);
    wait_for([&] { return worker.snapshot().speed_shadow_model_valid; });
    const auto idle = worker.snapshot();
    require(idle.speed_shadow_enabled && idle.speed_shadow_model_valid &&
                idle.speed_shadow_mode_stable && idle.speed_shadow_horizontal_speed == 0.0 &&
                idle.speed_shadow_would_allow,
            "worker影子静止且模式稳定时显示只读速度资格");
    fake->physical(1);
    wait_for([&] {
        const auto snapshot = worker.snapshot();
        return snapshot.speed_shadow_model_valid && snapshot.speed_shadow_horizontal_speed > 100.0;
    });
    const auto moving = worker.snapshot();
    require(!moving.speed_shadow_would_allow, "worker影子在W速度超阈值后不得给资格");
    {
        std::lock_guard lock(fake->mutex);
        fake->extra_keys[0x11] = true;
    }
    wait_for([&] { return !worker.snapshot().speed_shadow_mode_stable; });
    const auto transition = worker.snapshot();
    require(!transition.speed_shadow_model_valid && !transition.speed_shadow_would_allow &&
                transition.speed_shadow_horizontal_speed > 50.0,
            "worker影子在Ctrl切换后立即失效且不瞬间钳速");
    wait_for([&] { return worker.snapshot().speed_shadow_mode_stable; });
    const auto settled = worker.snapshot();
    require(settled.speed_shadow_model_valid && settled.speed_shadow_horizontal_speed > 72.9 &&
                settled.speed_shadow_horizontal_speed <= 73.2 &&
                !settled.speed_shadow_would_allow,
            "worker影子稳定在蹲下速度且仍高于整数阈值");
    worker.stop();
    require(fake->reports().empty(), "只读影子不得产生键盘输出");
}

void hud_speed_shadow_non_stop_and_gap_contracts() {
    using namespace std::chrono_literals;
    auto fake = std::make_shared<Fake>();
    std::atomic<std::uint64_t> id{0};
    AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
        [&] { return ++id; }, [] { return true; }, [] {
            return AutoStopWeaponContext{true, true, 1, "p90", 67, true, false};
        });
    AutoStopConfig config{true, 5};
    config.experimental_hud_model = true;
    config.calibrated_speed_shadow = true;
    require(worker.start(config), "P4速度影子非急停类worker启动失败");
    fake->physical(0);
    wait_for([&] { return worker.snapshot().speed_shadow_model_valid; });
    require(worker.snapshot().speed_shadow_accurate_speed == 78,
            "P4 影子对P90使用230×34%的整数阈值78");
    fake->physical(1);
    wait_for([&] {
        const auto snapshot = worker.snapshot();
        return snapshot.speed_shadow_model_valid && snapshot.speed_shadow_horizontal_speed > 100.0;
    });
    require(!worker.snapshot().speed_shadow_would_allow,
            "跑打类武器超过阈值时P4影子也不得给资格");
    {
        std::lock_guard lock(fake->mutex);
        fake->gap = true;
    }
    wait_for([&] { return !worker.snapshot().speed_shadow_model_valid; });
    require(worker.snapshot().speed_shadow_enabled &&
                !worker.snapshot().speed_shadow_would_allow,
            "事件缺口必须使P4影子失效且不保留旧资格");
    {
        std::lock_guard lock(fake->mutex);
        fake->gap = false;
    }
    fake->physical(0);
    wait_for([&] { return worker.snapshot().speed_shadow_model_valid; });
    worker.stop();
    require(fake->reports().empty(), "非急停类影子探针不得产生键盘输出");
}

void weapon_session_recovery_contracts(bool hud_reference = false) {
    for (int scenario = 0; scenario < 9; ++scenario) {
        auto fake = std::make_shared<Fake>();
        std::atomic<std::uint64_t> id{0};
        std::atomic<int> stage{0};
        AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
            [&] { return ++id; }, [] { return true; }, [&] {
                const auto step = stage.load();
                return AutoStopWeaponContext{true, step != 1 || scenario == 1,
                    static_cast<std::uint64_t>(step + 1), step != 0 && scenario == 1 ? "deagle" : "ak47",
                    step != 0 && scenario == 2 ? 2u : 1u, !(step != 0 && scenario == 3)};
            });
        AutoStopConfig config{true, 5}; config.cycle_enabled = true;
        config.experimental_hud_model = hud_reference;
        require(worker.start(config), "可信武器暂停恢复回归启动");
        ready(worker, fake);
        publish_present_target(worker, Clock::now() + std::chrono::seconds(2));
        if (scenario == 6) wait_for([&] { return fake->has_software(); });
        else wait_for([&] { return worker.estimated_completion_id() != 0; });
        const auto old_id = worker.estimated_completion_id();
        if (scenario == 4) { std::lock_guard<std::mutex> lock(fake->mutex); fake->cleanup_fails = true; }
        if (scenario == 7) { std::lock_guard<std::mutex> lock(fake->mutex); fake->cleanup_report_mode = 2; }
        if (scenario == 8) {
            worker.publish_tracking_target(Clock::now() + std::chrono::seconds(2));
            { std::lock_guard<std::mutex> lock(fake->mutex); fake->extra_keys[1] = true; }
            require(worker.retain_for_manual_fire(old_id), "先建立人工接管再验证武器变化保护");
        }
        if (scenario == 5) { std::lock_guard<std::mutex> lock(fake->mutex); fake->extra_keys[0x32] = true; }
        else stage = 1;
        wait_for([&] { return worker.snapshot().canceled != 0; });
        require(worker.estimated_completion_id() == 0, "正常武器暂停同样撤销旧完成资格");
        require(!worker.resume_movement(old_id, Clock::now()), "不能归还跨武器旧完成编号");
        if ((scenario >= 2 && scenario <= 4) || scenario >= 7) {
            require(worker.snapshot().recovery_pending || worker.snapshot().cleanup_unknown,
                "信任换代、中断及未知清理不能自动恢复");
        } else {
            require(!worker.snapshot().recovery_pending, (std::string("可信武器恢复锁存，scenario=") + std::to_string(scenario)).c_str());
            require(worker.snapshot().requests == 1, "新武器不能继承旧目标资格");
            if (scenario == 5) { std::lock_guard<std::mutex> lock(fake->mutex); fake->extra_keys[0x32] = false; }
            stage = 2;
            wait_for([&] { return worker.snapshot().weapon_context.generation == 3; });
            require(worker.snapshot().requests == 1, "武器恢复仍需重新发布目标");
            publish_present_target(worker, Clock::now() + std::chrono::seconds(2));
            wait_for([&] { return worker.estimated_completion_id() > old_id; });
            require(!worker.snapshot().recovery_pending, "持续按键重新完成新一轮急停");
        }
        worker.stop();
    }
}

void held_direction_after_overlap_brakes() {
    using namespace std::chrono_literals;
    for (const bool initially_masked : {false, true}) for (const std::uint8_t held : {2, 3, 8}) {
        auto fake = std::make_shared<Fake>();
        std::atomic<std::uint64_t> id{0};
        AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
            [&] { return ++id; }, [] { return true; });
        AutoStopConfig config{true, 5}; config.cycle_enabled = true;
        require(worker.start(config), "持续方向重叠后H40完整制动回归启动");
        ready(worker, fake);
        fake->physical_batch({2, 10});
        wait_for([&] { return fake->drained(); });
        if (initially_masked) {
            publish_present_target(worker, Clock::now() + 2s);
            wait_for([&] { return worker.snapshot().status == AutoStopStatus::MASKED; });
            require(worker.estimated_completion_id() == 0 && fake->reports() == std::vector<int>({0}),
                "当前AD仍重叠只能零报告保持，不能估算制动或授予完成编号");
        }
        fake->physical(held);
        wait_for([&] { return fake->drained(); });
        publish_present_target(worker, Clock::now() + 2s);
        const auto deadline = Clock::now() + 300ms;
        while (Clock::now() < deadline && worker.estimated_completion_id() == 0)
            std::this_thread::sleep_for(1ms);
        require(worker.estimated_completion_id() != 0,
            "连续AD重叠解除后持续许可和方向必须完整制动，不能永久MASKED等全松");
        const auto first = worker.estimated_completion_id();
        const auto inverse = static_cast<int>(((held & 1) << 2) | ((held & 4) >> 2) |
            ((held & 2) << 2) | ((held & 8) >> 2));
        auto expected = initially_masked ? std::vector<int>({0, 0, inverse, 0}) : std::vector<int>({0, inverse, 0});
        require(fake->reports() == expected,
            "首次完成编号必须对应完整zero反向zero，不能给MASKED直接授资格");
        require(worker.resume_movement(first, Clock::now() + 20ms), "固定时序首轮归还请求");
        wait_for([&] { return worker.snapshot().cycle_count == 1; });
        wait_for([&] { return worker.estimated_completion_id() > first; });
        expected.insert(expected.end(), {0, inverse, 0});
        require(fake->reports() == expected && !worker.snapshot().recovery_pending,
            "持续同方向的第二轮仍完整制动，不在点射清理后重新锁许可或丢失资格");
        worker.stop();
    }
    for (int failure = 0; failure < 5; ++failure) {
        auto fake = std::make_shared<Fake>();
        std::atomic<std::uint64_t> id{0};
        AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
            [&] { return ++id; }, [] { return true; });
        if (failure == 0) fake->physical(8);
        require(worker.start(AutoStopConfig{true, 5}), "当前方向不得越过输入信任断点");
        if (failure != 0) {
            ready(worker, fake);
            fake->physical_batch({2, 10});
            wait_for([&] { return fake->drained(); });
            std::lock_guard lock(fake->mutex);
            if (failure == 1) ++fake->sequence;
            fake->held = 8;
            fake->events.push_back({8, failure != 3, failure == 2 ? 2u : 1u,
                ++fake->sequence, failure == 4 ? 1 : clock_ns()});
        }
        wait_for([&] { return fake->drained(); });
        publish_present_target(worker, Clock::now() + 1s);
        wait_for([&] { return worker.snapshot().block_reason == AutoStopBlockReason::INPUT_HISTORY; });
        require(worker.estimated_completion_id() == 0 && !fake->has_masks() && !fake->has_software(),
            "启动持键、序号缺口、epoch改变、无效报告及时间倒退不能借当前方向生成H40输出");
        worker.stop();
    }
    {
        auto fake = std::make_shared<Fake>();
        std::atomic<std::uint64_t> id{0};
        AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
            [&] { return ++id; }, [] { return true; });
        require(worker.start(AutoStopConfig{true, 5}), "冲突解除清理UNKNOWN回归");
        ready(worker, fake); fake->physical_batch({2, 10});
        wait_for([&] { return fake->drained(); });
        publish_present_target(worker, Clock::now() + 1s);
        wait_for([&] { return worker.snapshot().status == AutoStopStatus::MASKED; });
        { std::lock_guard lock(fake->mutex); fake->cleanup_fails = true; }
        fake->physical(8);
        wait_for([&] { return worker.snapshot().status == AutoStopStatus::FAULT; });
        require(worker.estimated_completion_id() == 0 && fake->reports() == std::vector<int>({0}),
            "冲突解除清理未ACK不得建立新反向计划或放行旧MASKED编号");
        worker.stop();
    }
}

void stationary_edge_contracts() {
    using namespace std::chrono_literals;
    enum class Edge { CLEAN, EARLY, REPEAT, TRACKING, SWITCH, MOVING_REPEAT, MOVING_TRACKING, EXPIRED, ALLOCATING };
    bool transitions_ok = true;
    for (const auto edge : {Edge::CLEAN, Edge::EARLY, Edge::REPEAT, Edge::TRACKING,
                            Edge::SWITCH, Edge::MOVING_REPEAT, Edge::MOVING_TRACKING, Edge::EXPIRED, Edge::ALLOCATING}) {
        auto fake = std::make_shared<Fake>();
        std::atomic<std::uint64_t> id{0};
        std::atomic<bool> switched{false}, inject{false};
        AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
            [&] {
                const auto next = ++id;
                if (edge == Edge::ALLOCATING && next == 1) {
                    worker.publish_tracking_target({});
                    publish_present_target(worker, Clock::now() + 2s);
                }
                return next;
            }, [] { return true; }, [&] {
                return switched.load() ? AutoStopWeaponContext{true, true, 2, "deagle", 7, true, true}
                                       : AutoStopWeaponContext{true, true, 1, "ak47", 7, true, true};
            });
        const bool moving = edge == Edge::MOVING_REPEAT || edge == Edge::MOVING_TRACKING;
        // 在工作线程取样前注入，保证断点和恢复落在同一次轮询内。
        fake->before_poll = [&] {
            if (!inject.exchange(false)) return;
            if (edge == Edge::TRACKING || edge == Edge::MOVING_TRACKING) {
                worker.publish_tracking_target({});
                publish_present_target(worker, Clock::now() + 2s);
            }
            if (edge == Edge::EXPIRED) {
                worker.publish_tracking_target(Clock::now() + 2ms);
                std::this_thread::sleep_for(4ms);
                publish_present_target(worker, Clock::now() + 2s);
            }
            if (edge == Edge::SWITCH) switched = true;
            if (edge == Edge::REPEAT) fake->physical_batch({8, 0, 8});
            else if (edge == Edge::MOVING_REPEAT) fake->physical_batch({0, 8});
            else if (!moving) fake->physical(8);
        };
        AutoStopConfig config{true, 5};
        config.cycle_enabled = config.corrected_cycle_timing = config.use_counterpulse_timing = true;
        config.experimental_hud_model = false;
        config.cycle_timing = {150, 24, 12, 80, 12, 8, 100};
        require(worker.start(config), "站定首移边界用例启动");
        fake->physical(0);
        InputSnapshot input;
        publish_present_target(worker, Clock::now() + 2s);
        wait_for([&] { fake->poll_input(input); return worker.idle_for_trigger(input); });
        const auto up = Clock::now();
        worker.note_stationary_up(up, up + 1500ms, "ak47", 7);
        if (edge != Edge::EARLY) std::this_thread::sleep_until(up + 115ms);
        if (moving) {
            fake->physical(8);
            wait_for([&] { return worker.snapshot().cycle_phase == AutoStopCyclePhase::MOVING; });
        }
        inject = true;
        wait_for([&] {
            if (edge == Edge::SWITCH && switched.load()) publish_present_target(worker, Clock::now() + 2s);
            return worker.estimated_completion_id() != 0;
        });
        const auto keys = fake->reports();
        const auto state = worker.snapshot();
        worker.stop();
        std::cerr << "站定边界=" << int(edge) << " 首移=" << state.cycle_move_ms << " 报告";
        for (int mask : keys) std::cerr << " " << mask;
        std::cerr << '\n';
        require(!inject && fake->released() && !state.cleanup_unknown, "边界注入必须执行且退出已清理");
        if (edge == Edge::ALLOCATING)
            require(id == 2 && state.requests == 1, "分配期间的断点须丢弃旧编号，仅登记新请求");
        if (edge == Edge::CLEAN)
            require(state.cycle_move_ms == 150 && keys == std::vector<int>({2, 0}), "连续新按应走首移");
        else if (state.cycle_move_ms || keys != std::vector<int>({0, 2, 0}))
            transitions_ok = false;
    }
    require(transitions_ok, "早按、同批重按、跟踪断点或切枪必须重新走普通制动");
}
void corrected_cycle_timing_contracts() {
    using namespace std::chrono_literals;
    for (const std::uint8_t direction : {std::uint8_t(2), std::uint8_t(8)}) {
        auto fake = std::make_shared<Fake>();
        std::atomic<std::uint64_t> id{0};
        std::atomic<bool> switched{false};
        AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
            [&] { return ++id; }, [] { return true; }, [&] {
                if (switched.load()) {
                    AutoStopWeaponContext next{true, true, 2, "deagle", 7, true, true};
                    next.cycle_timing_a_valid = next.cycle_timing_d_valid = true;
                    next.cycle_timing_a = next.cycle_timing_d = {67, 21, 13, 25, 11, 9, 30};
                    return next;
                }
                AutoStopWeaponContext ctx{true, true, 1, "ak47", 7, true, true};
                return ctx;
            });
        AutoStopConfig config{true, 5};
        config.cycle_enabled = true;
        config.use_counterpulse_timing = true;
        config.experimental_hud_model = false;
        config.counter_hold_ms = 12;
        config.shot_after_release_ms = 4;
        config.corrected_cycle_timing = true;
        config.cycle_timing = {50, 24, 12, 20, 12, 8};
        config.cycle_use_direction_a = true;
        config.cycle_timing_a = config.cycle_timing;
        config.cycle_timing_a.recovery_wait_ms = 50;
        require(worker.start(config), "纠正时序循环测试启动失败");
        ready(worker, fake);
        fake->physical(direction);
        wait_for([&] { return fake->drained(); });
        publish_present_target(worker, Clock::now() + 2s);
        wait_for([&] { return worker.estimated_completion_id() != 0; });
        const auto first_stop = worker.estimated_completion_id();
        const auto first_reports = fake->reports();
        require(first_reports.size() == 3 && first_reports[0] == 0 && first_reports[2] == 0,
            "首发前的既有急停路径必须保持零→反向→零");
        const std::uint8_t opposite = direction == 2 ? 8 : 2;
        // 首发UP后进入纠正循环；首移50ms、首停反向24ms、首停等待12ms。
        const auto first_next = Clock::now() + 300ms;
        require(worker.resume_cycle_movement(first_stop, first_next), "纠正循环首轮归还失败");
        if (direction == 2) {
            wait_for([&] { return worker.snapshot().cycle_phase == AutoStopCyclePhase::RECOVERY_WAIT; });
            require(!worker.estimated_completion_id() && fake->reports().size() == 3,
                "恢复等待期间不得提前反向或再次开火");
        }
        wait_for([&] { return worker.snapshot().cycle_count == 1 &&
            worker.snapshot().cycle_phase == AutoStopCyclePhase::COUNTER; });
        wait_for([&] { return fake->reports().size() >= 4; });
        const auto first_cycle_reports = fake->reports();
        require(first_cycle_reports.size() >= 4 && first_cycle_reports[3] == opposite,
            "首轮归还后先真实横移，再发反向脉冲");
        {
            std::lock_guard lock(fake->mutex);
            require(fake->installed_masks == 15 && fake->masks.size() == 8,
                "首移归还后必须重新屏蔽全部WASD再发反向");
            require(fake->cleanup_started.size() >= 1 && fake->software_started.size() >= 4,
                "归还清理与循环反向回执时序可观测");
            if (direction == 2) require(fake->cleanup_at >= first_next - 250ms, "恢复等待未满不得归还横移");
            const auto move_delay = fake->software_started[3] - fake->cleanup_at;
            require(move_delay >= 35ms && move_delay < 250ms,
                "首移横移窗口须先经过真实归还清理再等首移时长");
        }
        wait_for([&] { return worker.estimated_completion_id() != 0 &&
            worker.estimated_completion_id() != first_stop; });
        const auto second_stop = worker.estimated_completion_id();
        require(fake->reports().size() >= 5 && fake->reports()[4] == 0,
            "首停反向脉冲后必须归零并等待");
        {
            std::lock_guard lock(fake->mutex);
            require(fake->software_started.size() >= 5 && fake->software_ack.size() >= 5,
                "首停反向与归零ACK完备");
            const auto counter_hold = fake->software_started[4] - fake->software_ack[3];
            require(counter_hold >= 18ms && counter_hold < 250ms,
                "首停反向脉冲须按配置时长保持后归零");
        }
        const auto second_next = Clock::now() + 300ms;
        require(worker.resume_cycle_movement(second_stop, second_next), "纠正循环次轮归还失败");
        wait_for([&] { return worker.snapshot().cycle_count == 2 &&
            worker.snapshot().cycle_phase == AutoStopCyclePhase::COUNTER; });
        wait_for([&] { return fake->reports().size() >= 7; });
        const auto second_cycle_reports = fake->reports();
        {
            std::lock_guard lock(fake->mutex);
            require(fake->installed_masks == 15 && fake->masks.size() == 12,
                "再次归还后循环制动也须重新持有四键屏蔽");
            require(second_cycle_reports.size() >= 7 && second_cycle_reports[5] == opposite && second_cycle_reports[6] == 0,
                "循环段继续按反向脉冲→归零输出");
            require(fake->software_started.size() >= 7 && fake->software_ack.size() >= 7 &&
                fake->cleanup_started.size() >= 2, "循环段时序回执可观测");
            const auto cycle_move_delay = fake->software_started[5] - fake->cleanup_at;
            const auto cycle_hold = fake->software_started[6] - fake->software_ack[5];
            require(cycle_move_delay >= 12ms && cycle_move_delay < 250ms,
                "循环横移须使用循环段时长，不沿用首移");
            require(cycle_hold >= 8ms && cycle_hold < 250ms,
                "循环反向须使用循环段脉冲时长");
        }
        wait_for([&] { return worker.estimated_completion_id() != 0 &&
            worker.estimated_completion_id() != second_stop; });
        require(worker.snapshot().cycle_last_overrun_ns >= 0 &&
            worker.snapshot().cycle_phase == AutoStopCyclePhase::NONE,
            "循环急停完成后仅发布估计资格，不冒充严格停稳");
        // 同方向松开再按下许可键，累计计数不应决定新首段。
        const auto before_release = worker.estimated_completion_id();
        { std::lock_guard lock(fake->mutex); fake->activation = false; }
        wait_for([&] { return fake->released() && !worker.estimated_completion_id() && worker.snapshot().status == AutoStopStatus::READY; });
        { std::lock_guard lock(fake->mutex); fake->activation = true; }
        publish_present_target(worker, Clock::now() + 2s);
        wait_for([&] { return worker.estimated_completion_id() > before_release; });
        require(worker.resume_cycle_movement(worker.estimated_completion_id(), Clock::now() + 300ms),
            "重新激活后的新急停须可归还");
        wait_for([&] { return worker.snapshot().cycle_count == 3 && worker.snapshot().cycle_moving; });
        require(worker.snapshot().cycle_move_ms == 50 && worker.snapshot().cycle_counter_ms == 24 &&
            worker.snapshot().cycle_wait_ms == 12, "重新激活必须用首移，不能沿用上一轮循环段");
        wait_for([&] { return worker.estimated_completion_id() != 0; });
        const auto prior = worker.estimated_completion_id();
        switched = true;
        wait_for([&] { return worker.snapshot().weapon_context.generation == 2 &&
            !worker.estimated_completion_id() && fake->released(); });
        require(!worker.resume_cycle_movement(prior, Clock::now() + 300ms),
            "旧枪制动资格不得触发新枪归还");
        wait_for([&] {
            publish_present_target(worker, Clock::now() + 2s);
            return worker.estimated_completion_id() > prior;
        });
        require(worker.resume_cycle_movement(worker.estimated_completion_id(), Clock::now() + 300ms),
            "切枪后新制动资格可归还");
        wait_for([&] { return worker.snapshot().cycle_count == 4 && worker.snapshot().cycle_moving; });
        const auto current = worker.snapshot();
        require(current.cycle_move_ms == 67 && current.cycle_counter_ms == 21 && current.cycle_wait_ms == 13,
            "同向持续持键切枪必须使用新枪首段");
        worker.stop();
    }
    {
        auto fake = std::make_shared<Fake>();
        fake->mask_fail_at = 6;
        std::atomic<std::uint64_t> id{0};
        AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
            [&] { return ++id; }, [] { return true; });
        AutoStopConfig config{true, 5};
        config.cycle_enabled = config.use_counterpulse_timing = config.corrected_cycle_timing = true;
        config.experimental_hud_model = false;
        config.cycle_timing = {45, 24, 12, 20, 12, 8};
        require(worker.start(config), "循环屏蔽失败回归启动");
        ready(worker, fake);
        fake->physical(2);
        wait_for([&] { return fake->drained(); });
        publish_present_target(worker, Clock::now() + 2s);
        wait_for([&] { return worker.estimated_completion_id() != 0; });
        require(worker.resume_cycle_movement(worker.estimated_completion_id(), Clock::now() + 300ms),
            "测试循环第二个屏蔽回执未知");
        wait_for([&] { return worker.snapshot().status == AutoStopStatus::FAULT; });
        require(fake->released() && !worker.estimated_completion_id() && fake->reports().size() == 3,
            "部分屏蔽未知必须清理并阻断反向与估计资格");
        worker.stop();
    }
    for (int scenario = 0; scenario < 7; ++scenario) {
        auto fake = std::make_shared<Fake>();
        std::atomic<std::uint64_t> id{0};
        std::atomic<bool> focused{true};
        AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
            [&] { return ++id; }, [&] { return focused.load(); }, [] {
                AutoStopWeaponContext ctx{true, true, 1, "deagle", 7, true, true};
                ctx.cycle_timing_d_valid = true;
                ctx.cycle_timing_d = {30, 12, 6, 15, 8, 4, 400};
                return ctx;
            });
        AutoStopConfig config{true, 5};
        config.cycle_enabled = config.use_counterpulse_timing = config.corrected_cycle_timing = true;
        config.experimental_hud_model = false;
        config.cycle_timing = {30, 12, 6, 15, 8, 4};
        config.cycle_use_direction_d = true;
        config.cycle_timing_d = config.cycle_timing;
        require(worker.start(config), "恢复撤销场景启动失败");
        ready(worker, fake);
        fake->physical(8);
        wait_for([&] { return fake->drained(); });
        publish_present_target(worker, Clock::now() + 2s);
        wait_for([&] { return worker.estimated_completion_id() != 0; });
        require(worker.resume_cycle_movement(worker.estimated_completion_id(), Clock::now() + 800ms), "恢复请求失败");
        wait_for([&] { return worker.snapshot().cycle_phase == AutoStopCyclePhase::RECOVERY_WAIT; });
        require(worker.snapshot().recovery_wait_ms == 400 && !worker.estimated_completion_id(),
            "武器方向覆盖优先，恢复中撤销开火资格");
        const auto before = fake->reports().size();
        if (scenario == 0) fake->physical(0);
        else if (scenario == 1) focused = false;
        else if (scenario == 2) worker.publish_tracking_target({});
        else {
            std::lock_guard lock(fake->mutex);
            if (scenario == 3) fake->end = true;
            if (scenario == 4) fake->gap = true;
            if (scenario == 5) fake->activation = false;
            if (scenario == 6) { fake->cleanup_fails = true; fake->activation = false; }
        }
        wait_for([&] { return worker.snapshot().cycle_phase == AutoStopCyclePhase::NONE &&
            (scenario == 6 ? worker.snapshot().cleanup_unknown : fake->released()); });
        require(fake->reports().size() == before && !worker.estimated_completion_id() &&
            worker.snapshot().cycle_count == 0, "恢复中撤销不得启动横移或反向");
        worker.stop();
    }
    // 循环横移中途取消许可：不得继续发反向/归零，也不得残留完成资格。
    {
        auto fake = std::make_shared<Fake>();
        std::atomic<std::uint64_t> id{0};
        AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
            [&] { return ++id; }, [] { return true; });
        AutoStopConfig config{true, 5};
        config.cycle_enabled = true;
        config.use_counterpulse_timing = true;
        config.experimental_hud_model = false;
        config.counter_hold_ms = 12;
        config.shot_after_release_ms = 4;
        config.corrected_cycle_timing = true;
        config.cycle_timing = {80, 20, 10, 20, 12, 8};
        require(worker.start(config), "纠正循环许可撤销用例启动失败");
        ready(worker, fake);
        fake->physical(2);
        wait_for([&] { return fake->drained(); });
        publish_present_target(worker, Clock::now() + 2s);
        wait_for([&] { return worker.estimated_completion_id() != 0; });
        const auto stop_id = worker.estimated_completion_id();
        require(worker.resume_cycle_movement(stop_id, Clock::now() + 300ms), "许可撤销用例归还失败");
        wait_for([&] { return worker.snapshot().cycle_phase == AutoStopCyclePhase::MOVING; });
        const auto reports_before = fake->reports().size();
        { std::lock_guard lock(fake->mutex); fake->activation = false; }
        wait_for([&] { return worker.snapshot().cycle_phase == AutoStopCyclePhase::NONE; });
        std::this_thread::sleep_for(120ms);
        require(fake->reports().size() == reports_before && worker.estimated_completion_id() == 0,
            "循环横移中途松许可不得继续脉冲或授予新完成编号");
        worker.stop();
    }
    // 循环反向应答未知：锁存清理未知，不能发布新估计编号。
    {
        auto fake = std::make_shared<Fake>();
        std::atomic<std::uint64_t> id{0};
        AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
            [&] { return ++id; }, [] { return true; });
        AutoStopConfig config{true, 5};
        config.cycle_enabled = true;
        config.use_counterpulse_timing = true;
        config.experimental_hud_model = false;
        config.counter_hold_ms = 8;
        config.shot_after_release_ms = 2;
        config.corrected_cycle_timing = true;
        config.cycle_timing = {30, 12, 6, 15, 8, 4};
        require(worker.start(config), "循环清理未知用例启动失败");
        ready(worker, fake);
        fake->physical(2);
        wait_for([&] { return fake->drained(); });
        publish_present_target(worker, Clock::now() + 2s);
        wait_for([&] { return worker.estimated_completion_id() != 0; });
        const auto stop_id = worker.estimated_completion_id();
        fake->software_fail_at = 4; // 首轮急停三份软件命令之后的循环反向
        require(worker.resume_cycle_movement(stop_id, Clock::now() + 300ms), "清理未知用例归还失败");
        wait_for([&] { return worker.snapshot().status == AutoStopStatus::FAULT; });
        require(worker.estimated_completion_id() == 0 && worker.snapshot().cycle_phase == AutoStopCyclePhase::NONE,
            "循环反向未知ACK须清理并拒绝新估计编号");
        worker.stop();
    }
    // 循环反向脉冲期间真实松开方向键：立即撤销并清理，不继续等到归零期限或授予新编号。
    {
        auto fake = std::make_shared<Fake>();
        std::atomic<std::uint64_t> id{0};
        AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
            [&] { return ++id; }, [] { return true; });
        AutoStopConfig config{true, 5};
        config.cycle_enabled = true;
        config.use_counterpulse_timing = true;
        config.experimental_hud_model = false;
        config.counter_hold_ms = 8;
        config.shot_after_release_ms = 2;
        config.corrected_cycle_timing = true;
        config.cycle_timing = {20, 80, 10, 20, 80, 10};
        require(worker.start(config), "循环反向释放用例启动失败");
        ready(worker, fake);
        fake->physical(2);
        wait_for([&] { return fake->drained(); });
        publish_present_target(worker, Clock::now() + 2s);
        wait_for([&] { return worker.estimated_completion_id() != 0; });
        const auto stop_id = worker.estimated_completion_id();
        require(worker.resume_cycle_movement(stop_id, Clock::now() + 300ms), "反向释放用例归还失败");
        wait_for([&] { return worker.snapshot().cycle_phase == AutoStopCyclePhase::COUNTER; });
        const auto before_release = fake->reports().size();
        fake->physical(0);
        wait_for([&] { return worker.snapshot().cycle_phase == AutoStopCyclePhase::NONE; });
        std::this_thread::sleep_for(120ms);
        require(fake->reports().size() == before_release && worker.estimated_completion_id() == 0 &&
            !worker.snapshot().cleanup_unknown, "循环反向期间松方向键必须取消归零等待并清理，不产生新编号");
        worker.stop();
    }
    // 大后坐力武器（如 Deagle）开火瞬间 1–2 帧瞬时脱框：
    // ① 归还瞬间处于 tracking_loss_hold 保护期内仍须正常进入 MOVING（cycle_count 递增、canceled 不虚增），
    //    横移中途目标框恢复不得被普通急停提前打断；
    // ② 若横移期满目标已恢复则在期满时准时发起 COUNTER 反向急停；若横移期满目标真已消失则零脉冲静默退出（零误急停）。
    for (const bool recover_before_deadline : {true, false}) {
        auto fake = std::make_shared<Fake>();
        std::atomic<std::uint64_t> id{0};
        AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
            [&] { return ++id; }, [] { return true; });
        AutoStopConfig config{true, 5};
        config.cycle_enabled = config.use_counterpulse_timing = config.corrected_cycle_timing = true;
        config.experimental_hud_model = false;
        config.counter_hold_ms = 8;
        config.shot_after_release_ms = 2;
        config.cycle_timing = {120, 20, 10, 120, 20, 10, 0};
        require(worker.start(config), "大后坐力瞬时脱框循环归还用例启动失败");
        ready(worker, fake);
        fake->physical(8);
        wait_for([&] { return fake->drained(); });
        publish_present_target(worker, Clock::now() + 2s);
        wait_for([&] { return worker.estimated_completion_id() != 0; });
        const auto first_stop = worker.estimated_completion_id();
        const auto reports_after_first = fake->reports().size();
        // 模拟开火瞬间枪口上抬导致 1–2 帧脱框（开启 80ms tracking_loss_hold），随即收到 UP 归还请求
        worker.publish_tracking_target({});
        worker.publish_target({});
        require(worker.resume_cycle_movement(first_stop, Clock::now() + 600ms),
            "瞬时脱框保护期内应接纳纠正循环归还");
        wait_for([&] { return worker.snapshot().cycle_phase == AutoStopCyclePhase::MOVING &&
            worker.snapshot().cycle_moving; });
        require(worker.snapshot().cycle_count == 1 && worker.snapshot().canceled == 0 && fake->released(),
            "瞬时脱框下归还进入 MOVING 须完全释放键盘、累计循环轮次且不误记为取消");
        if (recover_before_deadline) {
            std::this_thread::sleep_for(30ms);
            publish_present_target(worker, Clock::now() + 2s);
            // 横移仅过 30ms（< 120ms），目标框恢复时不得提前被普通急停刹停
            std::this_thread::sleep_for(25ms);
            require(worker.snapshot().cycle_phase == AutoStopCyclePhase::MOVING &&
                fake->reports().size() == reports_after_first,
                "MOVING 横移中途目标框恢复不得提前触发普通急停");
            wait_for([&] { return worker.estimated_completion_id() > first_stop; });
            require(fake->reports().size() == reports_after_first + 2 &&
                fake->reports()[reports_after_first] == 2 &&
                fake->reports()[reports_after_first + 1] == 0,
                "MOVING 期满且目标已回框须按纠正时序完成反向→归零");
        } else {
            wait_for([&] { return worker.snapshot().cycle_phase == AutoStopCyclePhase::NONE; });
            std::this_thread::sleep_for(40ms);
            require(fake->reports().size() == reports_after_first &&
                worker.estimated_completion_id() == 0 && fake->released() &&
                !worker.snapshot().cleanup_unknown,
                "MOVING 期满目标仍不存在时必须零脉冲静默退出，保持零误急停");
        }
        worker.stop();
    }
}

void acquisition_direction_change_retries() {
    using namespace std::chrono_literals;
    for (int scenario = 0; scenario < 18; ++scenario) {
        auto fake = std::make_shared<Fake>();
        std::atomic<std::uint64_t> id{0};
        std::atomic<bool> focused{true}, injected{false};
        std::atomic<int> weapon_stage{0};
        AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
            [&] { return ++id; }, [&] { return focused.load(); }, [&] {
                const auto stage = weapon_stage.load();
                return AutoStopWeaponContext{scenario == 17, stage != 1,
                    static_cast<std::uint64_t>(stage + 1), "ak47", 1, true};
            });
        AutoStopConfig config{true, 5}; config.cycle_enabled = true;
        require(worker.start(config), "取得控制期间换向回归启动");
        ready(worker, fake);
        fake->physical(2);
        wait_for([&] { return fake->drained(); });
        fake->after_mask = [&](std::size_t index) {
            if (index != (scenario == 6 ? 1 : 4)) return;
            if (scenario == 0 || scenario >= 6) fake->physical_batch({0, 8});
            else if (scenario == 5) fake->physical_batch({10, 8});
            else if (scenario == 4) focused = false;
            else {
                std::lock_guard lock(fake->mutex);
                if (scenario == 1) fake->gap = true;
                if (scenario == 2) fake->events.push_back({2, true, 2, ++fake->sequence, clock_ns()});
                if (scenario == 3) fake->healthy = false;
            }
            injected = true;
        };
        if (scenario >= 7) {
            std::lock_guard lock(fake->mutex);
            fake->before_cleanup = [&] {
                if (scenario == 10) focused = false;
                else if (scenario == 11) worker.cancel();
                else if (scenario == 13) fake->physical_batch({0, 2});
                else if (scenario == 16) worker.publish_tracking_target({});
                else if (scenario == 17) { weapon_stage = 1; worker.cancel(1); }
                else {
                    std::lock_guard cleanup_lock(fake->mutex);
                    if (scenario == 7) fake->activation = false;
                    if (scenario == 8) fake->extra_keys[0x51] = true;
                    if (scenario == 9) fake->healthy = false;
                    if (scenario == 12) fake->cleanup_fails = true;
                    if (scenario == 14) fake->gap = true;
                    if (scenario == 15) fake->events.push_back({8, true, 2, ++fake->sequence, clock_ns()});
                }
            };
        }
        publish_present_target(worker, Clock::now() + 2s);
        wait_for([&] { return injected.load() && worker.snapshot().canceled >= 1 && (scenario == 12 ? worker.snapshot().cleanup_unknown : fake->released()); });
        if ((scenario >= 1 && scenario <= 4) || (scenario >= 7 && scenario <= 12) || scenario == 14 || scenario == 15) {
            require(scenario == 7 || scenario == 11 || worker.snapshot().recovery_pending || worker.snapshot().cleanup_unknown,
                "取得或清理期间真实事件缺口、换代、输入失信、失焦、救援及未知ACK不能普通恢复");
            require(worker.estimated_completion_id() == 0 && worker.snapshot().requests == 1,
                "许可松开或安全断点后不得建立新制动资格");
        } else {
            require(!worker.snapshot().recovery_pending,
                "取得控制期间连续真实A松开再按D不能锁存许可松键");
            require(worker.estimated_completion_id() == 0 && worker.snapshot().requests == 1,
                "正常换向撤销旧方向完成资格，重选目标前不复用旧请求");
            { std::lock_guard lock(fake->mutex);
                require(fake->software.empty(), "部分接管后换向不能先发送旧A方向制动");
            }
            if (scenario == 17) {
                weapon_stage = 2;
                wait_for([&] { return worker.snapshot().weapon_context.generation == 3; });
            }
            publish_present_target(worker, Clock::now() + 2s);
            wait_for([&] { return worker.estimated_completion_id() > 1; });
            { std::lock_guard lock(fake->mutex);
                require(fake->software == (scenario == 13 ? std::vector<int>({0, 8, 0}) : std::vector<int>({0, 2, 0})),
                    "持续许可下重新准入须按最新真实D方向制动A，并完成zero反向zero");
            }
        }
        worker.stop();
    }
    {
        auto fake = std::make_shared<Fake>();
        AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; });
        require(worker.start(AutoStopConfig{true, 5}), "显式请求安装期间换向负例启动");
        ready(worker, fake);
        fake->physical(3);
        wait_for([&] { return fake->drained(); });
        fake->after_mask = [&](std::size_t index) { if (index == 1) fake->physical(8); };
        require(worker.request(1), "显式请求先取得旧方向计划");
        wait_for([&] { return worker.snapshot().canceled == 1 && fake->released(); });
        require(!fake->has_software() && worker.estimated_completion_id() == 0,
            "显式调用仍在逐键安装期间拒绝方向变化，不套用独立急停自动重试");
        worker.stop();
    }
}

void weapon_hotkey_nonfireable_context(bool hud_reference = false) {
    using namespace std::chrono_literals;
    for (const bool trusted_nonfireable : {false, true}) {
        auto fake = std::make_shared<Fake>();
        std::atomic<std::uint64_t> id{0};
        std::atomic<int> stage{0};
        AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
            [&] { return ++id; }, [] { return true; }, [&] {
                const auto current = stage.load();
                return AutoStopWeaponContext{true, current != 1, static_cast<std::uint64_t>(current + 1),
                    current == 1 ? "" : "ak47", trusted_nonfireable || current == 0 ? 67u : 68u,
                    current != 1 || trusted_nonfireable};
            });
        AutoStopConfig config{true, 5}; config.cycle_enabled = true;
        config.release_virtual_keys = {49, 50, 51, 52, 53, 81};
        config.experimental_hud_model = hud_reference;
        require(worker.start(config), "默认切枪键与非可开火上下文回归启动");
        ready(worker, fake);
        fake->physical(3);
        wait_for([&] { return fake->drained(); });
        { std::lock_guard lock(fake->mutex); fake->extra_keys[51] = true; }
        wait_for([&] { return worker.snapshot().rescue_succeeded == 1; });
        require(!worker.snapshot().recovery_pending, "可信上下文首个切枪边沿普通归还不锁许可");
        { std::lock_guard lock(fake->mutex); fake->extra_keys[51] = false; }
        fake->physical(1);
        wait_for([&] { return fake->drained(); });
        stage = 1;
        wait_for([&] { return worker.snapshot().weapon_context.generation == 2; });
        { std::lock_guard lock(fake->mutex); fake->extra_keys[81] = true; }
        wait_for([&] { return worker.snapshot().rescue_succeeded == 2; });
        require(worker.snapshot().recovery_pending == !trusted_nonfireable,
            "可开火资格与会话信任分离：可信非枪不锁许可，真实失信仍要求重武装");
        { std::lock_guard lock(fake->mutex); fake->extra_keys[81] = false; fake->activation = false; }
        publish_present_target(worker, Clock::now() + 2s);
        std::this_thread::sleep_for(20ms);
        { std::lock_guard lock(fake->mutex); fake->activation = true; }
        require(fake->reports().empty() && worker.estimated_completion_id() == 0,
            "非可开火上下文无论功能键如何操作均不能生成急停输出或完成资格");
        stage = 2;
        wait_for([&] { return worker.snapshot().weapon_context.generation == 3; });
        wait_for([&] { return !worker.snapshot().recovery_pending; });
        require(fake->reports().empty(), "武器恢复仅重新核验，不能继承旧目标直接输出");
        fake->physical(1);
        wait_for([&] { return fake->drained(); });
        publish_present_target(worker, Clock::now() + 2s);
        wait_for([&] { return worker.estimated_completion_id() != 0; });
        require(fake->reports() == std::vector<int>({0, 4, 0}),
            "默认切枪边沿后健康W持续按住无需全松，新目标仍执行完整反向制动");
        worker.stop();
    }
}

void rescue_rearm_preserves_real_input() {
    using namespace std::chrono_literals;
    for (int failure = 0; failure < 10; ++failure) {
    std::cerr << "救援自动核验场景=" << failure << '\n';
    auto fake = std::make_shared<Fake>();
    std::atomic<std::uint64_t> id{0};
    std::atomic<bool> focused{true}, trusted{true};
    AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
        [&] { return ++id; }, [&] { return focused.load(); }, [&] {
            return AutoStopWeaponContext{true, trusted.load(), 1, "ak47", 1, trusted.load()};
        });
    AutoStopConfig config{true, 5}; config.cycle_enabled = true;
    config.release_virtual_keys = {0x52};
    require(worker.start(config), "救援后持续持许可自动核验回归启动");
    ready(worker, fake);
    if (failure && failure != 9) {
        publish_present_target(worker, Clock::now() + 2s);
        wait_for([&] { return worker.estimated_completion_id() != 0; });
        std::lock_guard lock(fake->mutex);
        fake->before_cleanup = [&] {
            if (failure == 5) { focused = false; return; }
            if (failure == 6) { trusted = false; return; }
            if (failure == 7) { worker.cancel(); return; }
            std::lock_guard input_lock(fake->mutex);
            if (failure == 8) { fake->cleanup_fails = true; return; }
            if (failure == 1) ++fake->sequence;
            fake->events.push_back({1, failure != 4, failure == 2 ? 2u : 1u,
                ++fake->sequence, failure == 3 ? 1 : clock_ns()});
        };
    }
    if (failure == 9) {
        trusted = false;
        wait_for([&] { return !worker.snapshot().weapon_context.session_trusted; });
    }
    { std::lock_guard lock(fake->mutex); fake->extra_keys[0x52] = true; }
    wait_for([&] { return worker.snapshot().rescue_succeeded + worker.snapshot().rescue_failed == 1; });
    require(worker.snapshot().recovery_pending && worker.estimated_completion_id() == 0,
        "真实救援撤销资格，救援键仍按住时不得自动恢复");
    if (failure == 8) {
        require(worker.snapshot().cleanup_unknown && worker.snapshot().status == AutoStopStatus::FAULT,
            "未知清理ACK保持FAULT且不能复活旧完成编号");
        worker.stop(); continue;
    }
    const auto reports_before_rearm = fake->reports();
    { std::lock_guard lock(fake->mutex); fake->extra_keys[0x52] = false; }
    if (failure == 6 || failure == 9) {
        publish_present_target(worker, Clock::now() + 2s);
        fake->physical(1);
        wait_for([&] { return fake->drained(); });
        std::this_thread::sleep_for(20ms);
        require(worker.snapshot().recovery_pending && worker.estimated_completion_id() == 0 &&
            fake->reports() == reports_before_rearm,
            "GSI失信期间保留输入不等于恢复输出许可");
    }
    focused = true; trusted = true;
    if (failure == 2) { std::lock_guard lock(fake->mutex); fake->input_epoch = 2; }
    fake->physical(1); // 同一真实按键重复报告，不插入WASD全松。
    wait_for([&] { return fake->drained(); });
    if (failure >= 1 && failure <= 4) {
        std::this_thread::sleep_for(20ms);
        require(worker.snapshot().recovery_pending && worker.estimated_completion_id() == 0 &&
            fake->reports() == reports_before_rearm, "真实输入断点未重新取得可信流前必须继续阻断");
        fake->physical_batch({0, 1});
    }
    wait_for([&] { return !worker.snapshot().recovery_pending; });
    publish_present_target(worker, Clock::now() + 2s);
    wait_for([&] { return worker.estimated_completion_id() != 0; });
    auto expected_reports = reports_before_rearm;
    expected_reports.insert(expected_reports.end(), {0, 4, 0});
    require(fake->reports() == expected_reports, "自动重新核验后仍须完整制动ACK链，允许键全程无需松开");
    worker.stop();
    }
}

void weapon_change_during_cycle_cleanup() {
    using namespace std::chrono_literals;
    auto fake = std::make_shared<Fake>();
    std::atomic<std::uint64_t> id{0};
    std::atomic<int> stage{0};
    std::atomic<bool> injected{false};
    AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
        [&] { return ++id; }, [] { return true; }, [&] {
            const auto step = stage.load();
            return AutoStopWeaponContext{true, step != 1, static_cast<std::uint64_t>(step + 1),
                "ak47", 1, true};
        });
    AutoStopConfig config{true, 5}; config.cycle_enabled = true;
    require(worker.start(config), "点射归还中可信武器变化回归启动");
    ready(worker, fake);
    publish_present_target(worker, Clock::now() + 2s);
    wait_for([&] { return worker.estimated_completion_id() != 0; });
    const auto first_id = worker.estimated_completion_id();
    {
        std::lock_guard lock(fake->mutex);
        fake->before_cleanup = [&] {
            // 固定在归还已被接收、清理ACK尚未返回的窗口，模拟空弹和Trigger对旧请求的UP撤销。
            stage = 1;
            worker.cancel(first_id);
            injected = true;
        };
    }
    require(worker.resume_movement(first_id, Clock::now() + 20ms), "先接受同一请求的正常点射归还");
    wait_for([&] { return injected.load() && fake->released() &&
        (worker.snapshot().canceled != 0 || worker.snapshot().cycle_count != 0); });
    require(worker.estimated_completion_id() == 0, "归还期间空弹撤销旧完成编号");
    require(!worker.snapshot().recovery_pending,
        "清理ACK期间发生可信空弹不得误锁存许可松键");
    stage = 2;
    wait_for([&] { return worker.snapshot().weapon_context.generation == 3; });
    publish_present_target(worker, Clock::now() + 2s);
    wait_for([&] { return worker.estimated_completion_id() > first_id; });
    require(!worker.snapshot().recovery_pending, "武器就绪后持续持键必须重新完成新一轮急停");
    { std::lock_guard lock(fake->mutex);
        require(fake->software.size() == 6, "恢复后必须重新完成完整zero反向zero，不能继承旧制动");
    }
    worker.stop();
}

void cleanup_report_preserves_next_brake(bool hud_reference = false) {
    using namespace std::chrono_literals;
    for (const bool target_loss : {false, true}) {
        auto fake = std::make_shared<Fake>();
        std::atomic<std::uint64_t> id{0};
        AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
            [&] { return ++id; }, [] { return true; });
        AutoStopConfig config{true, 5}; config.cycle_enabled = true;
        config.experimental_hud_model = hud_reference;
        require(worker.start(config), "清理报告连续制动回归启动");
        ready(worker, fake);
        publish_present_target(worker, Clock::now() + 2s);
        wait_for([&] { return worker.estimated_completion_id() != 0; });
        const auto first_id = worker.estimated_completion_id();
        { std::lock_guard lock(fake->mutex); fake->cleanup_report_mode = 1; }
        if (target_loss) worker.publish_tracking_target({});
        else require(worker.resume_movement(first_id, Clock::now() + 20ms), "首轮归还请求成功");
        wait_for([&] { return fake->released() && (target_loss ? worker.snapshot().canceled == 1 : worker.snapshot().cycle_count == 1); });
        publish_present_target(worker, Clock::now() + 2s);
        const auto deadline = Clock::now() + 300ms;
        while (Clock::now() < deadline && worker.estimated_completion_id() <= first_id)
            std::this_thread::sleep_for(1ms);
        require(worker.estimated_completion_id() > first_id,
            "清理期间同键重复报告后下一轮必须完成制动，不能卡在MASKED等待急停");
        { std::lock_guard lock(fake->mutex);
            require(fake->software.size() == 6, "两轮均须完整zero、反向、zero，不能只安装屏蔽");
        }
        worker.stop();
    }
}
void automatic_recovery_contracts(bool hud_reference) {
    using namespace std::chrono_literals;
    for (int scenario = 0; scenario < 6; ++scenario) {
        std::cerr << "自动恢复场景=" << scenario << "，HUD=" << hud_reference << '\n';
        auto fake = std::make_shared<Fake>();
        std::atomic<std::uint64_t> id{0};
        std::atomic<bool> focused{true}, allowed{true}, weapon_ready{true};
        AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [&] { return allowed.load(); },
            [&] { return ++id; }, [&] { return focused.load(); }, [&] {
                return AutoStopWeaponContext{true, weapon_ready.load(), 1, "ak47"};
            });
        AutoStopConfig config{true, 5}; config.cycle_enabled = true;
        config.experimental_hud_model = hud_reference;
        config.release_virtual_keys = {0x52};
        require(worker.start(config), "持续许可自动恢复回归启动");
        ready(worker, fake);
        publish_present_target(worker, Clock::now() + 2s);
        wait_for([&] { return worker.estimated_completion_id() != 0; });
        const auto first_id = worker.estimated_completion_id();
        if (scenario == 0) { std::lock_guard lock(fake->mutex); fake->extra_keys[0x52] = true; }
        if (scenario == 1) focused = false;
        if (scenario == 2) weapon_ready = false;
        if (scenario == 3) allowed = false;
        if (scenario == 4) worker.set_paused(true);
        if (scenario == 5) { std::lock_guard lock(fake->mutex); fake->gap = true; }
        wait_for([&] { return worker.snapshot().canceled != 0 && fake->released(); });
        if (scenario == 3) {
            const bool recovery_before = worker.snapshot().recovery_pending;
            require(recovery_before, "permission loss requires recovery before movement");
            worker.set_movement_suspended(true);
            wait_for([&] { return worker.movement_suspension_ready(); });
            worker.set_movement_suspended(false);
            std::this_thread::sleep_for(20ms);
            require(worker.snapshot().recovery_pending, "movement cannot clear existing recovery requirement");
        }
        const auto stopped_reports = fake->reports();
        publish_present_target(worker, Clock::now() + 2s);
        std::this_thread::sleep_for(30ms);
        require(worker.estimated_completion_id() == 0 && fake->reports() == stopped_reports,
            "救援、焦点、武器、许可、暂停或断流未恢复时不得输出或沿用旧资格");
        if (scenario == 0) { std::lock_guard lock(fake->mutex); fake->extra_keys[0x52] = false; }
        focused = true; allowed = true; weapon_ready = true;
        worker.set_paused(false);
        if (scenario == 5) {
            { std::lock_guard lock(fake->mutex); fake->gap = false; }
            fake->physical(1);
            wait_for([&] { return fake->drained(); });
            std::this_thread::sleep_for(20ms);
            require(fake->reports() == stopped_reports && worker.estimated_completion_id() == 0,
                "连接恢复但未重新取得可信WASD事件流不得输出");
            fake->physical_batch({0, 1});
        }
        if (scenario == 3) fake->physical_batch({0, 1});
        wait_for([&] { return !worker.snapshot().recovery_pending; });
        publish_present_target(worker, Clock::now() + 2s);
        wait_for([&] { return worker.estimated_completion_id() > first_id; });
        const auto reports = fake->reports();
        require(reports.size() == stopped_reports.size() + 3 && reports[reports.size() - 3] == 0 &&
            reports[reports.size() - 2] == 4 && reports.back() == 0,
            "允许键始终按住时必须自动重新核验并完整制动");
        const auto recovered_id = worker.estimated_completion_id();
        require(!worker.resume_movement(first_id, Clock::now()), "迟到旧完成编号不得归还恢复后的新请求");
        worker.cancel(first_id);
        std::this_thread::sleep_for(5ms);
        require(worker.estimated_completion_id() == recovered_id && fake->reports() == reports,
            "迟到旧请求取消不得撤销恢复后的新完成资格");
        worker.stop();
    }
    {
        auto fake = std::make_shared<Fake>();
        std::atomic<std::uint64_t> id{0};
        AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
            [&] { return ++id; }, [] { return true; });
        AutoStopConfig config{true, 5}; config.cycle_enabled = true;
        config.experimental_hud_model = hud_reference;
        require(worker.start(config), "归还ACK期间取消的自动恢复回归启动");
        ready(worker, fake);
        publish_present_target(worker, Clock::now() + 2s);
        wait_for([&] { return worker.estimated_completion_id() != 0; });
        const auto first_id = worker.estimated_completion_id();
        { std::lock_guard lock(fake->mutex); fake->before_cleanup = [&] { worker.cancel(); }; }
        require(worker.resume_movement(first_id, Clock::now() + 20ms), "归还ACK前成功登记当前请求");
        wait_for([&] { return worker.snapshot().canceled != 0 && fake->released(); });
        wait_for([&] { return !worker.snapshot().recovery_pending; });
        require(worker.estimated_completion_id() == 0 && worker.snapshot().requests == 1,
            "归还期间代际取消后自动核验不能复活旧资格或旧目标");
        publish_present_target(worker, Clock::now() + 2s);
        wait_for([&] { return worker.estimated_completion_id() > first_id; });
        const auto recovered_id = worker.estimated_completion_id();
        require(!worker.resume_movement(first_id, Clock::now()), "归还期间已撤销的旧请求不得迟到归还");
        worker.cancel(first_id);
        std::this_thread::sleep_for(5ms);
        require(worker.estimated_completion_id() == recovered_id && fake->reports().size() == 6,
            "旧取消与归还均不能干扰完整新制动后的资格");
        worker.stop();
    }
}
void cycle_cleanup_direction_contracts(bool hud_reference) {
    using namespace std::chrono_literals;
    // 健康改向与真实断流分开：方向变化不能等同于输入失联。
    for (int scenario = 0; scenario < (hud_reference ? 5 : 4); ++scenario) {
        auto fake = std::make_shared<Fake>();
        std::atomic<bool> press_on_poll{false};
        std::atomic<std::uint64_t> id{0};
        AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
            [&] { return ++id; }, [] { return true; });
        AutoStopConfig config{true, 5}; config.cycle_enabled = true;
        config.experimental_hud_model = hud_reference;
        // 保留自然按下，另让持续目标下的首个快照紧邻真实方向事件。
        if (scenario == 4) fake->before_poll = [&] {
            if (press_on_poll.exchange(false)) fake->physical(8);
        };
        require(worker.start(config), "循环归还健康换向回归启动");
        ready(worker, fake);
        publish_present_target(worker, Clock::now() + 2s);
        wait_for([&] { return worker.estimated_completion_id() != 0; });
        const auto first_id = worker.estimated_completion_id();
        {
            std::lock_guard lock(fake->mutex);
            if (scenario == 3) fake->before_cleanup = [fake] { fake->physical_batch({8, 1}); };
            else fake->physical_during_cleanup = scenario == 0 ? 8 : (scenario == 1 || scenario == 4) ? 0 : 5;
        }
        require(worker.resume_movement(first_id, Clock::now() + 40ms), "投递健康换向归还");
        wait_for([&] { const auto state = worker.snapshot();
            return state.cycle_count == 1 || state.recovery_pending; });
        require(!worker.snapshot().recovery_pending,
            "清理ACK窗口健康改向、全松或方向冲突不得要求松开许可键");
        require(worker.estimated_completion_id() == 0, "归还后不得继承上一轮制动资格");
        if (scenario == 1 || scenario == 4) {
            std::this_thread::sleep_for(60ms);
            require(fake->reports().size() == 3 && fake->released(), "全松归还后不得补发反向制动");
            if (scenario == 4) press_on_poll = true;
            else fake->physical(8);
            if (hud_reference && scenario == 1) {
                // 本场景断言完整反向序列，先确保新方向越过原 0.08 制动裕度。
                wait_for([&] { return fake->drained(); });
                std::this_thread::sleep_for(60ms);
            }
        } else if (scenario == 2) {
            std::this_thread::sleep_for(60ms);
            const auto conflict_reports = fake->reports();
            require(std::all_of(conflict_reports.begin() + 3, conflict_reports.end(),
                [](int mask) { return mask == 0; }) && worker.estimated_completion_id() == 0,
                "冲突未解除前不得发反向或发布完成资格");
            fake->physical(8);
        }
        publish_present_target(worker, Clock::now() + 2s);
        wait_for([&] { return worker.estimated_completion_id() > first_id; });
        const auto reports = fake->reports();
        require(reports.size() >= 6 && (scenario == 2 || reports.size() == 6) &&
            reports[reports.size() - 3] == 0 &&
            reports[reports.size() - 2] == (scenario == 3 ? 4 : 2) && reports.back() == 0,
            "许可键持续按住时必须按最新方向完成全UP、反向、全UP新一轮制动");
        if (hud_reference && (scenario == 1 || scenario == 4)) {
            const auto state = worker.snapshot();
            require(state.requests == 2 && state.canceled == 0 && !state.hud_seeded,
                "全松重按不能把可信短按当作断流按满速重建");
        }
        require(!worker.snapshot().recovery_pending, "正常循环不得残留恢复阻断");
        worker.stop();
    }
    for (const int report_mode : {2, 3, 4, 5}) {
        auto fake = std::make_shared<Fake>();
        std::atomic<std::uint64_t> id{0};
        AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
            [&] { return ++id; }, [] { return true; });
        AutoStopConfig config{true, 5}; config.cycle_enabled = true;
        config.experimental_hud_model = hud_reference;
        require(worker.start(config), "循环归还断流反例启动");
        ready(worker, fake);
        publish_present_target(worker, Clock::now() + 2s);
        wait_for([&] { return worker.estimated_completion_id() != 0; });
        const auto first_id = worker.estimated_completion_id();
        { std::lock_guard lock(fake->mutex); fake->cleanup_report_mode = report_mode; }
        require(worker.resume_movement(first_id, Clock::now() + 20ms), "投递断流反例归还");
        wait_for([&] { return worker.snapshot().recovery_pending; });
        require(fake->released() && worker.snapshot().cycle_count == 0 &&
            worker.estimated_completion_id() == 0, "缺序、无效报告、换代和时间倒退必须归还并等待可信输入");
        publish_present_target(worker, Clock::now() + 2s);
        std::this_thread::sleep_for(40ms);
        require(worker.snapshot().requests == 1 && fake->reports().size() == 3 &&
            worker.snapshot().recovery_pending, "持续按许可键和新目标不能洗掉真实断流锁存");
        worker.stop();
    }
}
void hud_overlap_reversal_contracts() {
    using namespace std::chrono_literals;
    for (const int scenario : {0, 1, 2, 3}) {
        auto fake = std::make_shared<Fake>();
        std::atomic<std::uint64_t> id{0};
        AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
            [&] { return ++id; }, [] { return true; });
        AutoStopConfig config{true, 5};
        config.experimental_hud_model = config.cycle_enabled = true;
        const std::uint8_t next = scenario == 1 ? 2 : 8;
        if (scenario == 2) fake->after_mask = [&](std::size_t index) {
            if (index == 4) fake->physical(next);
        };
        require(worker.start(config), "启动横向重叠换向专项");
        fake->physical(0);
        wait_for([&] { return worker.snapshot().status == AutoStopStatus::READY; });
        fake->physical(next ^ 10);
        wait_for([&] { return fake->drained(); });
        std::this_thread::sleep_for(250ms);
        fake->physical(10);
        if (scenario == 0) fake->physical(next);
        wait_for([&] { return fake->drained(); });
        publish_present_target(worker, Clock::now() + 2s);
        if (scenario == 1 || scenario == 3) {
            wait_for([&] { return worker.snapshot().status == AutoStopStatus::MASKED; });
            require(worker.estimated_completion_id() == 0 && fake->reports() == std::vector<int>({0}),
                "相反按键同时按住时只允许零报告");
            { std::lock_guard lock(fake->mutex); fake->cleanup_fails = scenario == 3; }
            fake->physical(next);
        }
        if (scenario == 3) {
            wait_for([&] { return worker.snapshot().status == AutoStopStatus::FAULT; });
            require(worker.snapshot().cleanup_unknown && !worker.estimated_completion_id() &&
                fake->reports() == std::vector<int>({0}), "清理未知不能重新制动");
        } else {
            wait_for([&] { return worker.estimated_completion_id() != 0; });
            const auto state = worker.snapshot();
            require(fake->reports() == std::vector<int>({0, 0, next, 0}) && !state.hud_seeded &&
                worker.estimated_completion_id() == 2 && state.completed == 1 &&
                state.completion_ready_ns - state.counter_release_ack_ns == 18000000,
                "屏蔽归还后应按换向前余速重新制动，不能沿新键满速反推");
            std::lock_guard lock(fake->mutex);
            require(fake->cleanups == 1 && fake->cleanup_at <= fake->software_started[1],
                "新请求零报告必须在旧屏蔽清理确认之后");
        }
        worker.stop();
    }
}

void hud_reference_output_contracts() {
    using namespace std::chrono_literals;
    std::array<Clock::duration, 2> durations{};
    for (int sample = 0; sample < 2; ++sample) {
        auto fake = std::make_shared<Fake>();
        std::atomic<std::uint64_t> id{0};
        AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
            [&] { return ++id; }, [] { return true; });
        AutoStopConfig config{true, 5}; config.experimental_hud_model = true;
        require(worker.start(config), "HUD输入积分与ACK时序启动");
        ready(worker, fake); // 真实全松同步，再持W约50ms。
        if (sample) std::this_thread::sleep_for(200ms);
        publish_present_target(worker, Clock::now() + 2s);
        wait_for([&] { return worker.estimated_completion_id() != 0; });
        const auto state = worker.snapshot();
        require(!state.fire_permitted && !state.stop_evidence_available,
            "HUD模型完成仍不是游戏停稳或独立开火许可");
        require(state.completion_ready_ns - state.counter_release_ack_ns == 18000000,
            "HUD继续保留最终UP ACK后18ms契约");
        {
            std::lock_guard lock(fake->mutex);
            require(fake->software == std::vector<int>({0, 4, 0}), "HUD只发送全UP、反向S、全UP");
            durations[sample] = fake->software_started[2] - fake->software_ack[1];
            require(durations[sample] > Clock::duration::zero(), "HUD反向持续从DOWN ACK开始");
        }
        worker.stop();
        require(fake->released(), "HUD完成关闭必须归还所有权");
    }
    require(durations[1] > durations[0] + 20ms && durations[1] >= 60ms,
        "HUD短持与长持应按积分生成不同计划，不能伪装固定H40");
    for (std::size_t failed_command : {1u, 2u, 3u}) {
        auto fake = std::make_shared<Fake>(); fake->software_fail_at = failed_command;
        std::atomic<std::uint64_t> id{0};
        AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
            [&] { return ++id; }, [] { return true; });
        AutoStopConfig config{true, 5}; config.experimental_hud_model = true;
        require(worker.start(config), "HUD未知ACK故障启动");
        ready(worker, fake);
        publish_present_target(worker, Clock::now() + 2s);
        wait_for([&] { return worker.snapshot().canceled != 0 && fake->released(); });
        require(worker.estimated_completion_id() == 0 && !worker.snapshot().fire_permitted,
            "任一阶段UNKNOWN不能发布HUD完成资格或开火许可");
        worker.stop();
    }
}

void mixed_request_owner_contracts() {
    AutoStopConfig config{true, 5};
    config.use_counterpulse_timing = false;
    for (const bool explicit_first : {true, false}) {
        auto fake = std::make_shared<Fake>();
        std::atomic<std::uint64_t> watermark{0}, allocations{0}, focus_reads{0};
        AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
            [&] { ++allocations; return ++watermark; },
            [&] { ++focus_reads; return true; });
        require(worker.start(config), "混合请求归属测试启动");
        ready(worker, fake);
        std::uint64_t accepted_id = 0, rejected_id = 0;
        if (explicit_first) {
            accepted_id = ++watermark;
            require(worker.request(accepted_id), "显式先到必须占有唯一请求槽");
            wait_for([&] { return worker.snapshot().status == AutoStopStatus::ESTIMATED; });
            publish_present_target(worker, Clock::now() + std::chrono::seconds(1));
            wait_for([&] { return worker.snapshot().target_available; });
            require(allocations.load() == 0, "显式请求在途时独立目标不能分配第二个请求");
            rejected_id = ++watermark;
            require(!worker.request(rejected_id), "占用期间第二个显式请求必须拒绝");
        } else {
            publish_present_target(worker, Clock::now() + std::chrono::seconds(1));
            wait_for([&] { return worker.snapshot().status == AutoStopStatus::ESTIMATED; });
            accepted_id = worker.snapshot().request_id;
            rejected_id = ++watermark;
            require(allocations.load() == 1 && !worker.request(rejected_id),
                "独立先到只分配一次，后到显式请求必须拒绝");
        }
        require(worker.snapshot().requests == 1 && worker.snapshot().request_id == accepted_id,
            "混合调用方只能有一个已接收请求且归属不变");
        worker.cancel(rejected_id);
        const auto next_focus_reads = focus_reads.load() + 2;
        wait_for([&] { return focus_reads.load() >= next_focus_reads; });
        require(worker.snapshot().canceled == 0 && worker.snapshot().request_id == accepted_id,
            "未取得请求槽的调用方取消不得清理已接收owner");
        worker.cancel(accepted_id);
        // 等worker处理取消并重新检查准入，不能只命中清理与错误重入之间的瞬时窗口。
        const auto after_cancel_reads = focus_reads.load() + 16;
        wait_for([&] { return focus_reads.load() >= after_cancel_reads; });
        try {
            wait_for([&] { return fake->released() && worker.snapshot().canceled == 1; });
        } catch (...) {
            const auto state = worker.snapshot();
            std::cerr << "混合归属失败：explicit_first=" << explicit_first
                << " accepted=" << accepted_id << " rejected=" << rejected_id
                << " requests=" << state.requests << " canceled=" << state.canceled
                << " allocations=" << allocations.load() << " recovery=" << state.recovery_pending
                << " target=" << state.target_available << " released=" << fake->released()
                << " status=" << AutoStopStatusName(state.status)
                << " block=" << AutoStopBlockReasonName(state.block_reason) << '\n';
            throw;
        }
        require(worker.snapshot().requests == 1, "正确owner取消只能清理原请求，不生成替代请求");
        if (explicit_first) {
            publish_present_target(worker, Clock::now() + std::chrono::seconds(1));
            wait_for([&] { return worker.snapshot().requests == 2 && !fake->released(); });
            require(worker.snapshot().request_id > rejected_id && !worker.snapshot().recovery_pending,
                "旧owner取消后新发布目标可重新准入，不要求人工松键");
        }
        worker.stop();
    }
}
void movement_suspension_reentry_contract() {
    using namespace std::chrono_literals;
    auto fake = std::make_shared<Fake>();
    std::atomic<std::uint64_t> id{0}; std::atomic<bool> allowed{true}, block{false};
    std::promise<void> entered_promise, release_promise;
    auto entered = entered_promise.get_future(); auto release = release_promise.get_future().share();
    fake->before_wasd_read = [&] { if (block.exchange(false)) { entered_promise.set_value(); release.wait_for(2s); } };
    AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [&] { return allowed.load(); },
        [&] { return ++id; }, [] { return true; });
    AutoStopConfig config{true, 5}; config.cycle_enabled = true;
    require(worker.start(config), "suspension reentry start");
    ready(worker, fake); publish_present_target(worker, Clock::now() + 2s);
    wait_for([&] { return worker.estimated_completion_id() != 0; });
    require(!worker.snapshot().recovery_pending, "no recovery before movement");
    worker.set_movement_suspended(true);
    wait_for([&] { return worker.movement_suspension_ready(); });
    require(worker.snapshot().recovery_pending, "handoff creates temporary recovery requirement");
    block = true;
    require(entered.wait_for(1s) == std::future_status::ready, "hold suspension worker before reentry");
    worker.set_movement_suspended(false); worker.set_movement_suspended(true);
    release_promise.set_value();
    wait_for([&] { return worker.movement_suspension_ready(); });
    allowed = false;
    worker.set_movement_suspended(false);
    wait_for([&] { return !worker.snapshot().recovery_pending; });
    worker.stop();
}

void movement_shared_worker_contract() {
    using namespace std::chrono_literals;
    auto fake = std::make_shared<Fake>(); fake->activation = false;
    auto arbiter = std::make_shared<AutoStopOutputArbiter>();
    std::atomic<std::uint64_t> id{0};
    AutoStopWorker stop(fake, arbiter, [] { return true; }, [&] { return ++id; }, [] { return true; });
    require(stop.start(AutoStopConfig{true, 0}), "shared auto stop start");
    movement::Worker movement(fake, [] { return true; },
        [&](bool suspended) { stop.set_movement_suspended(suspended); return !suspended || stop.movement_suspension_ready(); });
    movement::Config config; config.large_ctrl_enabled = false; config.enabled = true; config.spin_enabled = false; config.large_enabled = true;
    config.large_duration_ms = 20; config.trigger_guard_ms = 150;
    require(movement.start(config), "shared movement start");
    fake->movement_report(0);
    fake->physical(0); wait_for([&] { return fake->drained(); });
    fake->physical(2); wait_for([&] { return fake->drained(); });
    std::promise<void> entered_promise, release_promise;
    auto entered = entered_promise.get_future(); auto release = release_promise.get_future().share();
    { std::lock_guard lock(fake->mutex); fake->before_cleanup = [&] { entered_promise.set_value(); release.wait_for(2s); }; }
    fake->physical(0);
    wait_for([&] { auto reports = fake->reports(); return std::find(reports.begin(), reports.end(), 8) != reports.end(); });
    fake->movement_report(-1);
    require(entered.wait_for(1s) == std::future_status::ready, "shared cleanup entered");
    wait_for([&] { return movement.snapshot().started == 1; });
    require(fake->moves.load() == 0 && !fake->has_masks(), "movement waits for counterpulse cleanup ACK");
    release_promise.set_value();
    wait_for([&] { return fake->moves.load() > 0; });
    const auto stop_requests = stop.snapshot().requests;
    fake->physical_batch({2, 0, 8, 0});
    wait_for([&] { return movement.snapshot().state == movement::State::COOLDOWN; });
    fake->physical_batch({2, 0, 8, 0});
    wait_for([&] { return fake->drained(); });
    require(stop.snapshot().requests == stop_requests, "no counterpulse during movement and cooldown");
    wait_for([&] { return movement.snapshot().state == movement::State::IDLE; });
    std::this_thread::sleep_for(20ms);
    require(stop.snapshot().requests == stop_requests, "no counterpulse replay after movement");
    movement.stop(); stop.stop();
}

void movement_suspension_contracts() {
    using namespace std::chrono_literals;
    auto fake = std::make_shared<Fake>(); fake->activation = false;
    auto arbiter = std::make_shared<AutoStopOutputArbiter>();
    std::atomic<std::uint64_t> id{0};
    AutoStopWorker worker(fake, arbiter, [] { return true; }, [&] { return ++id; }, [] { return true; });
    require(worker.start(AutoStopConfig{true, 0}), "movement suspension start");
    fake->physical(0); wait_for([&] { return fake->drained(); });
    fake->physical(2); wait_for([&] { return fake->drained(); });
    std::promise<void> cleanup_entered, cleanup_release;
    auto entered = cleanup_entered.get_future();
    auto release = cleanup_release.get_future().share();
    { std::lock_guard lock(fake->mutex); fake->before_cleanup = [&] {
        cleanup_entered.set_value(); release.wait_for(2s);
    }; }
    fake->physical(0);
    wait_for([&] { auto reports = fake->reports(); return std::find(reports.begin(), reports.end(), 8) != reports.end(); });
    worker.set_movement_suspended(true);
    require(entered.wait_for(1s) == std::future_status::ready, "cleanup entered before ready");
    require(!worker.movement_suspension_ready(), "inflight cleanup cannot grant movement");
    require(!worker.request(100) && !worker.resume_movement(1, Clock::now()), "suspension rejects queued work");
    cleanup_release.set_value();
    wait_for([&] { return worker.movement_suspension_ready(); });
    { auto guard = arbiter->try_enter_cleanup(); require(guard.owns_lock(), "ready releases arbiter"); }
    const auto count = fake->reports().size();
    worker.set_movement_suspended(true);
    fake->physical_batch({2, 0, 8, 0});
    wait_for([&] { return fake->drained(); });
    worker.publish_target(Clock::now() + 2s);
    worker.publish_tracking_target(Clock::now() + 2s);
    require(fake->reports().size() == count, "suspended edges produce no counterpulse");
    worker.set_movement_suspended(false);
    worker.set_movement_suspended(false);
    require(!worker.movement_suspension_ready(), "resume revokes ready");
    std::this_thread::sleep_for(20ms);
    fake->physical(0); wait_for([&] { return fake->drained(); });
    std::this_thread::sleep_for(5ms);
    require(fake->reports().size() == count && !worker.snapshot().target_available,
        "resume does not replay edges or targets");
    fake->physical(8); wait_for([&] { return fake->drained(); });
    fake->physical(0);
    wait_for([&] { return fake->reports().size() > count; });
    worker.set_movement_suspended(true);
    wait_for([&] { return worker.movement_suspension_ready(); });
    worker.set_paused(true);
    worker.set_movement_suspended(false);
    std::this_thread::sleep_for(10ms);
    const auto paused_count = fake->reports().size();
    fake->physical_batch({2, 0}); wait_for([&] { return fake->drained(); });
    require(fake->reports().size() == paused_count, "movement resume preserves user pause");
    worker.stop();
    require(!worker.movement_suspension_ready(), "stopped worker cannot grant movement");
}

void fault_rescue_retry_contract(bool delayed_poll) {
    AutoStopConfig config{true, 5};
    config.use_counterpulse_timing = false;
    auto fake = std::make_shared<Fake>();
    std::atomic<bool> allowed{true};
    auto arbiter = std::make_shared<AutoStopOutputArbiter>();
    std::atomic<bool> delay_poll{false}, poll_delayed{false};
    fake->before_poll = [&] {
        if (delay_poll.exchange(false)) {
            // 覆盖工作线程未能在旧5毫秒窗口内轮询的合法调度。
            poll_delayed = true;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    };
    AutoStopWorker worker(fake, arbiter, [&] { return allowed.load(); });
    require(worker.start(config), "故障救援测试启动");
    ready(worker, fake);
    require(worker.request(1), "救援前建立已持键盘债务");
    wait_for([&] { return fake->has_software(); });
    { std::lock_guard<std::mutex> lock(fake->mutex); fake->cleanup_fails = true; }
    worker.cancel(1);
    wait_for([&] { return worker.snapshot().status == AutoStopStatus::FAULT && worker.snapshot().cleanup_unknown; });
    allowed.store(false); worker.set_paused(true);
    const auto reports_before_rescue = fake->reports().size();
    { std::lock_guard<std::mutex> lock(fake->mutex); fake->extra_keys['1'] = true; }
    wait_for([&] { return worker.snapshot().rescue_failed == 1; });
    require(worker.snapshot().cleanup_unknown && !fake->released(), "救援未收到ACK不能报告已归还");
    { std::lock_guard<std::mutex> lock(fake->mutex); fake->cleanup_fails = false; }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    require(worker.snapshot().rescue_attempts == 1, "持续按住救援键不能重复刷清理命令");
    if (delayed_poll) {
        delay_poll = true;
        wait_for([&] { return poll_delayed.load(); });
    }
    std::uint64_t release_polls_before;
    {
        std::lock_guard<std::mutex> lock(fake->mutex);
        release_polls_before = fake->rescue_key_up_polls;
        fake->extra_keys['1'] = false;
    }
    // 必须把真实的新释放快照交给worker；主线程睡眠不代表另一线程已读取输入。
    wait_for([&] {
        std::lock_guard<std::mutex> lock(fake->mutex);
        return fake->rescue_key_up_polls > release_polls_before;
    });
    { std::lock_guard<std::mutex> lock(fake->mutex); fake->extra_keys['1'] = true; }
    wait_for([&] { return fake->released() && worker.snapshot().rescue_succeeded == 1; });
    require(!worker.snapshot().cleanup_unknown && worker.snapshot().rescue_attempts == 2 &&
        fake->reports().size() == reports_before_rescue, "释放再按可重试，救援不能发送新DOWN");
    require(worker.snapshot().status == AutoStopStatus::FAULT, "救援只清急停债务，不解除共享故障锁存");
    require(!arbiter->try_enter_aim().owns_lock(), "救援成功不得清除共享输出故障");
    worker.stop();
}

void diagnostic_hud_transaction_contract(bool revoke_permission = false) {
    using namespace std::chrono_literals;
    std::vector<int> disabled_reports, disabled_masks;
    for (const bool enabled : {false, true}) {
        auto fake = std::make_shared<Fake>();
        std::atomic<std::uint64_t> id{0};
        std::atomic<bool> allowed{true};
        AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [&] { return allowed.load(); },
            [&] { return ++id; }, [] { return true; });
        AutoStopConfig config{true, 5}; config.experimental_hud_model = true;
        worker.set_diagnostics_enabled(enabled);
        require(worker.start(config), "HUD诊断事务启动失败");
        ready(worker, fake); // 复用现有HUD真实全松同步后持W的生产Fake场景。
        const AutoStopTargetEvidence evidence{6, 77, clock_ns()};
        const auto deadline = Clock::now() + 2s;
        worker.publish_tracking_target(deadline, evidence);
        worker.publish_target(deadline, AutoStopBlockReason::NONE, evidence);
        wait_for([&] { return worker.estimated_completion_id() != 0; });
        const auto state = worker.snapshot();
        require(state.experimental_hud_model && !state.fire_permitted && !state.stop_evidence_available &&
            state.completion_ready_ns - state.counter_release_ack_ns == 18'000'000,
            "HUD诊断不能改变模型资格边界或最终UP ACK后18ms合同");
        // 正常停止也必须经过活动请求取消、后端清理和owner归还；记录开启时覆盖同一路径。
        if (revoke_permission) {
            allowed = false;
            wait_for([&] { return worker.snapshot().canceled == 1 && fake->released(); });
        }
        worker.stop();
        std::vector<int> reports, masks;
        { std::lock_guard lock(fake->mutex); reports = fake->software; masks = fake->masks; }
        require(reports == std::vector<int>({0, 4, 0}) && masks == std::vector<int>({1, 2, 4, 8}) && fake->released(),
            "HUD目标事务必须保持四键屏蔽、初始零、反向S、最终零及停止清理");
        const auto log = worker.execution_log();
        if (!enabled) {
            disabled_reports = reports; disabled_masks = masks;
            require(log.events.empty() && log.last_sequence == 0, "关闭诊断的HUD事务不得记录事件");
            continue;
        }
        require(reports == disabled_reports && masks == disabled_masks && log.dropped_count == 0,
            "HUD诊断开关两轮输出序列须完全相同且有限正常事务无诊断丢失");
        bool started = false, estimated = false, canceled = false, returned = false, stopped = false;
        int mask_commands = 0, keyboard_commands = 0, cleanups = 0, cancellations = 0;
        std::uint64_t previous_sequence = 0;
        for (const auto& event : log.events) {
            require(event.sequence == ++previous_sequence, "HUD单事务诊断事件不得缺号或重排");
            started |= event.kind == AutoStopExecutionKind::REQUEST_STARTED && event.independent && event.request_id == 1 &&
                event.target.observation_epoch == evidence.observation_epoch && event.target.observation_sequence == evidence.observation_sequence;
            estimated |= event.kind == AutoStopExecutionKind::ESTIMATED && event.request_id == 1 &&
                event.completion_ready_ns == state.completion_ready_ns;
            if (event.kind == AutoStopExecutionKind::CANCELED && event.request_id == 1) {
                ++cancellations;
                const std::string_view reason(event.reason);
                // stop既可在轮询等待处结束，也可先被本轮许可检查观察到；两者都须完整归还同一请求。
                canceled |= reason == "permission_revoked" || (!revoke_permission && reason == "worker_stopped");
            }
            returned |= event.kind == AutoStopExecutionKind::MOVEMENT_RETURNED && event.request_id == 1 && !event.cleanup_unknown;
            stopped |= event.kind == AutoStopExecutionKind::WORKER_STOPPED;
            if (event.kind != AutoStopExecutionKind::BACKEND_RESULT || event.request_id != 1) continue;
            const auto begin = std::find_if(log.events.begin(), log.events.end(), [&](const auto& value) {
                return value.kind == AutoStopExecutionKind::BACKEND_BEGIN && value.backend_call_id == event.backend_call_id;
            });
            require(begin != log.events.end() && begin->sequence < event.sequence && begin->command_id == event.command_id &&
                event.receipt == KeyboardDisposition::ACKNOWLEDGED && event.call_started_ns <= event.protocol_ack_received_ns &&
                event.protocol_ack_received_ns <= event.backend_completed_ns && event.backend_completed_ns <= event.observed_at_ns,
                "HUD后端事务须完整保留开始、ACK、返回和命令身份");
            if (event.backend_action == AutoStopBackendAction::MASK) ++mask_commands;
            if (event.backend_action == AutoStopBackendAction::CLEANUP) ++cleanups;
            if (event.backend_action == AutoStopBackendAction::KEYBOARD) {
                ++keyboard_commands;
                require(keyboard_commands <= 3 && event.command_mask == reports[keyboard_commands - 1] &&
                    event.software_mask == (keyboard_commands == 3 ? 4 : 0) && event.physical_wasd_mask == 1,
                    "HUD监听物理方向不能混成初始零、反向或释放软件报告");
            }
        }
        const bool transaction_complete = started && estimated && canceled && returned && stopped &&
            mask_commands == 4 && keyboard_commands == 3 && cleanups == 1 && cancellations == 1;
        if (!transaction_complete) {
            std::cerr << "HUD诊断阶段：撤销许可=" << revoke_permission << " started=" << started << " estimated=" << estimated <<
                " canceled=" << canceled << " returned=" << returned << " stopped=" << stopped <<
                " mask=" << mask_commands << " keyboard=" << keyboard_commands << " cleanup=" << cleanups <<
                " cancellations=" << cancellations << '\n';
        }
        require(transaction_complete,
            "HUD开启记录必须完整经过请求、动态制动、估计资格、取消和清理，不能由关闭日志掩盖锁重入");
    }
}

void diagnostic_execution_contracts() {
    diagnostic_hud_transaction_contract();
    diagnostic_hud_transaction_contract(true);
    AutoStopConfig config{true, 5};
    std::vector<int> disabled_reports;
    for (const bool enabled : {false, true}) {
        auto fake = std::make_shared<Fake>();
        AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; });
        worker.set_diagnostics_enabled(enabled);
        require(worker.start(config), "诊断契约启动失败");
        ready(worker, fake);
        worker.publish_target(Clock::now() + std::chrono::seconds(2), AutoStopBlockReason::NONE, {4, 56, 123456});
        require(worker.request(101), "诊断契约请求失败");
        wait_for([&] { return worker.snapshot().status == AutoStopStatus::ESTIMATED; });
        { std::lock_guard lock(fake->mutex); fake->extra_keys[1] = true; }
        wait_for([&] { std::lock_guard lock(fake->mutex); return fake->left_down_polls != 0; });
        std::uint64_t up_polls = 0;
        { std::lock_guard lock(fake->mutex); fake->extra_keys[1] = false; up_polls = fake->left_up_polls; }
        wait_for([&] { std::lock_guard lock(fake->mutex); return fake->left_up_polls > up_polls; });
        worker.cancel();
        wait_for([&] { return fake->has_cleanup(); });
        { std::lock_guard lock(fake->mutex); fake->activation = false; }
        fake->physical(0);
        wait_for([&] { return worker.snapshot().block_reason == AutoStopBlockReason::ACTIVATION_NOT_HELD; });
        worker.stop();
        const auto reports = fake->reports();
        // H40既有合同包含初始零报告，随后反向和最终释放，三次ACK都不能省略。
        require(reports == std::vector<int>({0, 4, 0}) && fake->released(),
            "诊断开关不能改变真实生产接口的初始零、反向、释放或清理输出");
        if (!enabled) disabled_reports = reports;
        else require(reports == disabled_reports, "开启诊断与关闭诊断必须产生完全相同的键盘报告序列");
        const auto log = worker.execution_log();
        if (!enabled) {
            require(log.events.empty() && log.last_sequence == 0 && !log.enabled,
                "诊断默认关闭时不得持续记录或消耗事件序号");
            continue;
        }
        require(log.enabled && log.dropped_count == 0 && !log.events.empty(), "有限正常事务应完整记录");
        bool request = false, estimated = false, canceled = false, returned = false;
        bool physical = false, left_down = false, left_up = false, worker_end = false, idle_input = false, idle_block = false;
        int masked = 0, keyboard = 0;
        std::uint64_t sequence = 0;
        for (const auto& event : log.events) {
            require(event.sequence == ++sequence && event.generation != 0 && event.observed_at_ns > 0,
                "急停事件须有连续序号、诊断代际和单调时钟");
            require(std::string_view(AutoStopExecutionKindName(event.kind)) != "UNKNOWN", "事件类型必须可读");
            physical |= event.kind == AutoStopExecutionKind::INPUT_CHANGED && event.event_wasd_mask == 1;
            if (event.kind == AutoStopExecutionKind::INPUT_CHANGED && std::string_view(event.reason) == "monitor_snapshot") {
                left_down |= event.left_button_held;
                left_up |= left_down && !event.left_button_held;
                idle_input |= !event.activation_held && event.input_valid && event.request_id == 0;
            }
            idle_block |= event.kind == AutoStopExecutionKind::BLOCK_CHANGED && event.block_reason == AutoStopBlockReason::ACTIVATION_NOT_HELD &&
                event.request_id == 0;
            if (event.kind == AutoStopExecutionKind::REQUEST_STARTED) {
                request = event.request_id == 101 && event.target.observation_epoch == 4 && event.target.observation_sequence == 56 &&
                    event.target.source_observed_ns == 123456;
            }
            estimated |= event.kind == AutoStopExecutionKind::ESTIMATED && event.request_id == 101;
            canceled |= event.kind == AutoStopExecutionKind::CANCELED && event.request_id == 101;
            returned |= event.kind == AutoStopExecutionKind::MOVEMENT_RETURNED && event.request_id == 101 && !event.cleanup_unknown;
            worker_end |= event.kind == AutoStopExecutionKind::WORKER_STOPPED;
            if (event.kind != AutoStopExecutionKind::BACKEND_RESULT) continue;
            const auto begin = std::find_if(log.events.begin(), log.events.end(), [&](const auto& value) {
                return value.kind == AutoStopExecutionKind::BACKEND_BEGIN && value.backend_call_id == event.backend_call_id;
            });
            require(begin != log.events.end() && begin->call_started_ns == event.call_started_ns && begin->sequence < event.sequence,
                "后端开始与返回须按唯一调用身份关联");
            if (!event.datagram_sent) continue; // 无历史债务的启动清理可能合法地没有后端调用。
            require(event.receipt == KeyboardDisposition::ACKNOWLEDGED && event.call_started_ns <= event.protocol_ack_received_ns &&
                event.protocol_ack_received_ns <= event.backend_completed_ns && event.backend_completed_ns <= event.observed_at_ns,
                "回执须保留提交、ACK、后端完成及返回观察时间");
            if (event.backend_action == AutoStopBackendAction::MASK) ++masked;
            if (event.backend_action == AutoStopBackendAction::KEYBOARD) {
                ++keyboard;
                require(keyboard <= 3 && event.physical_wasd_mask == 1 && event.command_mask == reports[keyboard - 1] &&
                    event.software_mask == (keyboard == 3 ? 4 : 0),
                    "物理监听、调用前软件状态与本次请求mask必须分别记录");
            }
        }
        require(request && estimated && canceled && returned && physical && left_down && left_up && worker_end && idle_input && idle_block &&
            masked == 1 && keyboard == 3,
            "急停输入、左键、目标身份、制动、估计完成、撤销和归还事件链缺失");
        const auto filtered = worker.execution_log(log.last_sequence);
        require(filtered.events.empty() && filtered.first_sequence == log.first_sequence && filtered.last_sequence == log.last_sequence,
            "空过滤结果仍须保留全环水位，查询不能消费事件");
        worker.set_diagnostics_enabled(false);
        const auto stopped = worker.execution_log();
        require(stopped.events.back().kind == AutoStopExecutionKind::RECORDING_STOPPED && !stopped.enabled,
            "关闭须保存显式边界并停止新增");
        require(worker.start(config), "同worker诊断关闭后重启失败");
        worker.stop();
        require(worker.execution_log().last_sequence == stopped.last_sequence, "start不能自行重新开启诊断或重置序号");
        worker.set_diagnostics_enabled(true);
        const auto resumed = worker.execution_log(stopped.last_sequence);
        require(resumed.events.size() == 1 && resumed.events.front().kind == AutoStopExecutionKind::RECORDING_STARTED &&
            resumed.events.front().sequence == stopped.last_sequence + 1 && resumed.generation > stopped.generation,
            "重新开启须跨段连续计数且明确新代际");
    }
    {
        auto fake = std::make_shared<Fake>(); fake->software_fail_at = 1;
        AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; });
        worker.set_diagnostics_enabled(true); require(worker.start(config), "未知回执诊断启动失败");
        ready(worker, fake); require(worker.request(202), "未知回执诊断请求失败");
        wait_for([&] { return worker.snapshot().status == AutoStopStatus::FAULT; }); worker.stop();
        const auto log = worker.execution_log();
        require(std::any_of(log.events.begin(), log.events.end(), [](const auto& event) {
            return event.kind == AutoStopExecutionKind::BACKEND_RESULT && event.backend_action == AutoStopBackendAction::KEYBOARD &&
                event.receipt == KeyboardDisposition::APPLICATION_UNKNOWN;
        }) && std::any_of(log.events.begin(), log.events.end(), [](const auto& event) {
            return event.kind == AutoStopExecutionKind::CANCELED && std::string_view(event.reason) == "keyboard_not_acknowledged";
        }) && fake->released(), "未知ACK不能伪造成成功，也必须保留清理链");
    }
    {
        auto fake = std::make_shared<Fake>();
        AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; });
        worker.set_diagnostics_enabled(true); require(worker.start(config), "输入缺口诊断启动失败");
        ready(worker, fake); require(worker.request(303), "输入缺口诊断请求失败");
        wait_for([&] { return fake->has_software(); });
        { std::lock_guard lock(fake->mutex); fake->gap = true; fake->cleanup_fails = true; }
        wait_for([&] { return worker.snapshot().cleanup_unknown; });
        { std::lock_guard lock(fake->mutex); fake->cleanup_fails = false; }
        worker.stop();
        const auto log = worker.execution_log();
        require(std::any_of(log.events.begin(), log.events.end(), [](const auto& event) {
            return event.kind == AutoStopExecutionKind::INPUT_GAP && std::string_view(event.reason) == "wasd_history_unavailable";
        }) && std::any_of(log.events.begin(), log.events.end(), [](const auto& event) {
            return event.kind == AutoStopExecutionKind::CLEANUP_UNKNOWN && event.cleanup_unknown && event.request_id == 303;
        }) && std::any_of(log.events.begin(), log.events.end(), [](const auto& event) {
            return event.kind == AutoStopExecutionKind::BACKEND_RESULT && event.backend_action == AutoStopBackendAction::CLEANUP &&
                event.receipt == KeyboardDisposition::APPLICATION_UNKNOWN;
        }) && fake->released(), "输入历史缺口与清理未知须显式保留，后续补清理不能抹掉原始故障");
    }
    {
        auto fake = std::make_shared<Fake>();
        AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; });
        for (std::size_t i = 0; i < kAutoStopExecutionCapacity + 17; ++i) worker.set_diagnostics_enabled(i % 2 == 0);
        const auto log = worker.execution_log();
        require(log.events.size() == kAutoStopExecutionCapacity && log.last_sequence == kAutoStopExecutionCapacity + 17 &&
            log.dropped_count == 17 && log.first_sequence == 18, "环覆盖必须有界并公开精确丢失与保留水位");
        require(worker.execution_log(log.last_sequence).events.empty() && worker.execution_log().events.size() == log.events.size(),
            "多个消费者的游标互不消费或清空证据");
    }
}

int main(int argc, char** argv) {
    try {
        if (argc == 2 && std::string_view(argv[1]) == "--stationary-edges") {
            stationary_edge_contracts();
            return 0;
        }
        diagnostic_execution_contracts();
        if (argc == 2 && std::string_view(argv[1]) == "--diagnostics") {
            std::cout << "急停有限事件环、诊断启停和生产回执专项通过\n"; return 0;
        }
        if (argc == 2 && std::string_view(argv[1]) == "--rescue-retry") {
            fault_rescue_retry_contract(false);
            fault_rescue_retry_contract(true);
            return 0;
        }
        movement_suspension_contracts();
        movement_suspension_reentry_contract();
        movement_shared_worker_contract();
        if (argc == 2 && std::string_view(argv[1]) == "--movement-suspension") return 0;
        if (argc == 2 && std::string_view(argv[1]) == "--hud-manual-rearm-poll") {
            hud_manual_release_contracts(2);
            return 0;
        }
        if (argc == 2 && std::string_view(argv[1]) == "--hud-manual-rearm-report") {
            hud_manual_release_contracts(3);
            return 0;
        }
        if (argc == 2 && std::string_view(argv[1]) == "--hud-manual") {
            hud_manual_release_contracts();
            return 0;
        }
        if (argc == 2 && std::string_view(argv[1]) == "--mixed-owner") {
            mixed_request_owner_contracts();
            return 0;
        }
        if (argc == 2 && std::string_view(argv[1]) == "--automatic-recovery") {
            automatic_recovery_contracts(false);
            automatic_recovery_contracts(true);
            std::cout << "H40与HUD持续许可自动恢复专项通过\n";
            return 0;
        }
        if (argc == 2 && std::string_view(argv[1]) == "--cycle-cleanup-direction") {
            cycle_cleanup_direction_contracts(false);
            cycle_cleanup_direction_contracts(true);
            std::cout << "H40与HUD循环清理方向变化及断流反例专项通过\n";
            return 0;
        }
        if (argc == 2 && std::string_view(argv[1]) == "--corrected-cycle") {
            corrected_cycle_timing_contracts();
            std::cout << "纠正时序循环固定相位、归还与安全撤销专项通过\n";
            return 0;
        }
        if (argc == 2 && std::string_view(argv[1]) == "--hud-reference") {
            hud_overlap_reversal_contracts();
            hud_trigger_idle_after_weapon_cleanup();
            hud_threshold_worker_contracts();
            hud_threshold_worker_rechecks_speed();
            hud_threshold_worker_ack_window_recheck();
            hud_speed_shadow_snapshot_contracts();
            hud_speed_shadow_non_stop_and_gap_contracts();
            automatic_recovery_contracts(true);
            hud_reference_output_contracts();
            cycle_cleanup_direction_contracts(true);
            cleanup_report_preserves_next_brake(true);
            manual_release_contracts(true);
            target_loss_releases_hold(true);
            weapon_session_recovery_contracts(true);
            weapon_hotkey_nonfireable_context(true);
            std::cout << "HUD实验worker专项通过：动态计划、ACK、目标消失、武器恢复与自动核验\n";
            return 0;
        }
        weapon_hotkey_nonfireable_context();
        if (argc == 2 && std::string_view(argv[1]) == "--nonfireable-switch") return 0;
        rescue_rearm_preserves_real_input();
        if (argc == 2 && std::string_view(argv[1]) == "--rescue-continuity") return 0;
        held_direction_after_overlap_brakes();
        if (argc == 2 && std::string_view(argv[1]) == "--held-direction") return 0;
        corrected_cycle_timing_contracts();
        stationary_edge_contracts();
        acquisition_direction_change_retries();
        if (argc == 2 && std::string_view(argv[1]) == "--acquisition-direction") {
            std::cout << "取得控制期间换向与安全断点专项通过\n"; return 0;
        }
        weapon_change_during_cycle_cleanup();
        if (argc == 2 && std::string_view(argv[1]) == "--weapon-cleanup") return 0;
        cleanup_report_preserves_next_brake();
        if (argc == 2 && std::string_view(argv[1]) == "--cleanup-report") return 0;
        automatic_recovery_contracts(false);
        cycle_cleanup_direction_contracts(false);
        weapon_without_stop_skips_braking();
        if (argc == 2 && std::string_view(argv[1]) == "--weapon-no-stop") return 0;
        tracking_target_loss_hold();
        if (argc == 2 && std::string_view(argv[1]) == "--tracking-hold") return 0;
        target_loss_releases_hold();
        if (argc == 2 && std::string_view(argv[1]) == "--target-loss") return 0;
        weapon_session_recovery_contracts();
        trigger_idle_contracts();
        if (argc == 1) {
            hud_trigger_idle_after_weapon_cleanup();
            hud_speed_shadow_snapshot_contracts();
            hud_speed_shadow_non_stop_and_gap_contracts();
        }
        if (argc == 2 && std::string_view(argv[1]) == "--manual-fire") {
            manual_fire_retains_stop_contracts();
            std::cout << "人工开火保持急停专项通过\n";
            return 0;
        }
        manual_release_contracts();
        if (argc == 2 && std::string_view(argv[1]) == "--manual-release") {
            std::cout << "手动松键急停worker专项通过\n";
            return 0;
        }
        manual_fire_retains_stop_contracts();
        bounded_aim_transaction_wait();
        const AutoStopConfig config = [] {
            AutoStopConfig legacy{true, 5};
            legacy.use_counterpulse_timing = false;
            return legacy;
        }();
        for (const int cleanup_case : {0, 1, 3, 4, 5, 6}) {
            auto fake = std::make_shared<Fake>();
            std::atomic<std::uint64_t> id{0};
            AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
                [&] { return ++id; }, [] { return true; });
            AutoStopConfig cycle{true, 5}; cycle.cycle_enabled = true;
            require(worker.start(cycle), "持续按键循环回归启动");
            ready(worker, fake);
            publish_present_target(worker, Clock::now() + std::chrono::seconds(2));
            wait_for([&] { return worker.estimated_completion_id() != 0; });
            const auto completed_id = worker.estimated_completion_id();
            require(!worker.resume_movement(completed_id + 1, Clock::now() + std::chrono::seconds(1)),
                "旧或错误请求不得归还其他周期");
            if (cleanup_case != 0) {
                std::lock_guard<std::mutex> lock(fake->mutex);
                fake->cleanup_report_mode = cleanup_case == 1 ? 1 : cleanup_case - 1;
            }
            const auto deadline = Clock::now() + std::chrono::milliseconds(180);
            require(worker.resume_movement(completed_id, deadline), "点射释放确认后可投递归还");
            wait_for([&] { return fake->released(); });
            if (cleanup_case >= 2) {
                wait_for([&] { return worker.snapshot().recovery_pending; });
                require(worker.snapshot().cycle_count == 0, "清理期间缺口、无效报告、换代或时间倒退不得伪造模型承接");
            } else {
                wait_for([&] { return worker.snapshot().cycle_count == 1; });
                require(worker.snapshot().cycle_moving, "归还成功显示真实移动阶段");
                require(worker.snapshot().requests == 1, "移动期限前不得立即重接管");
                wait_for([&] { return worker.snapshot().requests == 2; });
                wait_for([&] { return worker.estimated_completion_id() > completed_id; });
                require(Clock::now() >= deadline, "按住方向与允许键时按期限发起下一次急停");
                require(!worker.snapshot().recovery_pending, "成功循环不要求松键重按");
            }
            worker.stop();
        }
        for (int change = 0; change < 3; ++change) {
            auto fake = std::make_shared<Fake>();
            std::atomic<std::uint64_t> id{0};
            std::atomic<bool> changed{false};
            AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
                [&] { return ++id; }, [] { return true; }, [&] {
                    const bool next = changed.load();
                    return AutoStopWeaponContext{true, !(change == 0 && next),
                        change == 2 && next ? 2u : 1u, change == 1 && next ? "m4a4" : "ak47"};
                });
            require(worker.start(AutoStopConfig{true, 5}), "GSI上下文回归启动");
            ready(worker, fake);
            publish_present_target(worker, Clock::now() + std::chrono::seconds(2));
            wait_for([&] { return worker.estimated_completion_id() != 0; });
            changed.store(true);
            wait_for([&] { return fake->released() && worker.snapshot().canceled == 1; });
            require(worker.estimated_completion_id() == 0, "武器失效或变化撤销估计资格");
            if (change == 0) {
                wait_for([&] { return worker.snapshot().block_reason == AutoStopBlockReason::WEAPON_CONTEXT; });
                require(worker.snapshot().recovery_pending, "武器失效期间等待自动重新核验");
                changed.store(false);
            }
            wait_for([&] { return !worker.snapshot().recovery_pending; });
            require(worker.snapshot().requests == 1, "GSI恢复不能复用旧目标再次接管");
            publish_present_target(worker, Clock::now() + std::chrono::seconds(2));
            wait_for([&] { return worker.snapshot().requests == 2; });
            worker.stop();
        }
        {
            auto fake = std::make_shared<Fake>(); fake->reverse_ack_delay_ms = 25;
            std::atomic<std::uint64_t> id{0};
            AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
                [&] { return ++id; }, [] { return true; });
            AutoStopConfig h40{true, 5};
            require(worker.start(h40), "H40生产worker回归启动");
            ready(worker, fake);
            publish_present_target(worker, Clock::now() + std::chrono::seconds(1));
            wait_for([&] { return worker.snapshot().completion_ready_ns != 0; });
            const auto settling = worker.snapshot();
            require(settling.use_counterpulse_timing && settling.counter_hold_ms == 40 && settling.shot_after_release_ms == 18 &&
                settling.completion_ready_ns - settling.counter_release_ack_ns == 18000000,
                "生产快照明确H40与最终zero ACK加18ms截止");
            while (clock_ns() < settling.completion_ready_ns) {
                const auto before = clock_ns();
                const auto completion = worker.estimated_completion_id();
                if (clock_ns() < settling.completion_ready_ns && before < settling.completion_ready_ns)
                    require(completion == 0, "18ms到期前不能发布独立完成id");
                std::this_thread::yield();
            }
            wait_for([&] { return worker.estimated_completion_id() != 0; });
            { std::lock_guard<std::mutex> lock(fake->mutex);
              require(fake->software == std::vector<int>({0, 4, 0}), "H40只发zero反向zero，不注入正向移动或循环");
              require(fake->software_started[2] - fake->software_ack[1] >= std::chrono::milliseconds(40),
                  "反向ACK迟到后仍完整等待40ms才发zero"); }
            worker.stop();
            require(fake->released(), "H40停止归还全部屏蔽及软件键");
        }
        for (int revoke = 0; revoke < 3; ++revoke) {
            auto fake = std::make_shared<Fake>(); std::atomic<std::uint64_t> id{0};
            AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
                [&] { return ++id; }, [] { return true; });
            auto h40 = config; h40.use_counterpulse_timing = true; h40.shot_after_release_ms = 150;
            require(worker.start(h40), "H40等待期取消回归启动"); ready(worker, fake);
            publish_present_target(worker, Clock::now() + std::chrono::seconds(1));
            wait_for([&] { return worker.snapshot().completion_ready_ns != 0; });
            if (revoke == 0) worker.set_paused(true);
            if (revoke == 1) { std::lock_guard<std::mutex> lock(fake->mutex); fake->activation = false; }
            if (revoke == 2) {
                { std::lock_guard<std::mutex> lock(fake->mutex); fake->cleanup_fails = true; }
                worker.cancel(worker.snapshot().request_id);
            }
            wait_for([&] { return worker.snapshot().canceled != 0; });
            require(worker.estimated_completion_id() == 0 && worker.snapshot().completed == 0,
                "等待期暂停/松键/清理故障不能提升为完成");
            if (revoke == 2) require(worker.snapshot().cleanup_unknown, "未知清理保留债务");
            worker.stop();
        }
        for (int revoke = 0; revoke < 3; ++revoke) {
            auto fake = std::make_shared<Fake>();
            std::atomic<std::uint64_t> id{0};
            AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
                [&] { return ++id; }, [] { return true; });
            require(worker.start(config), "独立估计资格回归启动");
            ready(worker, fake);
            require(worker.estimated_completion_id() == 0, "尚未完成不能提供估计资格");
            publish_present_target(worker, Clock::now() + std::chrono::seconds(1));
            wait_for([&] { return worker.snapshot().status == AutoStopStatus::ESTIMATED; });
            const auto completed_id = worker.estimated_completion_id();
            require(completed_id != 0 && completed_id == worker.snapshot().request_id && !worker.snapshot().fire_permitted,
                "独立完成提供对应id，不能伪造严格观察开火资格");
            if (revoke == 0) worker.cancel(completed_id);
            if (revoke == 1) worker.set_paused(true);
            if (revoke == 2) { std::lock_guard<std::mutex> lock(fake->mutex); fake->activation = false; }
            require(worker.estimated_completion_id() == 0, "取消、暂停、允许键松开必须立即撤销估计资格");
            wait_for([&] { return fake->released(); });
            worker.stop();
            require(worker.estimated_completion_id() == 0, "停止后估计资格保持归零");
        }
        {
            auto fake = std::make_shared<Fake>();
            std::atomic<std::uint64_t> id{0};
            AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
                [&] { return ++id; }, [] { return true; });
            require(worker.start(config), "持续侧键下A/D重叠换向回归启动");
            fake->physical(0);
            wait_for([&] { return worker.snapshot().status == AutoStopStatus::READY; });
            for (const auto mask : {2, 10, 8, 10, 2}) {
                fake->physical(static_cast<std::uint8_t>(mask));
                wait_for([&] { return fake->drained(); });
            }
            publish_present_target(worker, Clock::now() + std::chrono::seconds(5));
            const auto limit = Clock::now() + std::chrono::milliseconds(300);
            while (Clock::now() < limit && !fake->has_masks()) {
                for (const auto mask : {10, 8, 10, 2}) {
                    fake->physical(static_cast<std::uint8_t>(mask));
                    wait_for([&] { return fake->drained(); });
                }
            }
            require(fake->has_masks(), "健康A/D重叠换向后进框不得永久等待四键全松而完全不接管");
            wait_for([&] { return worker.snapshot().status == AutoStopStatus::MASKED; });
            require(worker.snapshot().requests == 1 && worker.snapshot().completed == 0 &&
                !worker.snapshot().fire_permitted, "仅屏蔽不是估算停稳，不得授予开火");
            require(worker.estimated_completion_id() == 0, "仅屏蔽不能提供估计完成id");
            const auto masked_reports = fake->reports();
            require(!masked_reports.empty() && std::all_of(masked_reports.begin(), masked_reports.end(),
                [](int mask) { return mask == 0; }), "模型不可用时只能发送零软件报告");
            worker.publish_target({});
            for (const auto mask : {10, 8, 10, 2, 8, 10, 2, 10, 8}) {
                fake->physical(static_cast<std::uint8_t>(mask));
                wait_for([&] { return fake->drained(); });
                std::lock_guard<std::mutex> lock(fake->mutex);
                require(fake->installed_masks == 15 && fake->current_software == 0 && fake->cleanups == 0,
                    "仅屏蔽后持续乱按AD及重叠不能解除四键屏蔽");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(520));
            require(worker.snapshot().status == AutoStopStatus::MASKED && worker.snapshot().requests == 1 &&
                fake->reports() == masked_reports && !fake->released(),
                "跟踪仍有效时仅准星准入失效不解除屏蔽，500ms不是保持期限");
            { std::lock_guard<std::mutex> lock(fake->mutex); fake->activation = false; }
            wait_for([&] { return fake->released() && worker.snapshot().canceled == 1; });
            // 当前仍持D，不补任何全松事件，恢复侧键应可重新进入仅屏蔽。
            { std::lock_guard<std::mutex> lock(fake->mutex); fake->activation = true; }
            publish_present_target(worker, Clock::now() + std::chrono::seconds(5));
            wait_for([&] { return worker.snapshot().requests == 2 && worker.snapshot().status == AutoStopStatus::MASKED; });
            const auto repeated_reports = fake->reports();
            require(std::all_of(repeated_reports.begin(), repeated_reports.end(), [](int mask) { return mask == 0; }) &&
                worker.snapshot().completed == 0 && !worker.snapshot().fire_permitted,
                "持键重入仅屏蔽不得伪造模型历史或发非零报告");
            fake->physical(0);
            wait_for([&] { return fake->released() && worker.snapshot().canceled == 2; });
            wait_for([&] { return worker.snapshot().status == AutoStopStatus::READY; });
            require(worker.estimated_completion_id() == 0 && worker.snapshot().completed == 0 &&
                !worker.snapshot().cleanup_unknown && !worker.snapshot().fire_permitted,
                "仅屏蔽全松清理后回空闲，不伪造估计完成或停稳资格");
            fake->physical(0);
            wait_for([&] { return fake->drained(); });
            require(fake->reports() == repeated_reports && worker.snapshot().requests == 2,
                "持续按许可键全松后不得补发反向或重新申请屏蔽");
            { std::lock_guard<std::mutex> lock(fake->mutex);
              require(fake->activation && fake->installed_masks == 0 && fake->current_software == 0,
                  "许可键持续按住时全松仍归还四键屏蔽"); }
            worker.stop();
            require(fake->released(), "停止仅屏蔽必须归还全部键盘债务");
        }
        for (int reason = 0; reason < 11; ++reason) {
            auto fake = std::make_shared<Fake>();
            std::atomic<std::uint64_t> id{0};
            std::atomic<bool> permitted{true}, focused{true};
            AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [&] { return permitted.load(); },
                [&] { return ++id; }, [&] { return focused.load(); });
            require(worker.start(config), "仅屏蔽安全撤销矩阵启动");
            fake->physical(0);
            wait_for([&] { return worker.snapshot().status == AutoStopStatus::READY; });
            for (const auto mask : {2, 10, 8}) {
                fake->physical(static_cast<std::uint8_t>(mask));
                wait_for([&] { return fake->drained(); });
            }
            publish_present_target(worker, Clock::now() + std::chrono::seconds(5));
            wait_for([&] { return worker.snapshot().status == AutoStopStatus::MASKED; });
            if (reason == 0) focused.store(false);
            if (reason == 1) permitted.store(false);
            if (reason == 2) { std::lock_guard<std::mutex> lock(fake->mutex); fake->gap = true; }
            if (reason == 3) { std::lock_guard<std::mutex> lock(fake->mutex); fake->healthy = false; }
            if (reason == 4) { std::lock_guard<std::mutex> lock(fake->mutex); fake->end = true; }
            if (reason == 5) worker.set_paused(true);
            if (reason == 6) worker.cancel(worker.snapshot().request_id);
            if (reason == 7) { std::lock_guard<std::mutex> lock(fake->mutex);
                fake->events.push_back({8, false, 1, ++fake->sequence, clock_ns()}); }
            if (reason == 8) { std::lock_guard<std::mutex> lock(fake->mutex);
                fake->events.push_back({8, true, 2, ++fake->sequence, clock_ns()}); }
            if (reason == 9) { std::lock_guard<std::mutex> lock(fake->mutex);
                fake->sequence += 2;
                fake->events.push_back({8, true, 1, fake->sequence, clock_ns()}); }
            if (reason == 10) { std::lock_guard<std::mutex> lock(fake->mutex);
                fake->events.push_back({8, true, 1, ++fake->sequence, 0});
                fake->held = 0;
                fake->events.push_back({0, true, 1, ++fake->sequence, clock_ns()}); }
            wait_for([&] { return fake->released() && worker.snapshot().canceled != 0; });
            const auto reports = fake->reports();
            require(std::all_of(reports.begin(), reports.end(), [](int mask) { return mask == 0; }) &&
                worker.snapshot().completed == 0 && !worker.snapshot().fire_permitted,
                "仅屏蔽遇失焦、安全撤销、缺口、失联、End、暂停、取消、无效事件或换代必须归还且不发非零");
            worker.stop();
        }
        for (int failure = 0; failure < 6; ++failure) {
            auto fake = std::make_shared<Fake>();
            std::atomic<std::uint64_t> id{0};
            AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
                [&] { return ++id; }, [] { return true; });
            if (failure < 4) fake->mask_fail_at = static_cast<std::size_t>(failure + 1);
            if (failure == 4) fake->software_fail_at = 1;
            require(worker.start(config), "仅屏蔽ACK故障矩阵启动");
            fake->physical(0);
            wait_for([&] { return worker.snapshot().status == AutoStopStatus::READY; });
            for (const auto mask : {2, 10, 8}) {
                fake->physical(static_cast<std::uint8_t>(mask));
                wait_for([&] { return fake->drained(); });
            }
            publish_present_target(worker, Clock::now() + std::chrono::seconds(5));
            if (failure == 5) {
                wait_for([&] { return worker.snapshot().status == AutoStopStatus::MASKED; });
                { std::lock_guard<std::mutex> lock(fake->mutex); fake->cleanup_fails = true; fake->activation = false; }
            }
            wait_for([&] { return worker.snapshot().status == AutoStopStatus::FAULT; });
            const auto reports = fake->reports();
            require(std::all_of(reports.begin(), reports.end(), [](int mask) { return mask == 0; }) &&
                worker.snapshot().completed == 0 && !worker.snapshot().fire_permitted,
                "任一mask或零报告ACK未知不能冒充成功，更不能发反向报告");
            if (failure < 5) require(fake->released(), "安装或零报告失败必须清理已安装屏蔽");
            else require(worker.snapshot().cleanup_unknown && !fake->released(), "清理ACK未知必须保留债务和FAULT");
            worker.stop();
        }
        {
            auto fake = std::make_shared<Fake>();
            AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; });
            require(worker.start(config), "显式请求不能借用仅屏蔽降级路径");
            fake->physical(0);
            wait_for([&] { return worker.snapshot().status == AutoStopStatus::READY; });
            for (const auto mask : {2, 10, 8}) {
                fake->physical(static_cast<std::uint8_t>(mask));
                wait_for([&] { return fake->drained(); });
            }
            const bool queued = worker.request(1);
            if (queued) wait_for([&] { return worker.snapshot().canceled == 1; });
            require(!fake->has_masks() && !fake->has_software() && worker.snapshot().completed == 0 &&
                !worker.snapshot().fire_permitted, "显式请求遇模型历史失效须拒绝，不能转MASKED");
            worker.stop();
        }
        for (int change = 0; change < 3; ++change) {
            auto fake = std::make_shared<Fake>();
            std::atomic<std::uint64_t> id{0};
            AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
                [&] { return ++id; }, [] { return true; });
            fake->after_mask = [&](std::size_t index) {
                if (index != 4) return;
                if (change == 0) { fake->physical(2); fake->physical(1); }
                if (change == 1) { std::lock_guard<std::mutex> lock(fake->mutex); fake->gap = true; }
                if (change == 2) { std::lock_guard<std::mutex> lock(fake->mutex);
                    fake->events.push_back({1, false, 1, ++fake->sequence, clock_ns()}); }
            };
            require(worker.start(config), "屏蔽安装窗口一致性回归启动");
            ready(worker, fake);
            publish_present_target(worker, Clock::now() + std::chrono::seconds(1));
            wait_for([&] { return worker.snapshot().canceled != 0 || fake->has_software(); });
            require(worker.snapshot().canceled == 1 && !fake->has_software() && fake->released(),
                "安装窗口改向或原始输入异常须在首个软件反向报告前拒绝并归还");
            worker.stop();
        }
        for (int change = 0; change < 8; ++change) {
            auto fake = std::make_shared<Fake>();
            std::atomic<std::uint64_t> id{0};
            AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
                [&] { return ++id; }, [] { return true; });
            fake->after_first_software = [&] {
                // 在第一次非零报告返回ACK前注入，确保覆盖BRAKING而非完成后的保持。
                if (change == 0) worker.publish_target({}, AutoStopBlockReason::CROSSHAIR_OUTSIDE_TARGET);
                if (change == 1) worker.publish_target(Clock::now() - std::chrono::milliseconds(1));
                if (change == 2) { worker.publish_target({}); publish_present_target(worker, Clock::now() + std::chrono::seconds(1)); }
                if (change >= 3) fake->physical(static_cast<std::uint8_t>(change == 3 ? 2 : change == 4 ? 0 :
                    change == 5 ? 5 : change == 6 ? 8 : 10));
            };
            require(worker.start(config), "制动途中锁存回归启动");
            ready(worker, fake);
            publish_present_target(worker, Clock::now() + std::chrono::seconds(1));
            wait_for([&] { return worker.snapshot().status == AutoStopStatus::ESTIMATED || worker.snapshot().canceled != 0; });
            require(worker.snapshot().canceled == 0 && worker.snapshot().status == AutoStopStatus::ESTIMATED,
                "已接管后制动途中离框、过期、改向不得取消，必须完成零报告并保持");
            require(fake->reports().front() != 0 && fake->reports().back() == 0 && !fake->released() &&
                worker.snapshot().requests == 1 && !worker.snapshot().fire_permitted,
                "只执行原有限制动并保持四键屏蔽，不重复请求或授予开火");
            { std::lock_guard<std::mutex> lock(fake->mutex); fake->activation = false; }
            wait_for([&] { return fake->released() && worker.snapshot().canceled == 1; });
            worker.stop();
        }
        {
            auto fake = std::make_shared<Fake>();
            std::atomic<std::uint64_t> id{0};
            AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
                [&] { return ++id; }, [] { return true; });
            require(worker.start(config), "清理期间真实按键事件不得丢失");
            ready(worker, fake);
            publish_present_target(worker, Clock::now() + std::chrono::seconds(1));
            wait_for([&] { return worker.snapshot().status == AutoStopStatus::ESTIMATED; });
            fake->physical(0);
            wait_for([&] { return fake->drained(); });
            { std::lock_guard<std::mutex> lock(fake->mutex);
                fake->physical_during_cleanup = 1; fake->activation = false; }
            wait_for([&] { return fake->released() && worker.snapshot().canceled == 1; });
            { std::lock_guard<std::mutex> lock(fake->mutex); fake->activation = true; }
            publish_present_target(worker, Clock::now() + std::chrono::seconds(1));
            wait_for([&] { return worker.snapshot().requests == 2 && worker.snapshot().status == AutoStopStatus::ESTIMATED; });
            worker.stop();
        }
        {
            auto fake = std::make_shared<Fake>();
            std::atomic<std::uint64_t> id{0};
            AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
                [&] { return ++id; }, [] { return true; });
            require(worker.start(config), "W持续按住时允许键完整循环启动");
            ready(worker, fake);
            for (int cycle = 1; cycle <= 3; ++cycle) {
                { std::lock_guard<std::mutex> lock(fake->mutex); fake->activation = true; }
                publish_present_target(worker, Clock::now() + std::chrono::seconds(1));
                wait_for([&] { return worker.snapshot().requests == cycle &&
                    worker.snapshot().status == AutoStopStatus::ESTIMATED; });
                worker.publish_target({});
                { std::lock_guard<std::mutex> lock(fake->mutex); fake->activation = false; }
                wait_for([&] { return fake->released() && worker.snapshot().canceled == cycle; });
                // 全循环中不发布任何W释放/重按事件；下一轮必须从受控归还继续。
                wait_for([&] { return worker.snapshot().status == AutoStopStatus::READY; });
                std::this_thread::sleep_for(std::chrono::milliseconds(40));
            }
            worker.stop();
        }
        {
            auto fake = std::make_shared<Fake>();
            std::atomic<std::uint64_t> id{0};
            AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
                [&] { return ++id; }, [] { return true; });
            require(worker.start(config), "锁存式急停回归启动");
            ready(worker, fake);
            publish_present_target(worker, Clock::now() + std::chrono::seconds(1));
            wait_for([&] { return worker.snapshot().status == AutoStopStatus::ESTIMATED; });
            worker.publish_target({}, AutoStopBlockReason::CROSSHAIR_OUTSIDE_TARGET);
            std::this_thread::sleep_for(std::chrono::milliseconds(80));
            require(!fake->released() && worker.snapshot().canceled == 0,
                "第一次制动完成后离框不能解除急停，必须保持至允许键释放");
            const auto normal_reports = fake->reports();
            require(!normal_reports.empty() && normal_reports.front() != 0 && normal_reports.back() == 0,
                "正常模型路径必须仍完成真实反向报告及末尾零报告");
            const auto reports_after_braking = normal_reports.size();
            for (const std::uint8_t directions : {0, 2, 4, 8, 3, 12, 15, 1, 2, 10, 8, 10, 2, 0, 8, 10, 2}) {
                fake->physical(directions);
                wait_for([&] { return fake->drained(); });
                { std::lock_guard<std::mutex> lock(fake->mutex);
                    require(fake->installed_masks == 15 && fake->current_software == 0,
                        "锁存后全部WASD必须屏蔽，换向或重按不能绕过急停"); }
                require(worker.snapshot().canceled == 0 && fake->reports().size() == reports_after_braking,
                    "锁存时改向不能解除或重新发送反向制动");
            }
            require(worker.snapshot().status == AutoStopStatus::ESTIMATED && worker.snapshot().requests == 1 &&
                worker.snapshot().completed == 1 && !worker.snapshot().fire_permitted && fake->reports() == normal_reports,
                "正常ESTIMATED路径持续乱按AD仍保持原零软件报告，不重启也不授予开火");
            { std::lock_guard<std::mutex> lock(fake->mutex); fake->activation = false; }
            wait_for([&] { return fake->released() && worker.snapshot().canceled == 1; });
            worker.stop();
        }
        fault_rescue_retry_contract(false);
        fault_rescue_retry_contract(true);
        for (const int rescue_key : config.release_virtual_keys) {
            auto fake = std::make_shared<Fake>();
            AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; });
            require(worker.start(config), "六键救援启动");
            ready(worker, fake);
            require(worker.request(1), "六键救援前建立债务");
            wait_for([&] { return fake->has_software(); });
            const auto reports_before_rescue = fake->reports().size();
            { std::lock_guard<std::mutex> lock(fake->mutex); fake->extra_keys[rescue_key] = true; }
            wait_for([&] { return worker.snapshot().rescue_succeeded == 1; });
            require(fake->released() && worker.snapshot().recovery_pending &&
                fake->reports().size() == reports_before_rescue, "数字行1至5及Q按住期间均只清理并等待自动核验");
            { std::lock_guard<std::mutex> lock(fake->mutex); fake->extra_keys[rescue_key] = false; }
            fake->physical(0);
            wait_for([&] { return worker.snapshot().status == AutoStopStatus::READY; });
            wait_for([&] { return !worker.snapshot().recovery_pending; });
            fake->physical(1);
            wait_for([&] { return fake->drained(); });
            require(worker.request(2), "显式模式救援后持续持许可自动重新核验并接收新请求");
            wait_for([&] { return fake->reports().size() > reports_before_rescue; });
            worker.stop();
        }
        {
            auto fake = std::make_shared<Fake>();
            AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; });
            require(worker.start(config), "监听失效救援边界启动");
            ready(worker, fake);
            { std::lock_guard<std::mutex> lock(fake->mutex); fake->healthy = false; fake->extra_keys['Q'] = true; }
            wait_for([&] { return worker.snapshot().block_reason == AutoStopBlockReason::INPUT_UNAVAILABLE; });
            require(worker.snapshot().rescue_attempts == 0, "失联快照中的缓存按键不产生救援事实");
            worker.stop();
        }
        {
            auto fake = std::make_shared<Fake>();
            std::atomic<bool> focused{true};
            std::atomic<std::uint64_t> id{0};
            AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
                [&] { return ++id; }, [&] { return focused.load(); });
            require(worker.start(config), "焦点恢复持续许可自动核验回归启动");
            ready(worker, fake);
            publish_present_target(worker, Clock::now() + std::chrono::seconds(2));
            wait_for([&] { return fake->has_software(); });
            focused.store(false);
            wait_for([&] { return fake->released() && worker.snapshot().canceled == 1; });
            fake->physical(0);
            wait_for([&] { return worker.snapshot().status == AutoStopStatus::READY; });
            focused.store(true);
            wait_for([&] { return !worker.snapshot().recovery_pending; });
            fake->physical(1);
            wait_for([&] { return fake->drained(); });
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            require(worker.snapshot().requests == 1, "焦点恢复不得复用旧目标再次接管键盘");
            publish_present_target(worker, Clock::now() + std::chrono::seconds(2));
            wait_for([&] { return worker.snapshot().requests == 2; });
            worker.stop();
        }
        {
            auto fake = std::make_shared<Fake>();
            std::atomic<std::uint64_t> id{0};
            AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [] { return true; },
                [&] { return ++id; }, [] { return true; });
            require(worker.start(config), "独立目标急停应启动");
            ready(worker, fake);
            require(worker.snapshot().requests == 0, "只有允许键没有目标不得请求急停");
            publish_present_target(worker, Clock::now() + std::chrono::seconds(1));
            wait_for([&] { return fake->has_software(); });
            require(worker.snapshot().requests == 1, "目标和允许键应独立触发急停，不依赖Trigger");
            worker.publish_target({});
            wait_for([&] { return worker.snapshot().status == AutoStopStatus::ESTIMATED; });
            require(!fake->released() && worker.snapshot().canceled == 0, "跟踪人物仍存在，仅准星准入撤销不取消已触发制动");
            { std::lock_guard<std::mutex> lock(fake->mutex); fake->activation = false; }
            wait_for([&] { return fake->released(); });
            require(!worker.snapshot().fire_permitted, "独立急停不得授予开火资格");
            worker.stop();
        }
        mixed_request_owner_contracts();
        for (int reason = 0; reason < 6; ++reason) {
            auto fake = std::make_shared<Fake>();
            std::atomic<std::uint64_t> id{0};
            std::atomic<bool> focused{true}, permitted{true};
            AutoStopWorker worker(fake, std::make_shared<AutoStopOutputArbiter>(), [&] { return permitted.load(); },
                [&] { return ++id; }, [&] { return focused.load(); });
            require(worker.start(config), "取消矩阵启动");
            ready(worker, fake);
            publish_present_target(worker, Clock::now() + std::chrono::seconds(1));
            wait_for([&] { return fake->has_software(); });
            if (reason == 0) worker.publish_target({});
            if (reason == 1) worker.publish_target(Clock::now() + std::chrono::milliseconds(10));
            if (reason == 2) focused.store(false);
            if (reason == 3) { std::lock_guard<std::mutex> lock(fake->mutex); fake->activation = false; }
            if (reason == 4) permitted.store(false);
            if (reason == 5) { worker.publish_target({}); publish_present_target(worker, Clock::now() + std::chrono::seconds(1)); }
            if (reason == 0 || reason == 1 || reason == 5) {
                wait_for([&] { return worker.snapshot().status == AutoStopStatus::ESTIMATED; });
                require(!fake->released() && worker.snapshot().canceled == 0,
                    "跟踪仍新鲜时准星准入变化不取消原请求");
                { std::lock_guard<std::mutex> lock(fake->mutex); fake->activation = false; }
            }
            wait_for([&] { return fake->released() && worker.snapshot().canceled != 0; });
            require(!worker.snapshot().fire_permitted, "目标/旧帧/失焦/松键/安全撤销均不能授予开火");
            worker.stop();
        }
        for (int ending = 0; ending < 11; ++ending) {
            auto fake = std::make_shared<Fake>();
            std::atomic<std::uint64_t> id{0};
            std::atomic<bool> focused{true};
            auto arbiter = std::make_shared<AutoStopOutputArbiter>();
            AutoStopWorker worker(fake, arbiter, [] { return true; },
                [&] { return ++id; }, [&] { return focused.load(); });
            require(worker.start(config), "持续目标保持测试启动");
            ready(worker, fake);
            publish_present_target(worker, Clock::now() + std::chrono::seconds(1));
            wait_for([&] { return fake->has_software(); });
            worker.cancel(99);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            require(worker.snapshot().canceled == 0, "其他owner的id不得取消独立请求");
            const auto until = Clock::now() + std::chrono::milliseconds(650);
            while (Clock::now() < until) {
                publish_present_target(worker, Clock::now() + std::chrono::milliseconds(50));
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            require(!fake->released() && !fake->has_cleanup() && worker.snapshot().requests == 1 &&
                worker.snapshot().canceled == 0 && worker.snapshot().status == AutoStopStatus::ESTIMATED,
                "持续按住且目标新鲜时超过500ms必须保持屏蔽，不重复制动或提前恢复移动");
            require(fake->reports().back() == 0 && !worker.snapshot().fire_permitted,
                "保持阶段反向软件键必须已释放且不得授予开火");
            require(arbiter->try_enter_aim().owns_lock(), "保持阶段不得继续占住Aim发送机会");
            const auto reports_while_holding = fake->reports().size();
            // 0停止观测刷新；其余覆盖越过初始500ms后的全部主要撤销入口。
            if (ending == 1) worker.publish_target({});
            if (ending == 2) focused.store(false);
            if (ending == 3) { std::lock_guard<std::mutex> lock(fake->mutex); fake->activation = false; }
            if (ending == 4) { std::lock_guard<std::mutex> lock(fake->mutex); fake->end = true; }
            if (ending == 5) { std::lock_guard<std::mutex> lock(fake->mutex); fake->healthy = false; }
            if (ending == 6) { std::lock_guard<std::mutex> lock(fake->mutex); fake->extra_keys['Q'] = true; }
            if (ending == 7) fake->physical(2);
            if (ending == 8) worker.set_paused(true);
            if (ending == 9) { std::lock_guard<std::mutex> lock(fake->mutex); fake->gap = true; }
            if (ending == 10) arbiter->latch_output_fault();
            if (ending == 1 || ending == 7) {
                worker.publish_tracking_target(Clock::now() + std::chrono::milliseconds(200));
                std::this_thread::sleep_for(std::chrono::milliseconds(80));
                require(!fake->released() && worker.snapshot().canceled == 0,
                    "跟踪人物仍新鲜时准星准入到期、离框及改向不归还方向键");
                { std::lock_guard<std::mutex> lock(fake->mutex); fake->activation = false; }
            }
            wait_for([&] {
                // 非目标撤销仍提供新鲜目标，不能让50ms到期掩盖撤销入口失效。
                if (ending >= 2) publish_present_target(worker, Clock::now() + std::chrono::milliseconds(50));
                const auto state = worker.snapshot();
                // fault可能在本轮早期检查后到达；普通撤销先归还，下轮才发布共享FAULT。
                return fake->released() && state.canceled == 1 &&
                    (ending != 10 || state.status == AutoStopStatus::FAULT);
            });
            require(worker.snapshot().requests == 1 && fake->reports().size() == reports_while_holding,
                "目标到期清理不得重发反向制动或分配第二个请求");
            if (ending == 10) require(worker.snapshot().status == AutoStopStatus::FAULT,
                "共享输出故障必须归还键盘并保留FAULT");
            worker.stop();
        }
        {
            AutoStopOutputArbiter arbiter;
            auto owner = arbiter.try_enter_aim();
            OutputArbiterRejection reason{};
            bool entered = false;
            std::thread contender([&] { entered = arbiter.try_enter_aim(OutputArbiterSource::TRIGGER, &reason).owns_lock(); });
            contender.join();
            require(!entered && reason == OutputArbiterRejection::LOCK_BUSY, "跨线程争用必须标明锁竞争");
            owner.unlock();
            require(arbiter.aim_skips() == 0 && arbiter.snapshot().sources[1].lock_busy == 1,
                "Trigger拒绝不得污染Aim计数");
            require(arbiter.try_enter_aim(OutputArbiterSource::RECOIL, &reason).owns_lock() && reason == OutputArbiterRejection::NONE,
                "Recoil成功取得门应独立计数");
            arbiter.latch_output_fault();
            require(!arbiter.try_enter_aim(OutputArbiterSource::RECOIL, &reason).owns_lock() && reason == OutputArbiterRejection::OUTPUT_FAULT,
                "故障锁存必须保持拒绝并标明原因");
            const auto stats = arbiter.snapshot();
            require(stats.sources[0].acquired == 1 && stats.sources[2].acquired == 1 && stats.sources[2].output_fault == 1,
                "成功与故障按来源保存");
            require(arbiter.try_enter_cleanup().owns_lock(), "统计改造不能阻断故障后的清理");
        }
        {
            auto fake = std::make_shared<Fake>(); auto arbiter = std::make_shared<AutoStopOutputArbiter>();
            AutoStopWorker worker(fake, arbiter, [] { return true; });
            AutoStopConfig timed{true, 5};
            timed.counter_hold_ms = 40; timed.shot_after_release_ms = 18;
            require(worker.start(timed, 100), "worker启动失败");
            ready(worker, fake);
            require(!fake->has_software() && !fake->has_masks(), "无请求不得发包");
            auto aim = arbiter->try_enter_aim();
            require(aim.owns_lock(), "空闲Aim门不可用");
            const auto requested_at = Clock::now();
            require(worker.request(1), "请求未接收");
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            require(!fake->has_software(), "在途Aim期间不得进入设备");
            aim.unlock();
            wait_for([&] { return fake->has_software(); });
            bool braking_move = false, settling_move = false;
            const auto acquire_until = Clock::now() + std::chrono::milliseconds(200);
            while (Clock::now() < acquire_until && (!braking_move || !settling_move)) {
                auto opportunity = arbiter->try_enter_aim();
                if (opportunity.owns_lock()) {
                    const auto reports = fake->reports();
                    const auto state = worker.snapshot();
                    if (reports.size() == 2 && reports.back() != 0) {
                        braking_move = fake->move({1, 0}).succeeded;
                    } else if (reports.size() >= 3 && reports.back() == 0 && state.status != AutoStopStatus::ESTIMATED) {
                        settling_move = fake->move({1, 0}).succeeded;
                    }
                    opportunity.unlock();
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            require(braking_move && settling_move, "反向持有与释放后等待都必须允许Aim实际发送");
            require(fake->max_backend_calls == 1, "Aim与键盘后端事务必须串行");
            wait_for([&] { return worker.snapshot().status == AutoStopStatus::ESTIMATED; });
            worker.cancel(999);
            require(worker.estimated_completion_id() == 0, "显式请求完成不能冒充独立锁存估计资格");
            fake->physical(1);
            wait_for([&] { return fake->drained(); });
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            require(worker.snapshot().status == AutoStopStatus::ESTIMATED && !fake->has_cleanup(), "同键报告不应提前归还物理屏蔽");
            require(arbiter->try_enter_aim().owns_lock(), "估算阶段应归还Aim发送机会");
            require(!worker.snapshot().fire_permitted && !worker.request(1), "不能开火或续旧请求");
            // 不投递任何帧或取消消息，租期本身必须推动归还。
            wait_for([&] { return fake->has_cleanup(); });
            require(fake->cleaned_at() - requested_at >= std::chrono::milliseconds(500), "租期结束前不得无故提前归还");
            worker.stop();
            require(fake->closes == 0 && fake->reports().back() == 0 && fake->released(), "共享owner不能关闭且反向键必须释放");
            require(worker.snapshot().arbiter_wait_samples > 0 && fake->moves >= 2, "短事务等待与实际Aim发送证据缺失");
        }
        {
            auto fake = std::make_shared<Fake>(); auto arbiter = std::make_shared<AutoStopOutputArbiter>();
            AutoStopWorker worker(fake, arbiter, [] { return true; });
            require(worker.start(config), "worker启动失败"); ready(worker, fake);
            require(worker.request(10), "取消测试请求失败"); wait_for([&] { return fake->has_software(); });
            { std::lock_guard<std::mutex> lock(fake->mutex); fake->cleanup_fails = true; }
            worker.set_paused(true);
            wait_for([&] { return worker.snapshot().status == AutoStopStatus::FAULT; });
            require(worker.snapshot().cleanup_unknown && !worker.request(11), "清理未知必须锁存FAULT");
            require(!arbiter->try_enter_aim().owns_lock(), "清理未知不能放行Aim");
            { std::lock_guard<std::mutex> lock(fake->mutex); fake->cleanup_fails = false; }
            worker.stop();
            require(!worker.snapshot().cleanup_unknown && worker.snapshot().status == AutoStopStatus::FAULT &&
                !arbiter->try_enter_aim().owns_lock(), "成功补清理需保留旧会话故障锁存");
        }
        {
            auto fake = std::make_shared<Fake>();
            { std::lock_guard<std::mutex> lock(fake->mutex); fake->current_software = 4; fake->installed_masks = 1; fake->cleanup_fails = true; }
            auto first_arbiter = std::make_shared<AutoStopOutputArbiter>();
            AutoStopWorker first(fake, first_arbiter, [] { return true; });
            require(!first.start(config) && first.snapshot().cleanup_unknown &&
                !first_arbiter->try_enter_aim().owns_lock(), "新worker必须拒绝未确认历史债务");
            auto next_arbiter = std::make_shared<AutoStopOutputArbiter>();
            AutoStopWorker next(fake, next_arbiter, [] { return true; });
            require(!next.start(config) && !next_arbiter->try_enter_aim().owns_lock(), "换worker和arbiter不能绕过同owner债务");
            { std::lock_guard<std::mutex> lock(fake->mutex); fake->cleanup_fails = false; }
            auto recovered_arbiter = std::make_shared<AutoStopOutputArbiter>();
            AutoStopWorker recovered(fake, recovered_arbiter, [] { return true; });
            require(recovered.start(config) && fake->released(), "新会话必须先确认历史债务已清理");
            recovered.stop();
        }
        {
            auto fake = std::make_shared<Fake>(); auto arbiter = std::make_shared<AutoStopOutputArbiter>();
            AutoStopWorker worker(fake, arbiter, [] { return true; });
            require(worker.start(config), "worker启动失败"); ready(worker, fake);
            require(worker.request(20), "缺口测试请求失败"); wait_for([&] { return fake->has_software(); });
            { std::lock_guard<std::mutex> lock(fake->mutex); fake->gap = true; }
            wait_for([&] { return fake->has_cleanup(); }); worker.stop();
        }
        {
            auto fake = std::make_shared<Fake>(); auto arbiter = std::make_shared<AutoStopOutputArbiter>();
            AutoStopWorker worker(fake, arbiter, [] { return true; });
            require(worker.start({false, 0}), "关闭配置应允许初始化"); worker.stop();
            require(fake->subscriptions == 0 && fake->cleanup_checks == 0 && !fake->has_software() && !fake->has_cleanup(), "关闭时不应订阅或输出");
        }
        for (int reason = 0; reason < 3; ++reason) {
            auto fake = std::make_shared<Fake>(); auto arbiter = std::make_shared<AutoStopOutputArbiter>();
            std::atomic<bool> permission{true};
            AutoStopWorker worker(fake, arbiter, [&] { return permission.load(); });
            require(worker.start(config), "安全取消启动失败"); ready(worker, fake);
            require(worker.request(30 + reason), "安全取消请求失败"); wait_for([&] { return fake->has_software(); });
            if (reason == 0) { std::lock_guard<std::mutex> lock(fake->mutex); fake->end = true; }
            else if (reason == 1) permission.store(false);
            else fake->physical(8);
            wait_for([&] { return fake->has_cleanup(); });
            require(fake->released(), "End/许可/改向必须清理"); worker.stop();
        }
        for (int failure_kind = 0; failure_kind < 2; ++failure_kind) {
            auto fake = std::make_shared<Fake>(); auto arbiter = std::make_shared<AutoStopOutputArbiter>();
            if (failure_kind == 0) fake->software_fail_at = 1; else fake->mask_fail_at = 2;
            AutoStopWorker worker(fake, arbiter, [] { return true; });
            require(worker.start(config), "未知ACK测试启动失败"); ready(worker, fake);
            if (failure_kind == 1) {
                fake->physical(3); wait_for([&] { return fake->drained(); });
            }
            require(worker.request(40 + failure_kind), "未知ACK测试请求失败");
            wait_for([&] { return worker.snapshot().status == AutoStopStatus::FAULT; });
            require(fake->has_cleanup() && fake->released() && !worker.snapshot().cleanup_unknown, "未知/部分ACK需清理全部责任");
            require(!worker.request(99), "FAULT不得接新请求"); worker.stop();
        }
        {
            auto fake = std::make_shared<Fake>(); auto arbiter = std::make_shared<AutoStopOutputArbiter>();
            AutoStopWorker worker(fake, arbiter, [] { return true; });
            require(worker.start(config), "起始持键测试启动失败");
            fake->physical(1); wait_for([&] { return fake->drained(); });
            require(!worker.request(50) && !fake->has_software() && !fake->has_masks(), "起始已持键不能伪造历史");
            worker.stop();
        }
        {
            auto fake = std::make_shared<Fake>(); auto arbiter = std::make_shared<AutoStopOutputArbiter>();
            AutoStopWorker worker(fake, arbiter, [] { return true; });
            require(worker.start({true, 0}), "未绑定测试启动失败"); fake->physical(0);
            wait_for([&] { return fake->drained(); });
            require(worker.snapshot().status == AutoStopStatus::UNBOUND && !worker.request(51), "未绑定不得假待命"); worker.stop();
        }
        {
            auto fake = std::make_shared<Fake>(); auto arbiter = std::make_shared<AutoStopOutputArbiter>();
            AutoStopWorker worker(fake, arbiter, [] { return true; });
            require(worker.start(config), "双轴测试启动失败"); ready(worker, fake);
            fake->physical(3); wait_for([&] { return fake->drained(); });
            // 为第二轴提供明确的短持键历史，不把最终双键集合当同时按下。
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            require(worker.request(60), "双轴请求失败");
            wait_for([&] { return worker.snapshot().status == AutoStopStatus::ESTIMATED; });
            const auto reports = fake->reports();
            require(reports.size() >= 3 && reports.front() == 12 && reports.back() == 0 &&
                std::find(reports.begin(), reports.end(), 4) != reports.end(), "双轴必须按各自deadline更新报告");
            fake->physical(0);
            wait_for([&] { return fake->has_cleanup(); });
            wait_for([&] { return worker.snapshot().status == AutoStopStatus::READY; });
            require(fake->released(), "双轴mask必须全清理");
            fake->physical(1); wait_for([&] { return fake->drained(); });
            require(worker.request(61), "清理后的合法释放不能被丢弃"); worker.cancel(); worker.stop();
        }
        std::cout << "自动急停worker专项通过\n";
        return 0;
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
