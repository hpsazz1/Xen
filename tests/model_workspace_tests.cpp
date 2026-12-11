#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include "model_workspace/model_workspace.h"
#include "model_workspace/actions_internal.h"
#include "model_workspace/loaded_model_schema.h"
#include <nlohmann/json.hpp>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <thread>

namespace {
namespace fs = std::filesystem;
int failures = 0;
void expect(bool value, const char* message) {
    if (!value) { ++failures; std::cerr << "[失败] " << message << '\n'; }
}
std::string utf8(const fs::path& path) {
    const auto value = path.u8string();
    return {reinterpret_cast<const char*>(value.data()), value.size()};
}
model_workspace::Snapshot wait(model_workspace::Workspace& workspace) {
    for (int i = 0; i < 150; ++i) {
        const auto view = workspace.poll();
        if (!view.job_running && !view.collection.draining) return view;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return workspace.poll();
}

void test_model_class_names_parser() {
    using model_workspace::parse_model_class_names;
    const auto python_dict = parse_model_class_names("{0: 'CT-boby', 1: 'CT-head', 2: 'T-boby', 3: 'T-head'}");
    expect(python_dict && model_workspace::join_class_names(*python_dict) == "CT-boby,CT-head,T-boby,T-head",
           "Ultralytics Python dict names 按 ID 顺序解析并原样保留拼写");
    const auto json_dict = parse_model_class_names(R"({"1": "head", "0": "person"})");
    expect(json_dict && model_workspace::join_class_names(*json_dict) == "person,head", "JSON 字符串键字典按数值排序");
    const auto list = parse_model_class_names(R"(['person', "head"])");
    expect(list && list->size() == 2, "列表格式可解析");
    expect(!parse_model_class_names("{0: 'a', 2: 'b'}"), "ID 不连续拒绝");
    expect(!parse_model_class_names("{0: 'a', 1: 'a'}"), "重名拒绝");
    expect(!parse_model_class_names("{0: 'a,b'}"), "含逗号名称拒绝");
    expect(!parse_model_class_names(""), "空元数据拒绝");
    expect(!parse_model_class_names("{0: 'a'} trailing"), "尾随垃圾拒绝");
}

void test_tool_paths(const fs::path& test_root, const char* python) {
    using Action = model_workspace::Action;
    const auto root = test_root / "original package";
    model_workspace::Workspace workspace(nullptr);
    model_workspace::Settings settings;
    std::string error;
    expect(workspace.initialize(root, settings, error), "工具路径工作区初始化");
    const auto bundled_relative = fs::path("tools/model-data/model_data_pipeline.py");
    expect(fs::u8path(settings.script_path) == root / bundled_relative,
           "默认工具来自数据根的完整发布资源，不依赖Worker或源码目录");
    settings.script_path = utf8(root / bundled_relative);
    settings.python_executable = python;
    settings.environment_root = utf8(test_root / "existing environment");
    settings.loader_workers = 2;
    expect(workspace.execute(Action::SAVE_SETTINGS, settings, false, false, ""),
           "保存包内工具及显式外部训练环境");
    const auto relocated = test_root / L"中文 新程序目录";
    fs::create_directories(relocated / "cache/model-workspace");
    fs::copy_file(root / "cache/model-workspace/settings.json",
                  relocated / "cache/model-workspace/settings.json");
    {
        model_workspace::Workspace reopened(nullptr);
        model_workspace::Settings restored;
        expect(reopened.initialize(relocated, restored, error) &&
               fs::u8path(restored.script_path) == relocated / bundled_relative,
               "复制到新程序根后，包内工具不得继续指回旧程序目录");
        expect(restored.python_executable == settings.python_executable &&
               restored.environment_root == settings.environment_root &&
               restored.loader_workers == 2 &&
               restored.root_directory == settings.root_directory,
               "程序根变化不搬移已有解释器、环境或用户数据");
    }
    wchar_t executable[32768]{};
    const auto length = GetModuleFileNameW(nullptr, executable, 32768);
    expect(length > 0 && length < 32768, "旧默认路径夹具定位程序");
    settings.script_path = utf8(fs::path(executable).parent_path() /
                                "scripts/model_data_pipeline.py");
    workspace.execute(Action::SAVE_SETTINGS, settings, false, false, "");
    {
        model_workspace::Workspace reopened(nullptr);
        model_workspace::Settings restored;
        expect(reopened.initialize(root, restored, error) &&
               fs::u8path(restored.script_path) == root / bundled_relative,
               "识别本程序旧默认scripts路径并迁移到正式工具目录");
    }
    settings.script_path = utf8(test_root / "custom/scripts/model_data_pipeline.py");
    workspace.execute(Action::SAVE_SETTINGS, settings, false, false, "");
    {
        model_workspace::Workspace reopened(nullptr);
        model_workspace::Settings restored;
        expect(reopened.initialize(root, restored, error) &&
               restored.script_path == settings.script_path,
               "同名自定义脚本不能被猜测成默认路径而覆盖");
    }
}

void test_job_record_path_boundary(const fs::path& test_root, const char* python,
                                   const char* script) {
    // The worker cwd remains below MAX_PATH; job.json.pending crosses it.
    const auto parent = test_root / L"job-boundary";
    expect(parent.native().size() < 194, "边界夹具父目录长度");
    if (parent.native().size() >= 194) return;
    const auto root = parent / std::wstring(194 - parent.native().size(), L'x');
    model_workspace::Workspace workspace(nullptr);
    model_workspace::Settings settings;
    std::string error;
    expect(workspace.initialize(root, settings, error), "长工作目录初始化");
    settings.python_executable = python;
    settings.script_path = script;
    settings.class_names = "person,head";
    settings.class_schema_confirmed = true;
    const bool started = workspace.execute(model_workspace::Action::INSPECT_DATA,
                                           settings, false, false, "");
    if (!started) std::cerr << "boundary launch: " << workspace.poll().message << '\n';
    expect(started, "job临时记录超过MAX_PATH仍能启动离线作业");
    const auto view = wait(workspace);
    const auto jobs = root / "cache/model-workspace/jobs";
    const auto first_job = fs::directory_iterator(jobs);
    const auto job = first_job != fs::directory_iterator{} ? first_job->path() : fs::path{};
    std::cerr << "boundary cwd=" << job.native().size() << " pending="
              << (job / L"job.json.pending").native().size() << '\n';
    expect(job.native().size() < MAX_PATH &&
           (job / L"job.json.pending").native().size() >= MAX_PATH,
           "夹具只越过文件IO边界，不越过进程工作目录限制");
    expect(!view.job_running && view.job_state == "SUCCEEDED",
           "长记录路径的真实子进程状态可读并完成");
    expect(workspace.execute(model_workspace::Action::INSPECT_DATA,
                             settings, false, false, ""),
           "长记录作业结束后可重新启动");
    expect(wait(workspace).job_state == "SUCCEEDED", "长记录路径重试完成");
}
}

int main(int argc, char** argv) try {
    if (argc != 3) return 2;
    const auto root = fs::temp_directory_path() /
        (L"xen-model-workspace-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
         std::to_wstring(std::chrono::steady_clock::now().time_since_epoch().count())) /
        L"中文 space & literal";
    fs::create_directories(root);
    test_model_class_names_parser();
    test_tool_paths(root, argv[1]);
    test_job_record_path_boundary(root, argv[1], argv[2]);
    auto collector = std::make_shared<data_collection::Collector>();
    int preview_opens = 0;
    fs::path opened_preview;
    bool preview_open_succeeds = true;
    model_workspace::detail::ActionAdapter adapter;
    adapter.open_review = [&](const fs::path& path) {
        ++preview_opens;
        opened_preview = path;
        return preview_open_succeeds;
    };
    auto adapted_workspace = model_workspace::detail::make_workspace_with_action_adapter(
        collector, std::move(adapter));
    auto& workspace = *adapted_workspace;
    model_workspace::Settings settings;
    std::string error;
    expect(workspace.initialize(root, settings, error), "工作区初始化");
    expect(settings.loader_workers == 0, "旧设置缺少加载进程时保持同步加载");
    settings.loader_workers = 2;
    settings.python_executable = argv[1];
    settings.script_path = argv[2];
    settings.class_names = "person,head";
    using Action = model_workspace::Action;
    expect(!workspace.execute(Action::START_COLLECTION, settings, false, false, ""),
           "停止Runtime时不得开始采集");
    expect(!workspace.execute(Action::EXPORT_DATASET, settings, false, false, ""),
           "未确认schema不得准备数据");
    settings.class_schema_confirmed = true;
    expect(!workspace.execute(Action::CURATE_REVIEW, settings, true, false, ""),
           "Runtime运行时拒绝离线整理，避免打断生产控制");
    settings.prelabels_path = utf8(root / L"离线预标注.json");
    expect(workspace.execute(Action::CURATE_REVIEW, settings, false, false, ""),
           "采集页可通过生产后台作业启动自动整理");
    auto review_view = wait(workspace);
    workspace.poll(&settings);
    expect(review_view.job_state == "SUCCEEDED" &&
           fs::is_regular_file(fs::u8path(settings.review_preview_path)),
           "自动整理完成回填可打开的当前作业预览");
    {
        std::ifstream stream(fs::u8path(review_view.job_directory) / "status.json");
        nlohmann::json status; stream >> status;
        expect(status.at("result").at("prelabels_received") == settings.prelabels_path,
               "自动整理接收可选的离线预测对比输入");
    }
    expect(settings.review_manifest.empty(), "生成预览不能冒充已人工处理的审核结果");
    const auto generated_preview = settings.review_preview_path;
    expect(workspace.execute(Action::OPEN_REVIEW, settings, true, false, "") &&
           preview_opens == 1 && opened_preview == fs::u8path(generated_preview),
           "Runtime运行时可打开真实作业生成的预览，不触发真实浏览器");
    expect(settings.review_manifest.empty(), "打开预览不代替审核或导入结果");
    preview_open_succeeds = false;
    expect(!workspace.execute(Action::OPEN_REVIEW, settings, true, false, "") &&
           workspace.poll().message == "无法打开本地批量预览",
           "浏览器打开失败仍明确报告");
    preview_open_succeeds = true;
    const auto invalid_preview_opens = preview_opens;
    settings.review_preview_path = utf8(root / "review.html");
    { std::ofstream file(fs::u8path(settings.review_preview_path)); file << "outside jobs"; }
    expect(!workspace.execute(Action::OPEN_REVIEW, settings, true, false, "") &&
           preview_opens == invalid_preview_opens,
           "无关运行门禁解除后仍拒绝工作区作业目录外的预览");
    settings.review_preview_path = generated_preview + ".missing";
    expect(!workspace.execute(Action::OPEN_REVIEW, settings, true, false, "") &&
           preview_opens == invalid_preview_opens,
           "不存在的预览不能提交浏览器打开");
    settings.review_preview_path = generated_preview;
    expect(!workspace.execute(Action::PICK_REVIEW_MANIFEST, settings, true, false, ""),
           "运行中仍不进入占用主线程的原生文件对话框");
    expect(!workspace.execute(Action::IMPORT_LABELS, settings, true, false, ""),
           "打开预览不扩大运行中导入权限");
    settings.prelabels_path.clear();
    expect(!workspace.execute(Action::START_COLLECTION, settings, true, true, ""),
           "GPU帧不静默改CPU采集");
    expect(!workspace.execute(Action::TRAIN, settings, true, false, ""),
           "Runtime运行时拒绝训练");
    expect(workspace.execute(Action::SAVE_SETTINGS, settings, false, false, ""),
           "独立设置持久化");
    {
        model_workspace::Workspace reopened(collector);
        model_workspace::Settings restored;
        expect(reopened.initialize(root, restored, error) &&
               restored.class_names == settings.class_names &&
               restored.python_executable == settings.python_executable,
               "设置保存重开保真");
    }
    expect(workspace.execute(Action::INSPECT_DATA, settings, false, false, ""),
           "真实Python进程可启动，支持中文空格与shell元字符路径");
    expect(!workspace.execute(Action::INSPECT_DATA, settings, false, false, ""),
           "运行中的作业拒绝重入");
    auto view = wait(workspace);
    expect(!view.job_running && view.job_state == "SUCCEEDED", "作业状态和退出码联合确认成功");
    {
        std::ifstream stream(fs::u8path(view.job_directory) / "status.json");
        nlohmann::json status; stream >> status;
        expect(status.at("result").at("root") == settings.root_directory,
               "参数经过JSON完整传递，不经过shell解释");
        std::ifstream job_stream(fs::u8path(view.job_directory) / "job.json");
        nlohmann::json job; job_stream >> job;
        expect(job.at("workers") == 2, "加载进程配置通过真实后台作业JSON传递");
    }
    expect(!workspace.execute(Action::IMPORT_CANDIDATE, settings, false, false, ""),
           "inspect成功不授予模型导入资格");
    const auto model = root / "fixture-only.onnx";
    { std::ofstream file(model); file << "仅测试作业身份，不是推理模型"; }
    settings.model_path = utf8(model);
    settings.class_schema_confirmed = false;
    expect(workspace.execute(Action::INSPECT_DATA, settings, false, false, ""),
           "首次无schema可检查模型身份");
    wait(workspace);
    workspace.poll(&settings);
    expect(!settings.schema_model_sha256.empty() && settings.class_names == "person,head" &&
           !settings.class_schema_confirmed, "metadata回填但不代替用户确认");
    settings.class_schema_confirmed = true;
    for (auto& ch : settings.schema_model_sha256)
        if (ch >= 'a' && ch <= 'f') ch = static_cast<char>(ch - 'a' + 'A');
    expect(!workspace.execute(Action::START_COLLECTION, settings, true, false, utf8(model)) &&
           !collector->snapshot().active, "缺少生命周期提交入口不能只凭快照开始采集");
    const auto standalone_collection = [&](const data_collection::Config& config, std::string& message) {
        return collector->start(config, message);
    };
    expect(workspace.execute(Action::START_COLLECTION, settings, true, false, utf8(model), standalone_collection),
           "大写哈希与已确认相同模型身份也可创建采集会话，不启动Runtime");
    expect(collector->snapshot().active &&
           workspace.execute(Action::OPEN_REVIEW, settings, true, false, "") &&
           collector->snapshot().active,
           "活动采集不阻止打开已有预览，打开也不停止采集");
    expect(workspace.execute(Action::STOP_COLLECTION, settings, false, false, "") &&
           !collector->snapshot().active, "结束采集立即封口");
    expect(!wait(workspace).collection.draining, "主循环轮询完成采集回收后才可重开");
    expect(workspace.execute(Action::SAVE_SETTINGS, settings, false, false, ""), "保存已核实模型身份");
    {
        const auto settings_path = root / "cache/model-workspace/settings.json";
        nlohmann::json legacy;
        { std::ifstream stream(settings_path); stream >> legacy; }
        legacy["max_samples"] = 0;
        legacy["max_disk_mib"] = 0;
        { std::ofstream stream(settings_path); stream << legacy; }
        model_workspace::Workspace reopened(collector);
        model_workspace::Settings restored;
        expect(reopened.initialize(root, restored, error), "兼容读取旧配额字段");
        expect(reopened.execute(Action::START_COLLECTION, restored, true, false, utf8(model), standalone_collection),
               "旧数量和磁盘配额不再阻止采集");
        expect(reopened.execute(Action::STOP_COLLECTION, restored, false, false, "") &&
               !collector->snapshot().active, "重开后的结束同样立即封口");
        expect(!wait(reopened).collection.draining, "重开会话通过生产轮询收尾");
        expect(reopened.execute(Action::SAVE_SETTINGS, restored, false, false, ""), "新设置保存成功");
        nlohmann::json saved;
        { std::ifstream stream(settings_path); stream >> saved; }
        expect(!saved.contains("max_samples") && !saved.contains("max_disk_mib"),
               "新设置移除已停用配额");
    }
    { std::ofstream file(model, std::ios::app); file << "changed"; }
    expect(!workspace.execute(Action::START_COLLECTION, settings, true, false, utf8(model)),
           "同路径模型变化使类别确认失效");
    expect(workspace.poll().message.find("SHA-256 与类别确认不同") != std::string::npos,
           "同路径字节变化必须报告哈希不匹配，而非路径不同");
    {
        const auto other_model = root / "other-model.onnx";
        { std::ofstream file(other_model); file << "other"; }
        expect(!workspace.execute(Action::START_COLLECTION, settings, true, false, utf8(other_model),
                   standalone_collection) &&
               workspace.poll().message.find("确认路径与当前模型不同") != std::string::npos,
               "模型路径切换必须单独报告路径不匹配");
        auto synced = settings;
        synced.class_schema_confirmed = false;
        expect(!workspace.sync_loaded_model_schema(synced, utf8(other_model), std::string(64, 'c'), "") &&
               !synced.class_schema_confirmed, "names 缺失时一键同步必须拒绝且不确认");
        expect(workspace.sync_loaded_model_schema(synced, utf8(other_model), std::string(64, 'C'),
                   "{0: 'CT-boby', 1: 'CT-head', 2: 'T-boby', 3: 'T-head'}") &&
               synced.class_schema_confirmed && synced.schema_model_sha256 == std::string(64, 'c') &&
               fs::equivalent(fs::u8path(synced.schema_model_path), other_model) &&
               synced.class_names == "CT-boby,CT-head,T-boby,T-head",
               "一键同步必须原子更新路径、小写 SHA-256 与类别并确认");
        nlohmann::json saved;
        { std::ifstream stream(root / "cache/model-workspace/settings.json"); stream >> saved; }
        expect(saved.at("class_schema_confirmed") == true &&
               saved.at("schema_model_sha256") == std::string(64, 'c'),
               "一键同步必须持久化到工作区 settings.json");
        fs::remove(other_model);
    }
    const auto dataset = root / "fixture-dataset";
    fs::create_directory(dataset);
    const auto dataset_record = dataset / "dataset.json";
    {
        // 验证累积数据清单不受小状态文件的1MiB限制；不模拟真实训练。
        nlohmann::json manifest{{"class_names", {"person", "head"}},
            {"samples", nlohmann::json::array()}, {"fixture_padding", std::string(1100000, 'x')}};
        std::ofstream file(dataset_record); file << manifest;
    }
    settings.dataset_path = utf8(dataset);
    expect(workspace.execute(Action::EVALUATE, settings, false, false, ""), "评价编排夹具启动");
    wait(workspace);
    { std::ofstream file(dataset_record, std::ios::app); file << '\n'; }
    expect(!workspace.execute(Action::IMPORT_CANDIDATE, settings, false, false, ""),
           "评价后数据身份变化拒绝导入");
    expect(workspace.execute(Action::EVALUATE, settings, false, false, ""), "重新评价数据身份");
    wait(workspace);
    { std::ofstream file(model, std::ios::app); file << "again"; }
    expect(!workspace.execute(Action::IMPORT_CANDIDATE, settings, false, false, ""),
           "评价后模型变化拒绝导入");
    expect(workspace.execute(Action::EVALUATE, settings, false, false, ""), "重新评价模型身份");
    wait(workspace);
    expect(workspace.execute(Action::IMPORT_CANDIDATE, settings, false, false, ""),
           "大于1MiB数据清单身份和指标绑定后原子导入候选");
    const auto imported = fs::u8path(workspace.poll().candidate_path);
    expect(fs::is_regular_file(imported) && fs::is_regular_file(fs::path(imported.wstring() + L".json")),
           "可见候选同时具备评价sidecar");
    expect(!workspace.execute(Action::IMPORT_CANDIDATE, settings, false, false, ""),
           "重复导入不覆盖既有候选");
    expect(workspace.execute(Action::TRAIN, settings, false, false, ""), "取消测试启动");
    expect(workspace.poll().job_running &&
           workspace.execute(Action::OPEN_REVIEW, settings, true, false, ""),
           "后台作业持有进程时仍可打开已有预览");
    const auto job_path = fs::u8path(workspace.poll().job_directory);
    expect(workspace.execute(Action::CANCEL_JOB, settings, false, false, ""), "发送合作取消");
    view = wait(workspace);
    expect(!view.job_running && view.job_state == "CANCELLED" && fs::exists(job_path / "cancel.flag"),
           "取消有文件事实且不会被成功状态覆盖");
    const auto fixture_scripts = root / "scripts";
    fs::create_directory(fixture_scripts);
    fs::copy_file(fs::u8path(argv[2]), fixture_scripts / "model_training_environment.py");
    settings.script_path = utf8(fixture_scripts / "model_data_pipeline.py");
    settings.base_python_executable = argv[1];
    expect(workspace.execute(Action::ENV_CHECK, settings, false, false, ""),
           "环境检查通过基础解释器和独立脚本启动");
    wait(workspace);
    workspace.poll(&settings);
    expect(workspace.poll().environment_ready, "只有GPU自检成功结果回填环境可用");
    const auto weights = root / "fixture-only.pt";
    { std::ofstream file(weights); file << "仅验证权重身份协议"; }
    settings.weights_path = utf8(weights);
    settings.class_schema_confirmed = false;
    expect(!workspace.execute(Action::PT_CHECK, settings, false, false, ""),
           "PT来源未确认不能加载pickle模型");
    settings.trusted_weights = true;
    expect(workspace.execute(Action::PT_CHECK, settings, false, false, ""),
           "PT检查无需先确认类别，发送实际文件哈希");
    wait(workspace);
    workspace.poll(&settings);
    expect(workspace.poll().weights_ready && !settings.class_schema_confirmed,
           "PT检查成功不代替类别语义人工确认");
    settings.device = "1";
    expect(!workspace.poll(&settings).environment_ready && !workspace.poll().weights_ready,
           "切换GPU同时失效环境和权重检查");
    settings.device = "0";
    expect(workspace.execute(Action::PT_CHECK, settings, false, false, ""), "重做PT兼容检查");
    wait(workspace); workspace.poll(&settings);
    settings.trusted_weights = false;
    expect(!workspace.execute(Action::PT_CHECK, settings, false, false, "") &&
           !workspace.poll().weights_ready, "再次检查在启动前失败不得残留已通过");
    settings.class_schema_confirmed = true;
    expect(!workspace.execute(Action::TRAIN, settings, false, false, ""),
           "训练入口不能绕过PT来源确认");
    settings.weights_path += ".changed";
    expect(!workspace.poll(&settings).weights_ready, "换权重路径不沿用旧兼容标记");
    settings.script_path = argv[2];
    settings.python_executable = utf8(root / "missing.exe");
    expect(!workspace.execute(Action::INSPECT_DATA, settings, false, false, ""),
           "缺失Python显式失败");
    settings.class_names = "person,person";
    expect(!workspace.execute(Action::EXPORT_DATASET, settings, false, false, ""),
           "重复类别拒绝");
    workspace.shutdown();
    // 临时目录属于本测试，保留供失败诊断，不触及用户数据。
    std::cout << "工作区专项 failures=" << failures << " root=" << utf8(root) << '\n';
    return failures ? 1 : 0;
} catch (const std::exception& error) {
    std::cerr << "工作区专项异常：" << error.what() << '\n';
    return 1;
}
