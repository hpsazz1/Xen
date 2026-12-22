#include "app/input_router.h"
#include "app/report_lifecycle_internal.h"
#include "app/workspace_actions_internal.h"
#include "data_collection/lifecycle_internal.h"
#include "detector/model_file_snapshot_internal.h"
#include "runtime/startup_internal.h"
#include "model_workspace/actions_internal.h"
#include "model_workspace/loaded_model_schema.h"
#include "log/log.h"
#include <nlohmann/json.hpp>
#include <opencv2/imgcodecs.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <mutex>
#include <thread>

namespace {
using namespace std::chrono_literals;
int failures = 0;
void expect(bool value, const char* message) {
    if (!value) { ++failures; std::cerr << "失败：" << message << std::endl; }
}
template<class Predicate> bool await(Predicate&& predicate) {
    const auto end = std::chrono::steady_clock::now() + 5s;
    while (!predicate() && std::chrono::steady_clock::now() < end)
        std::this_thread::sleep_for(1ms);
    return predicate();
}
class Gate {
public:
    void enter() {
        std::unique_lock lock(mutex_);
        entered_ = true;
        changed_.notify_all();
        if (!changed_.wait_for(lock, 30s, [&] { return released_; })) {
            std::cerr << "屏障超时，不能作为通过证据" << std::endl;
            std::_Exit(2);
        }
    }
    bool wait_entered() {
        std::unique_lock lock(mutex_);
        return changed_.wait_for(lock, 5s, [&] { return entered_; });
    }
    void release() { std::lock_guard lock(mutex_); released_ = true; changed_.notify_all(); }
private:
    std::mutex mutex_;
    std::condition_variable changed_;
    bool entered_ = false, released_ = false;
};
class NoOutputMouse final : public IMouseController {
public:
    bool open() noexcept override { return true; }
    MouseMoveReceipt move(const MouseMoveCommand&) noexcept override { ++moves; return {}; }
    bool poll_input(InputSnapshot& input) noexcept override { input = {}; return false; }
    void close() noexcept override {}
    MouseStatus status() const noexcept override { return MouseStatus::DISABLED; }
    std::string last_error() const override { return {}; }
    std::atomic<unsigned> moves{0};
};
class HeldCapture final : public ICapture {
public:
    explicit HeldCapture(Gate& gate) : gate_(gate) {}
    bool open() noexcept override { status_ = CaptureStatus::READY; return true; }
    CaptureStatus grab(CapturedFrame&) noexcept override {
        gate_.enter();
        std::this_thread::sleep_for(1ms);
        return CaptureStatus::NO_FRAME;
    }
    void close() noexcept override { status_ = CaptureStatus::CLOSED; }
    CaptureStatus status() const noexcept override { return status_; }
    std::string last_error() const override { return {}; }
private:
    Gate& gate_;
    std::atomic<CaptureStatus> status_{CaptureStatus::CLOSED};
};
struct Fixture {
    bool enforce_unique_join = true;
    Gate capture, writer;
    std::atomic<unsigned> stop_requests{0}, joins{0}, writes{0};
    std::filesystem::path root = std::filesystem::temp_directory_path() /
        ("xen-collection-lifecycle-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    AppConfig config;
    std::shared_ptr<NoOutputMouse> mouse = std::make_shared<NoOutputMouse>();
    std::shared_ptr<data_collection::Collector> collector;
    std::unique_ptr<Runtime> runtime;
    std::unique_ptr<model_workspace::Workspace> workspace;
    model_workspace::Settings settings;
    std::string message;

    explicit Fixture(const char* model) {
        std::filesystem::create_directory(root);
        config.detector.model_path = model;
        config.detector.backend = BackendType::CPU;
        config.capture.backend = CaptureBackend::UDP_MJPEG;
        config.capture.udp_url = "udp://127.0.0.1:19876";
        config.mouse.allow_send_input = false;
        data_collection::detail::LifecycleAdapter adapter;
        adapter.before_write = [&] { ++writes; writer.enter(); };
        adapter.stop_requested = [&] { ++stop_requests; };
        adapter.before_join = [&] {
            if (++joins > 1 && enforce_unique_join) {
                // 旧实现在真实交错中到达第二个 join；不要实际执行未定义行为。
                std::cerr << "失败：同一写入线程出现第二个回收者" << std::endl;
                std::_Exit(1);
            }
        };
        collector = data_collection::detail::make_collector_with_lifecycle_adapter(std::move(adapter));
        runtime::detail::StartupAdapter startup;
        startup.create_capture = [&](const CaptureConfig&) { return std::make_unique<HeldCapture>(capture); };
        runtime = runtime::detail::make_runtime_with_startup_adapter(std::move(startup));
        if (!runtime->set_data_collector(collector) || !runtime->start(config, mouse))
            throw std::runtime_error("禁输出真实Runtime启动失败：" + runtime->snapshot().last_error);
        if (!capture.wait_entered()) throw std::runtime_error("真实capture线程未进入屏障");
        workspace = std::make_unique<model_workspace::Workspace>(collector);
        std::string error;
        if (!workspace->initialize(root, settings, error)) throw std::runtime_error(error);
        data_collection::Config collection;
        collection.root_directory = root / "raw";
        collection.model_path = model;
        collection.class_names = {"person"};
        if (!collector->start(collection, error)) throw std::runtime_error(error);
        stop_requests = 0;
    }
    ~Fixture() {
        writer.release(); capture.release();
        if (runtime) runtime->stop();
    }
    void queue(bool fail_write) {
        if (fail_write)
            std::filesystem::create_directory(collector->snapshot().session_directory / "samples/1.pending");
        CapturedFrame frame;
        frame.width = frame.height = 32;
        frame.bgr = cv::Mat(32, 32, CV_8UC3, cv::Scalar(10, 20, 30));
        collector->request_sample();
        if (!await([&] {
                collector->offer(frame, {}, DetectionStatus::SUCCESS, 1);
                return !collector->snapshot().manual_pending;
            }) || !writer.wait_entered()) throw std::runtime_error("真实写入线程未进入屏障");
    }
    bool action(model_workspace::Action action) {
        return app::detail::route_workspace_action(*workspace, action, settings,
            *runtime, runtime->snapshot(), config.detector, [](DetectorConfig&) { return true; }, message);
    }
    void input_frame() {
        KeyboardPollResult release;
        release.input_healthy = true;
        release.events = {{KeyboardEventType::AIM_HOLD_CHANGED, false}, {KeyboardEventType::EMERGENCY_STOP, true}};
        expect(app::detail::route_input_health(*runtime, release), "下一帧继续路由输入健康");
        const auto result = app::detail::route_keyboard_events(*runtime, release, false);
        const auto snapshot = runtime->snapshot();
        expect(result.emergency_pressed && !snapshot.aim_hold_active && snapshot.emergency_stopped,
               "写盘屏障未释放时，真实输入路由已消费保持键释放与End");
    }
};
class FrameCapture final : public ICapture {
public:
    explicit FrameCapture(std::atomic<unsigned>& requested) : requested_(requested) {}
    bool open() noexcept override { return true; }
    CaptureStatus grab(CapturedFrame& frame) noexcept override {
        const auto sequence = requested_.exchange(0);
        if (!sequence) { std::this_thread::sleep_for(1ms); return CaptureStatus::NO_FRAME; }
        frame = {};
        frame.width = frame.height = frame.source_width = frame.source_height = 32;
        frame.encoded_width = frame.encoded_height = 32;
        frame.bgr = cv::Mat(32, 32, CV_8UC3, cv::Scalar(10, 20, 30));
        frame.bgr.setTo(cv::Scalar(10 * sequence, 20, 30));
        frame.timing.sequence = sequence;
        frame.timing.captured_at = std::chrono::steady_clock::now();
        return CaptureStatus::FRAME;
    }
    void close() noexcept override {}
    CaptureStatus status() const noexcept override { return CaptureStatus::READY; }
    std::string last_error() const override { return {}; }
private:
    std::atomic<unsigned>& requested_;
};
// 无可解析 names 的旧模型仍走原有人工核对路径。
std::vector<std::string> collection_classes(const RuntimeSnapshot& snapshot) {
    return model_workspace::parse_model_class_names(snapshot.active_model_class_names)
        .value_or(std::vector<std::string>{"person"});
}

void collection_frame_identity(const char* model, const char* reload_model) {
    const auto root = std::filesystem::temp_directory_path() /
        ("xen-collection-frame-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directory(root);
    auto collector = std::make_shared<data_collection::Collector>();
    auto mouse = std::make_shared<NoOutputMouse>();
    std::atomic<unsigned> requested{0}, offered{0};
    std::atomic<std::uint64_t> old_generation{0}, new_generation{0};
    std::atomic<DetectionStatus> old_status{DetectionStatus::NOT_RUN}, new_status{DetectionStatus::NOT_RUN};
    Gate old_frame;
    runtime::detail::StartupAdapter adapter;
    adapter.create_capture = [&](const CaptureConfig&) { return std::make_unique<FrameCapture>(requested); };
    adapter.before_collection_offer = [&](std::uint64_t generation, DetectionStatus status) {
        if (offered.fetch_add(1) == 0) { old_generation = generation; old_status = status; old_frame.enter(); }
        else { new_generation = generation; new_status = status; }
    };
    auto runtime = runtime::detail::make_runtime_with_startup_adapter(std::move(adapter));
    struct Cleanup {
        Gate& frame; Runtime& runtime;
        ~Cleanup() { frame.release(); runtime.stop(); }
    } cleanup{old_frame, *runtime};
    AppConfig config;
    config.detector.model_path = model; config.detector.backend = BackendType::CPU;
    config.capture.backend = CaptureBackend::UDP_MJPEG; config.capture.udp_url = "udp://127.0.0.1:19876";
    config.mouse.allow_send_input = false;
    if (!runtime->set_data_collector(collector) || !runtime->start(config, mouse))
        throw std::runtime_error("真实帧Runtime启动失败：" + runtime->snapshot().last_error);
    const auto first = runtime->snapshot();
    requested = 1;
    if (!old_frame.wait_entered()) throw std::runtime_error("真实CPU detect未完成并进入旧帧屏障");
    expect(old_status == DetectionStatus::SUCCESS && old_generation == first.detector_generation,
        "旧帧必须经过真实CPU Detector成功推理并缓存旧代次");
    config.detector.model_path = reload_model;
    expect(runtime->reload_detector(config.detector), "旧帧在offer前等待时允许真实模型重载");
    if (!await([&] { return runtime->snapshot().detector_reload_state == DetectorReloadState::SUCCEEDED; }))
        throw std::runtime_error("真实模型重载未完成");
    const auto current = runtime->snapshot();
    expect(current.detector_generation > first.detector_generation, "重载提交必须产生新模型代次");
    data_collection::Config collection;
    collection.root_directory = root; collection.model_path = current.active_model_path;
    collection.class_names = collection_classes(current);
    std::string error;
    if (!await([&] { return runtime->start_data_collection(collection, current, error); }))
        throw std::runtime_error("重载后真实Runtime采集准入失败：" + error);
    collector->request_sample();
    old_frame.release();
    if (!await([&] { return runtime->snapshot().processed_frames >= 1; }))
        throw std::runtime_error("旧帧没有完成真实offer路径");
    expect(await([&] { return collector->snapshot().queued == 0; }), "旧帧采集写入应已收敛");
    const auto old_result = collector->snapshot();
    expect(old_result.dropped == 0, "旧帧不能因try_lock争用而绕过本次代次验证");
    expect(old_result.saved == 0 && old_result.manual_pending && !old_result.paused,
        "新会话必须拒绝旧帧且保留人工请求，不能让首帧绑定旧模型");
    requested = 2;
    if (!await([&] { return runtime->snapshot().processed_frames >= 2; }))
        throw std::runtime_error("正确模型的新帧没有完成推理与offer");
    expect(await([&] { return collector->snapshot().queued == 0; }), "正确新帧写入应已收敛");
    const auto result = collector->snapshot();
    expect(new_status == DetectionStatus::SUCCESS && new_generation == current.detector_generation,
        "第二帧必须经过重载后的真实Detector成功推理");
    expect(result.dropped == 0 && result.saved == 1 && result.active && !result.paused && !result.manual_pending,
        "正确代次的新帧必须正常保存，不能被旧帧首绑定误暂停");
    std::ifstream manifest_stream(result.session_directory / "session.json");
    const auto manifest = nlohmann::json::parse(manifest_stream);
    std::ifstream record_stream(result.session_directory / "samples/1.json");
    const auto record = nlohmann::json::parse(record_stream);
    expect(record.at("detector_generation") == current.detector_generation && record.at("sequence") == 2,
        "实际保存记录应只来自正确的新帧和模型代次");
    expect(record.at("session_id") == manifest.at("session_id") &&
        manifest.at("model_path") == std::filesystem::absolute(current.active_model_path).generic_string(),
        "保存记录归属当前模型的采集会话");
    expect(manifest.at("runtime_generation") == current.runtime_generation &&
        manifest.at("detector_generation") == current.detector_generation &&
        record.at("runtime_generation") == current.runtime_generation,
        "会话与样本保存同一Runtime和模型代次");
    const auto image = cv::imread((result.session_directory / "images/1.png").string());
    expect(!image.empty() && image.at<cv::Vec3b>(0, 0) == cv::Vec3b(20, 20, 30),
        "实际保存PNG来自第二帧，不能只替换旧帧记录身份");
    expect(mouse->moves == 0, "完整真实Detector与Runtime链保持零设备输出");
    std::cout << "collection_frame old_generation=" << old_generation << " new_generation=" << new_generation
              << " old_saved=" << old_result.saved << " saved=" << result.saved << " paused=" << result.paused
              << " record_generation=" << record.at("detector_generation") << '\n';
}
void model_snapshot_contract(const std::filesystem::path& root) {
    const auto path = root / L"模型-\U0001F680.bin";
    { std::ofstream output(path, std::ios::binary); output << "abc"; }
    {
        detector::detail::ModelFileSnapshot snapshot(path);
        expect(snapshot.size() == 3 && std::memcmp(snapshot.data(), "abc", 3) == 0 &&
                   snapshot.sha256() == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
               "Unicode文件字节与独立已知SHA-256向量一致");
        HANDLE writer = CreateFileW(path.c_str(), GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        expect(writer == INVALID_HANDLE_VALUE && GetLastError() == ERROR_SHARING_VIOLATION,
               "加载字节快照存活期间拒绝写入共享");
        if (writer != INVALID_HANDLE_VALUE) CloseHandle(writer);
        expect(!MoveFileExW(path.c_str(), (root / L"renamed.bin").c_str(), 0),
               "加载快照存活期间拒绝替换文件名");
    }
    { std::ofstream output(path, std::ios::binary | std::ios::trunc); output << "def";
      output.close(); expect(output.good(), "快照析构释放句柄后允许原路径写入"); }
    { std::ofstream output(path, std::ios::binary | std::ios::trunc); }
    bool rejected = false;
    try { detector::detail::ModelFileSnapshot empty(path); } catch (const std::exception&) { rejected = true; }
    expect(rejected, "空模型拒绝加载");
    { std::ofstream output(path, std::ios::binary); output << "abc"; output.close();
      expect(output.good(), "构造失败也释放文件句柄以便恢复"); }
    expect(detector::detail::ModelFileSnapshot(path).size() == 3, "空文件失败后同路径恢复");
}

void collection_model_identity(const char* source_model) {
    const auto root = std::filesystem::temp_directory_path() /
        ("xen-collection-model-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directory(root);
    model_snapshot_contract(root);
    const auto model = root / "model.onnx";
    std::filesystem::copy_file(source_model, model);
    auto collector = std::make_shared<data_collection::Collector>();
    auto mouse = std::make_shared<NoOutputMouse>();
    std::atomic<unsigned> requested{0};
    runtime::detail::StartupAdapter adapter;
    adapter.create_capture = [&](const CaptureConfig&) { return std::make_unique<FrameCapture>(requested); };
    auto runtime = runtime::detail::make_runtime_with_startup_adapter(std::move(adapter));
    struct Cleanup { Runtime& runtime; ~Cleanup() { runtime.stop(); } } cleanup{*runtime};
    AppConfig config;
    config.detector.model_path = model.string(); config.detector.backend = BackendType::CPU;
    config.capture.backend = CaptureBackend::UDP_MJPEG; config.capture.udp_url = "udp://127.0.0.1:19876";
    config.mouse.allow_send_input = false;
    if (!runtime->set_data_collector(collector) || !runtime->start(config, mouse))
        throw std::runtime_error("模型身份CPU Runtime启动失败：" + runtime->snapshot().last_error);
    const auto loaded_a = runtime->snapshot();
    data_collection::Config collection;
    collection.root_directory = root / "raw"; collection.model_path = model.string();
    collection.class_names = collection_classes(loaded_a);
    std::string error;
    if (!runtime->start_data_collection(collection, loaded_a, error)) throw std::runtime_error(error);
    collector->request_sample(); requested = 1;
    if (!await([&] { return collector->snapshot().saved == 1; }))
        throw std::runtime_error("原始模型未完成真实CPU推理与PNG保存");
    nlohmann::json manifest_a;
    { std::ifstream input(collector->snapshot().session_directory / "session.json"); input >> manifest_a; }
    collector->stop();
    // ONNX ModelProto producer_name重复字段合法，后值生效；保持图结构和权重不变。
    { std::ofstream output(model, std::ios::binary | std::ios::app);
      output.write("\x12\x01" "B", 3); output.close();
      if (!output) throw std::runtime_error("模型B改写失败"); }
    Detector check_b(config.detector);
    if (!check_b.load()) throw std::runtime_error("改写后的B必须仍是可加载的真实ONNX");
    (void)check_b.detect(cv::Mat(32, 32, CV_8UC3, cv::Scalar(10, 20, 30)));
    expect(check_b.profile().status == DetectionStatus::SUCCESS, "B模型CPU推理控制必须成功");
    // 独立Collector只取得当前文件B的真实摘要，随后经App与Workspace生产入口发起采集。
    data_collection::Collector inspect;
    auto inspection = collection; inspection.root_directory = root / "identity-control";
    if (!inspect.start(inspection, error)) throw std::runtime_error(error);
    nlohmann::json manifest_b;
    { std::ifstream input(inspect.snapshot().session_directory / "session.json"); input >> manifest_b; }
    inspect.stop();
    expect(check_b.model_sha256() == manifest_b.at("model_sha256").get<std::string>(), "Detector摘要与真实文件B摘要一致");
    const auto retained_hash = check_b.model_sha256();
    HANDLE held_writer = CreateFileW(model.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_EXISTING, 0, nullptr);
    expect(held_writer != INVALID_HANDLE_VALUE, "加载失败控制必须先实际占用写共享");
    if (held_writer != INVALID_HANDLE_VALUE) {
        expect(!check_b.load() && check_b.loaded() && check_b.model_sha256() == retained_hash,
               "共享冲突加载失败保留原可用模型及其字节身份");
        CloseHandle(held_writer);
        expect(check_b.load() && check_b.model_sha256() == retained_hash,
               "共享冲突释放后允许健康重载");
    }
    expect(manifest_a.at("model_sha256") != manifest_b.at("model_sha256"), "A/B文件摘要必须实际不同");
    model_workspace::Workspace workspace(collector);
    model_workspace::Settings settings;
    if (!workspace.initialize(root, settings, error)) throw std::runtime_error(error);
    settings.schema_model_path = model.string();
    settings.schema_model_sha256 = manifest_b.at("model_sha256").get<std::string>();
    settings.class_names = model_workspace::join_class_names(collection.class_names);
    settings.class_schema_confirmed = true;
    std::string message;
    const auto start = [&] {
        return app::detail::route_workspace_action(workspace, model_workspace::Action::START_COLLECTION,
            settings, *runtime, runtime->snapshot(), config.detector,
            [](DetectorConfig&) { return true; }, message);
    };
    const bool accepted = start();
    expect(!accepted && !collector->snapshot().active,
           "运行中的A模型不得接受路径已替换且类别身份为B的新采集");
    expect(workspace.poll().message.find("模型字节身份") != std::string::npos,
           "模型字节身份不一致必须由Runtime提交门明确报告");
    if (accepted) {
        collector->request_sample(); requested = 2;
        if (!await([&] { return collector->snapshot().saved == 1; }))
            throw std::runtime_error("旧代码反例未完成实际推理与错误归属保存");
        nlohmann::json actual;
        { std::ifstream input(collector->snapshot().session_directory / "session.json"); input >> actual; }
        std::cout << "MISMATCH loaded_A=" << manifest_a.at("model_sha256")
                  << " recorded=" << actual.at("model_sha256")
                  << " current_B=" << manifest_b.at("model_sha256")
                  << " detector_generation=" << runtime->snapshot().detector_generation << '\n';
    }
    collector->stop();
    expect(runtime->snapshot().detector_generation == loaded_a.detector_generation,
           "路径改写和错误采集请求不得偷换已加载模型代次");
    expect(runtime->reload_detector(config.detector), "明确重载当前B后允许恢复");
    if (!await([&] { return runtime->snapshot().detector_reload_state == DetectorReloadState::SUCCEEDED; }))
        throw std::runtime_error("B模型真实CPU重载失败");
    expect(runtime->snapshot().detector_generation > loaded_a.detector_generation, "重载B产生新代次");
    const auto loaded_b = runtime->snapshot();
    settings.class_schema_confirmed = false;
    expect(!start() && !collector->snapshot().active &&
               workspace.poll().message.find("核对并确认") != std::string::npos,
           "未确认的类别不能开始采集");
    settings.class_schema_confirmed = true;
    const auto parsed = model_workspace::parse_model_class_names(loaded_b.active_model_class_names);
    if (parsed) {
        auto wrong = *parsed;
        if (wrong.size() > 1) std::swap(wrong[0], wrong[1]);
        else wrong.front() += "-wrong";
        settings.class_names = model_workspace::join_class_names(wrong);
        const auto previous = collector->snapshot().session_directory;
        const bool started = start();
        std::cout << "CLASS_ORDER names=" << parsed->size() << " accepted=" << started << '\n';
        expect(!started && !collector->snapshot().active &&
                   collector->snapshot().session_directory == previous &&
                   workspace.poll().message.find("类别名称/顺序") != std::string::npos,
               "路径和摘要一致且已勾选确认，错序仍须拒绝并提示，不能创建会话");
        if (started) collector->stop();
        expect(app::detail::route_workspace_action(workspace, model_workspace::Action::SYNC_LOADED_MODEL_SCHEMA,
                   settings, *runtime, loaded_b, config.detector, [](DetectorConfig&) { return true; }, message) &&
                   settings.class_schema_confirmed && settings.class_names == model_workspace::join_class_names(*parsed),
               "同步应恢复实际已加载模型的类别顺序和确认状态");
        auto stale = loaded_b;
        stale.active_model_class_names.clear();
        auto direct = collection;
        direct.class_names = wrong;
        direct.expected_model_sha256 = loaded_b.active_model_sha256;
        expect(!runtime->start_data_collection(direct, stale, error) &&
                   error.find("类别名称/顺序") != std::string::npos && !collector->snapshot().active,
               "直接提交也必须以当前已加载类别为准，不能相信调用方传入的元数据");
    } else {
        expect(!app::detail::route_workspace_action(workspace, model_workspace::Action::SYNC_LOADED_MODEL_SCHEMA,
                   settings, *runtime, loaded_b, config.detector, [](DetectorConfig&) { return true; }, message) &&
                   settings.class_schema_confirmed && settings.class_names == "person",
               "无可解析类别时拒绝一键同步且保留人工核对结果");
        std::cout << "CLASS_ORDER manual=1" << '\n';
    }
    expect(start(), "明确重载B后相同类别确认应恢复采集");
    collector->request_sample(); requested = 3;
    if (!await([&] { return collector->snapshot().saved == 1; }))
        throw std::runtime_error("重载B后未完成真实CPU推理与PNG保存");
    nlohmann::json recovered;
    { std::ifstream input(collector->snapshot().session_directory / "session.json"); input >> recovered; }
    expect(recovered.at("model_sha256") == manifest_b.at("model_sha256"), "恢复会话记录B实际字节身份");
    expect(recovered.at("class_names") == collection.class_names, "恢复后的采集会话类别顺序必须与加载模型一致");
    collector->stop();
    bool replace_after_schema = true;
    model_workspace::detail::ActionAdapter boundary;
    boundary.before_collection_start = [&] {
        if (replace_after_schema) {
            replace_after_schema = false;
            std::filesystem::copy_file(source_model, model, std::filesystem::copy_options::overwrite_existing);
        }
    };
    auto race_workspace = model_workspace::detail::make_workspace_with_action_adapter(collector, std::move(boundary));
    if (!race_workspace->initialize(root, settings, error)) throw std::runtime_error(error);
    const auto race_start = [&] {
        return app::detail::route_workspace_action(*race_workspace, model_workspace::Action::START_COLLECTION,
            settings, *runtime, runtime->snapshot(), config.detector,
            [](DetectorConfig&) { return true; }, message);
    };
    expect(!race_start() && !collector->snapshot().active && !replace_after_schema &&
               race_workspace->poll().message.find("模型字节身份") != std::string::npos,
           "类别校验通过后路径字节变化也必须在提交前拒绝");
    { std::ofstream output(model, std::ios::binary | std::ios::app); output.write("\x12\x01" "B", 3); }
    expect(race_start(), "恢复与已加载B相同的字节后允许再次采集");
    collector->request_sample(); requested = 4;
    if (!await([&] { return collector->snapshot().saved == 1; }))
        throw std::runtime_error("提交边界恢复后未保存实际推理样本");
    expect(mouse->moves == 0, "模型身份链始终零设备输出");
    std::cout << "MODEL_IDENTITY fixture=" << root.string() << " rejected=" << !accepted << '\n';
}

void ui_response(Fixture& f, bool fail_write) {
    f.queue(fail_write);
    f.runtime->post_intent({RuntimeIntentType::AIM_HOLD_CHANGED, true});
    auto ui = std::async(std::launch::async, [&] {
        expect(f.action(model_workspace::Action::STOP_COLLECTION), "App停止采集动作被接受");
        f.input_frame();
    });
    const bool responsive = ui.wait_for(1s) == std::future_status::ready;
    expect(responsive, "写盘屏障未释放时App动作必须返回并处理下一帧输入");
    if (responsive) {
        expect(!f.collector->snapshot().active && f.collector->snapshot().draining && f.collector->snapshot().queued == 1,
               "停止即拒绝新样本，排队计数保留在途写入");
        expect(f.action(model_workspace::Action::STOP_COLLECTION), "排空期重复停止幂等");
        expect(!f.action(model_workspace::Action::START_COLLECTION), "排空期禁止重开采集");
        expect(f.workspace->poll().message.find("请先结束采集") != std::string::npos,
               "重开被素材封尾门禁拒绝，不能借别的配置错误冒充通过");
        expect(!f.workspace->execute(model_workspace::Action::TRAIN, f.settings, false, false, ""),
               "排空期禁止离线作业读取未封尾数据");
        expect(f.workspace->poll().message.find("请先结束采集") != std::string::npos,
               "离线作业被素材封尾门禁拒绝，不能借环境未就绪冒充通过");
        expect(!f.runtime->reload_detector(f.config.detector) &&
               f.runtime->snapshot().detector_reload_error.find("请先结束图片采集") != std::string::npos,
               "排空期仍拒绝切换模型");
        f.collector->request_sample();
        expect(!f.collector->snapshot().manual_pending, "封口后拒绝新的人工采样请求");
    }
    f.writer.release(); ui.get();
    expect(await([&] { return !f.workspace->poll().collection.draining; }),
           "正常UI轮询在后台写入退出后完成唯一回收");
    const auto end = f.workspace->poll();
    expect(end.collection.queued == 0 && !end.collection.active && f.writes == 1,
           "排空完成且样本仅处理一次");
    expect(fail_write ? end.collection.saved == 0 && end.collection.dropped == 1 && !end.collection.error.empty()
                      : end.collection.saved == 1 && end.collection.error.empty(),
           "真实写盘成功/失败有正确终态，不虚报保存");
    expect(f.action(model_workspace::Action::STOP_COLLECTION), "完成后重复停止幂等");
}
void concurrent_stop(Fixture& f) {
    f.queue(false);
    auto first = std::async(std::launch::async, [&] { f.collector->stop(); });
    expect(await([&] { return f.joins == 1; }), "首个同步停止拥有写入线程回收权");
    std::promise<void> entered;
    auto entered_future = entered.get_future();
    auto second = std::async(std::launch::async, [&] { entered.set_value(); f.collector->stop(); });
    entered_future.wait();
    expect(second.wait_for(100ms) == std::future_status::timeout,
           "第二个同步停止等待同一次最终回收，不能提前返回");
    auto poll = std::async(std::launch::async, [&] { return f.workspace->poll(); });
    expect(poll.wait_for(1s) == std::future_status::ready,
           "同步停止等待磁盘时，UI轮询不等待生命周期锁");
    expect(poll.get().collection.draining, "同步回收期间仍显示排空状态");
    f.writer.release(); first.get(); second.get();
    expect(f.joins == 1 && !f.collector->snapshot().draining && f.collector->snapshot().saved == 1,
           "并发同步停止共享一次回收，均在实际完成后返回");
}
void stop_interleave(Fixture& f) {
    f.queue(false);
    bool report_active = false, archive_active = false;
    app::detail::ReportFinalization finalization;
    app::detail::ReportLifecycle lifecycle(report_active, archive_active, finalization);
    std::atomic<unsigned> finishes{0};
    expect(lifecycle.stop(*f.runtime, [&] { ++finishes; return true; }) == app::detail::ReportStopRequest::STARTED,
           "真实ReportLifecycle异步停止Runtime");
    expect(await([&] { return f.runtime->snapshot().state == RuntimeState::STOPPING; }), "Runtime停止等待capture屏障");
    expect(f.collector->snapshot().active, "capture退出前Collector仍然活动，重现实际可达窗口");
    auto ui = std::async(std::launch::async, [&] { return f.action(model_workspace::Action::STOP_COLLECTION); });
    expect(await([&] { return f.stop_requests >= 1; }), "Workspace先请求停止写入");
    f.capture.release();
    expect(await([&] { return f.stop_requests >= 2; }), "Runtime随后抵达同一Collector停止路径");
    expect(ui.wait_for(1s) == std::future_status::ready, "Runtime回收期间UI不等待写盘");
    f.writer.release();
    expect(ui.get(), "UI停止被接受");
    expect(await([&] {
        lifecycle.poll(false, [](bool) {}, [](bool, app::detail::ReportJobKind) {});
        return !lifecycle.busy();
    }), "后台停止和报告结果被主循环回收");
    expect(f.joins == 1 && finishes == 1 && f.runtime->snapshot().state == RuntimeState::STOPPED,
           "真实交错中唯一join、唯一报告收尾、最终STOPPED");
}

void collection_admission(Fixture& f, const std::string& scenario) {
    nlohmann::json manifest;
    { std::ifstream input(f.collector->snapshot().session_directory / "session.json"); input >> manifest; }
    f.collector->stop();
    f.enforce_unique_join = false; // 本场景有多个合法会话，每个线程仍独立回收。
    Gate validated;
    model_workspace::detail::ActionAdapter adapter;
    adapter.before_collection_start = [&] { validated.enter(); };
    f.workspace = model_workspace::detail::make_workspace_with_action_adapter(f.collector, std::move(adapter));
    std::string error;
    if (!f.workspace->initialize(f.root, f.settings, error)) throw std::runtime_error(error);
    f.settings.schema_model_path = f.config.detector.model_path;
    f.settings.schema_model_sha256 = manifest.at("model_sha256").get<std::string>();
    f.settings.class_names = model_workspace::join_class_names(collection_classes(f.runtime->snapshot()));
    f.settings.class_schema_confirmed = true;
    const auto requested = f.runtime->snapshot();
    auto ui = std::async(std::launch::async, [&] {
        return app::detail::route_workspace_action(*f.workspace, model_workspace::Action::START_COLLECTION,
            f.settings, *f.runtime, requested, f.config.detector, [](DetectorConfig&) { return true; }, f.message);
    });
    if (!validated.wait_entered()) {
        validated.release();
        ui.get();
        throw std::runtime_error("请求未通过真实模型哈希校验进入提交前屏障：" + f.workspace->poll().message);
    }
    bool active = false, archive_active = false;
    app::detail::ReportFinalization finalization;
    app::detail::ReportLifecycle lifecycle(active, archive_active, finalization);
    unsigned finishes = 0;
    if (scenario == "--admission-stopping") {
        expect(lifecycle.stop(*f.runtime, [&] { ++finishes; return true; }) == app::detail::ReportStopRequest::STARTED,
               "启动后台stop并保持Capture退出屏障");
        expect(await([&] { return f.runtime->snapshot().state == RuntimeState::STOPPING; }),
               "后台stop必须已获得生命周期所有权并进入STOPPING");
        validated.release();
        const bool responsive = ui.wait_for(1s) == std::future_status::ready;
        expect(responsive, "生命周期锁忙时旧采集请求必须直接拒绝，不阻塞UI等待停止");
        f.capture.release();
        expect(!ui.get() && !f.collector->snapshot().active, "停止清理期间不得提交新采集");
        expect(f.workspace->poll().message.find("Runtime正在") != std::string::npos,
               "Runtime拒绝原因必须传递到实际工作区提示");
        expect(await([&] {
            lifecycle.poll(false, [](bool) {}, [](bool, app::detail::ReportJobKind) {});
            return !lifecycle.busy();
        }), "停止清理最终完成");
        return;
    }
    auto stop = [&] {
        expect(lifecycle.stop(*f.runtime, [&] { ++finishes; return true; }) == app::detail::ReportStopRequest::STARTED,
               "真实App生命周期入口必须排队后台stop");
        f.capture.release();
        expect(await([&] {
            lifecycle.poll(false, [](bool) {}, [](bool, app::detail::ReportJobKind) {});
            return !lifecycle.busy();
        }), "提交前屏障期间后台stop必须完成并被回收");
        expect(f.runtime->snapshot().state == RuntimeState::STOPPED && !f.collector->snapshot().active,
               "后台stop完成时Runtime与Collector必须均停止");
    };
    const bool commit_first = scenario == "--admission-commit";
    if (commit_first) {
        validated.release();
        expect(ui.get() && f.collector->snapshot().active, "提交先胜出应建立真实active采集会话");
        stop();
        expect(!f.collector->snapshot().draining, "随后stop应回收已提交会话写入线程");
    } else {
        if (scenario == "--admission-reload") {
            expect(f.runtime->reload_detector(f.config.detector), "屏障内启动真实CPU模型热重载");
            expect(await([&] { return f.runtime->snapshot().detector_reload_state == DetectorReloadState::SUCCEEDED; }),
                   "真实模型热重载必须先提交新代际");
        } else {
            stop();
            if (scenario == "--admission-restart")
                expect(f.runtime->start(f.config, f.mouse), "同一Runtime重启同一模型应成功");
        }
        validated.release();
        const bool accepted = ui.get();
        expect(!accepted && !f.collector->snapshot().active,
               "模型校验后发生停止、重启或模型换代，旧请求不得创建active会话");
        expect(f.workspace->poll().message.find("Runtime或模型已变化") != std::string::npos,
               "陈旧请求拒绝原因必须显示给用户");
        if (scenario != "--admission-stop" && !accepted) {
            expect(f.action(model_workspace::Action::START_COLLECTION) && f.collector->snapshot().active,
                   "新快照重新发起的合法请求必须可用，不能用永久拒绝通过竞态测试");
            stop();
        }
    }
    std::cout << scenario << " finish=" << finishes << "; active=" << f.collector->snapshot().active
              << "; state=" << RuntimeStateName(f.runtime->snapshot().state) << '\n';
}
}
int main(int argc, char** argv) {
    if (argc != 3 && !(argc == 4 && std::string(argv[2]) == "--frame-identity")) return 2;
    LogConfig logging;
    logging.enable_console = logging.enable_file = logging.enable_debug_file = false;
    Log::init(logging);
    try {
        if (std::string(argv[2]) == "--frame-identity") {
            collection_frame_identity(argv[1], argc == 4 ? argv[3] : argv[1]);
            Log::shutdown();
            return failures ? 1 : 0;
        }
        if (std::string(argv[2]) == "--model-identity") {
            collection_model_identity(argv[1]);
            Log::shutdown();
            return failures ? 1 : 0;
        }
        Fixture fixture(argv[1]);
        if (std::string(argv[2]) == "--stop-interleave") stop_interleave(fixture);
        else if (std::string(argv[2]) == "--concurrent-stop") concurrent_stop(fixture);
        else if (std::string(argv[2]).starts_with("--admission-")) collection_admission(fixture, argv[2]);
        else ui_response(fixture, std::string(argv[2]) == "--writer-failure");
        expect(fixture.mouse->moves == 0, "全过程零设备输出");
    } catch (const std::exception& error) { ++failures; std::cerr << error.what() << std::endl; }
    Log::shutdown();
    std::cout << "生命周期回归失败数：" << failures << std::endl;
    return failures ? 1 : 0;
}
