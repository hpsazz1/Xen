#include "overlay/overlay_impl_internal.h"
#include "debug/session_archive.h"
#include "model_workspace/loaded_model_schema.h"

#include <array>
#include <cstddef>
#include <string>

#include <misc/cpp/imgui_stdlib.h>

using namespace overlay::detail;

void Overlay::Impl::render_settings(AppConfig& app_config, bool can_edit) {
    ImGui::BeginDisabled(!can_edit);
    const bool two_columns =
        ImGui::GetContentRegionAvail().x >= 650.0f;
    if (two_columns && ImGui::BeginTable(
            "settings_columns", 2,
            ImGuiTableFlags_SizingStretchSame)) {
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        render_runtime_settings(app_config);
        ImGui::TableSetColumnIndex(1);
        render_ui_settings(app_config);
        ImGui::EndTable();
    } else {
        render_runtime_settings(app_config);
        ImGui::Dummy(ImVec2(0.0f, 8.0f));
        render_ui_settings(app_config);
    }
    ImGui::EndDisabled();
}

void Overlay::Impl::render_log_settings(
        AppConfig& app_config, OverlayActions& actions) {
    begin_config_panel("log_panel", "日志与运行记录");
    if (begin_form("log_form", 126.0f)) {
        form_row("详细运行记录",
            "默认关闭。开启后保存运行报告、会话归档和自动压枪记录；启停立即生效，关闭保留旧数据。停止运行后保存配置可保留选择；显式采集、输入录制和调试任务不受此开关影响。");
        if (ImGui::Checkbox("##diagnostics_enabled", &app_config.runtime.diagnostics_enabled))
            actions.diagnostics_enabled_changed = true;
        form_row(
            "输出等级",
            "控制最近日志、控制台和已启用的常规日志文件。选择最低等级并包含更严重的日志；无会停止新日志，已有记录保留。立即生效，停止运行后保存可保留；详细运行记录由上方开关独立控制。");
        constexpr std::array levels{
            LogLevel::OFF, LogLevel::ERROR, LogLevel::WARN, LogLevel::INFO};
        constexpr std::array labels{
            "无（不输出）", "错误（ERROR）", "警告及以上（WARN）", "信息及以上（INFO）"};
        const char* selected_label = "开发配置（TRACE / DEBUG）";
        for (std::size_t i = 0; i < levels.size(); ++i) {
            if (app_config.log.global_level == levels[i]) selected_label = labels[i];
        }
        if (ImGui::BeginCombo("##log_level", selected_label)) {
            for (std::size_t i = 0; i < levels.size(); ++i) {
                const bool selected = app_config.log.global_level == levels[i];
                if (ImGui::Selectable(labels[i], selected)) {
                    app_config.log.global_level = levels[i];
                    actions.log_level_changed = true;
                }
                if (selected) ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
        ImGui::EndTable();
    }
    ImGui::TextWrapped("立即生效，保存配置后保留；关闭记录不会删除已有数据。");
    end_config_panel();
}

void Overlay::Impl::render_runtime_settings(AppConfig& app_config) {
    begin_config_panel("runtime_panel", "运行统计");
    if (begin_form("runtime_form", 126.0f)) {
        form_row(
            "分位数窗口",
            "Runtime 用于计算滚动延迟分位数的最近成功样本数量；失败帧单独计数，不进入 P50/P95。");
        slider_int_control(
            "profile_window",
            &app_config.runtime.profile_window,
            64, 4096);
        ImGui::EndTable();
    }
    end_config_panel();
}

void Overlay::Impl::render_ui_settings(AppConfig& app_config) {
    begin_config_panel("ui_panel", "窗口与外观");
    if (begin_form("ui_form", 126.0f)) {
        form_row(
            "外观主题",
            "切换控制台浅色或深色配色；只影响界面显示，不改变 Runtime 或检测参数。");
        theme_selector("ui_theme", &app_config.ui.theme);
        form_row(
            "宽度",
            "主控制台启动时的客户区宽度；仍受最小窗口尺寸约束并可在运行时拖动缩放。");
        ImGui::InputInt("##ui_width", &app_config.ui.width);
        form_row(
            "高度",
            "主控制台启动时的客户区高度；仍受最小窗口尺寸约束并可在运行时拖动缩放。");
        ImGui::InputInt("##ui_height", &app_config.ui.height);
        form_row(
            "垂直同步",
            "控制 Overlay 交换链 Present 是否等待显示器垂直同步；不改变 Capture、Detector 或控制线程频率。");
        toggle_switch(
            "##enable_vsync", &app_config.ui.enable_vsync);
        form_row(
            "移动数据显示",
            "独立顶层只读 HUD：显示输入模型估计的水平/垂直速度、按键、最近开火估计速度与 setpos 34% 参考判定；不参与 Aim、扳机或急停许可。输入监视不可用时，Win32 后端可用 OS 按键作为仅显示回退，KMBOX/MAKCU 不启用该回退。");
        toggle_switch(
            "##movement_hud_enabled", &app_config.ui.movement_hud_enabled);
        form_row(
            "移动 HUD 横坐标 / 像素",
            "屏幕坐标，范围 -16384～16384；显示时限制在虚拟桌面范围内。HUD 点击穿透，位置在此或配置文件修改；仅在该模块启用时可见。");
        ImGui::InputInt(
            "##movement_hud_x", &app_config.ui.movement_hud_x);
        form_row(
            "移动 HUD 纵坐标 / 像素",
            "屏幕坐标，范围 -16384～16384；显示时限制在虚拟桌面范围内。修改后仅影响只读 HUD 的位置，不改变游戏输入。");
        ImGui::InputInt(
            "##movement_hud_y", &app_config.ui.movement_hud_y);
        ImGui::EndTable();
    }
    end_config_panel();
}

void Overlay::Impl::workspace_button(
        const char* label, const char* help,
        model_workspace::Action action, bool enabled,
        OverlayActions& actions) {
    ImGui::BeginDisabled(!enabled);
    if (ImGui::Button(label)) actions.workspace_action = action;
    show_help_tooltip(help);
    ImGui::EndDisabled();
}

void Overlay::Impl::workspace_status(
        const model_workspace::Snapshot& workspace,
        OverlayActions& actions) {
    // 两页共用同一个后台作业；恢复入口先于长消息和表单，且不随训练区折叠。
    if (workspace.job_operation.empty() && !workspace.job_running)
        ImGui::TextDisabled("尚未启动后台作业");
    else
        ImGui::TextWrapped("作业：%s / %s", workspace.job_operation.c_str(), workspace.job_state.c_str());
    workspace_button("取消后台作业", "请求终止当前后台作业；保留已有产物和记录用于排查，不把取消结果视为成功。", model_workspace::Action::CANCEL_JOB, workspace.job_running, actions);
    ImGui::SameLine();
    workspace_button("打开当前作业", "打开当前作业目录，查看 process.log、status.json 和本次产物；失败或取消后仍可排查。", model_workspace::Action::OPEN_JOB_DIRECTORY, !workspace.job_directory.empty(), actions);
    ImGui::SameLine();
    workspace_button("保存采集与训练设置", "保存独立模型工作区设置，不写入 Runtime 的 config.ini。", model_workspace::Action::SAVE_SETTINGS,
        !workspace.job_running && !workspace.collection.active && !workspace.collection.draining, actions);
    render_notice("job_message", workspace.job_message,
        workspace.job_state == "FAILED" ? kDanger : kMutedInk,
        workspace.job_state == "FAILED" ? kDangerSoft : kFieldSurface);
    render_notice("workspace_notice", workspace.message, kAccentStrong, kAccentSoft);
    render_notice("collection_error", workspace.collection.error, kDanger, kDangerSoft);
    if (!workspace.job_directory.empty())
        ImGui::TextWrapped("作业目录：%s", workspace.job_directory.c_str());
    if (!workspace.candidate_path.empty())
        ImGui::TextWrapped("候选模型：%s", workspace.candidate_path.c_str());
    ImGui::Separator();
}

void Overlay::Impl::render_collection(
        const RuntimeSnapshot& runtime,
        model_workspace::Settings& settings,
        const model_workspace::Snapshot& workspace,
        OverlayActions& actions) {
    using Action = model_workspace::Action;
    const auto& collection = workspace.collection;
    const bool cpu_running = runtime.state == RuntimeState::RUNNING &&
        runtime.detector_reload_state != DetectorReloadState::LOADING &&
        !runtime.d3d11_cuda_interop && !runtime.d3d11_directml_interop;
    const bool idle = !collection.active && !collection.draining && !workspace.job_running;
    workspace_status(workspace, actions);
    ImGui::BeginDisabled(!idle);
    if (begin_form("collection_settings", 160.0f)) {
        form_row("数据根目录", "本地素材和作业目录；结束采集及后台作业后可修改。路径可含中文和空格。");
        ImGui::InputText("##collection_root", &settings.root_directory);
        form_row("类别名称 / ID 顺序", "按原模型 class_id 从 0 开始填写，用英文逗号分隔。必须保留全部类别语义与顺序；不要将现有多类模型改成单类。");
        if (ImGui::InputText("##collection_classes", &settings.class_names)) settings.class_schema_confirmed = false;
        form_row("类别语义已核对", "对照原训练配置或模型说明确认每个 ID 的名称后勾选。只知道 person/head 的分组不足以确认全部类别语义。");
        ImGui::BeginDisabled(settings.schema_model_sha256.empty());
        ImGui::Checkbox("##collection_schema_confirmed", &settings.class_schema_confirmed);
        ImGui::EndDisabled();
        ImGui::EndTable();
    }
    ImGui::EndDisabled();
    const auto schema_state = model_workspace::loaded_schema_state(
        settings.schema_model_path, settings.schema_model_sha256, settings.class_names,
        settings.class_schema_confirmed, runtime.active_model_path,
        runtime.active_model_sha256, runtime.active_model_class_names);
    {
        const bool schema_ok = schema_state == model_workspace::LoadedSchemaState::MATCHED;
        ImGui::TextColored(rgba(schema_ok ? kAccentStrong : kDanger), "模型身份：%s",
            model_workspace::loaded_schema_state_text(schema_state));
        show_help_tooltip("比较采集类别确认的模型路径、SHA-256 与类别顺序是否和 Runtime 当前已加载模型一致；仅读取内存快照，不读盘。");
        if (!runtime.active_model_sha256.empty())
            ImGui::TextDisabled("已加载 SHA-256 前缀：%s", runtime.active_model_sha256.substr(0, 16).c_str());
        const bool can_sync = idle && runtime.state == RuntimeState::RUNNING &&
            runtime.detector_reload_state != DetectorReloadState::LOADING &&
            schema_state != model_workspace::LoadedSchemaState::UNAVAILABLE &&
            schema_state != model_workspace::LoadedSchemaState::NAMES_INVALID &&
            schema_state != model_workspace::LoadedSchemaState::MATCHED;
        workspace_button("同步已加载模型类别",
            "用 Runtime 当前已加载 ONNX 的路径、SHA-256 与 names 元数据一次更新类别确认并保存设置；无需停止 Runtime 或安装 Python。names 缺失或无法安全解析时不可用，需对照原训练 data.yaml 手工核对。",
            Action::SYNC_LOADED_MODEL_SCHEMA, can_sync, actions);
    }
    ImGui::TextWrapped("先启动 CPU 画面 Runtime 并核对类别。空检测不等于负样本。");
    show_help_tooltip("只在需要时保存原图。先在检测页配置 CPU 画面来源并启动 Runtime，再核对类别语义。未检测到人物的图片仍需审核，不能直接作为负样本。");
    ImGui::Spacing();
    workspace_button("开始采集", "开始新的素材会话。必须已运行 CPU 画面 Runtime、模型未在重载、类别已确认且与可读取的模型类别顺序一致，后台作业已结束。若顺序冲突，请先同步已加载模型类别。", Action::START_COLLECTION,
        idle && cpu_running && settings.class_schema_confirmed &&
            schema_state != model_workspace::LoadedSchemaState::NAMES_MISMATCH, actions);
    ImGui::SameLine();
    workspace_button(collection.paused ? "继续采集" : "暂停采集", "暂停时不接收新素材；继续使用当前会话。", collection.paused ? Action::RESUME_COLLECTION : Action::PAUSE_COLLECTION,
        collection.active && !workspace.job_running && (collection.paused ? cpu_running : true), actions);
    ImGui::SameLine();
    workspace_button("结束采集", "立即停止接收新素材，后台完成已排队写入；收尾期间仍可操作界面，不停止 Runtime。", Action::STOP_COLLECTION, collection.active, actions);
    workspace_button("标记下一帧", "请求保存下一张有效 CPU 帧，可绕过自动质量与生存状态筛选以诊断；仍须通过已启用的来源焦点检查，不发送键鼠输入，仍受有界缓存和队列约束。", Action::MARK_SAMPLE,
        collection.active && !collection.paused && cpu_running, actions);
    ImGui::SameLine();
    workspace_button("打开数据目录", "打开配置的原始素材根目录，查看采集会话与图片。后台作业和导出结果请使用本页顶部的打开当前作业。", Action::OPEN_DATA_DIRECTORY, !settings.root_directory.empty(), actions);
    ImGui::TextWrapped("持续采集无总量上限；写盘失败会暂停并报错。");
    show_help_tooltip("持续采集不设数量或累计磁盘配额；结束采集前持续保存候选，实际写盘失败会暂停并显示错误。");
    ImGui::TextWrapped("状态：%s%s", collection.draining ? "正在完成写入" : collection.active ? "采集中" : "未采集",
        collection.active && collection.paused ? "（已暂停）" : "");
    ImGui::Text("保存 %llu   排队 %llu   丢弃 %llu   去重 %llu",
        static_cast<unsigned long long>(collection.saved), static_cast<unsigned long long>(collection.queued),
        static_cast<unsigned long long>(collection.dropped), static_cast<unsigned long long>(collection.duplicates));
    ImGui::Text("自动筛除 %llu", static_cast<unsigned long long>(collection.filtered));
    show_help_tooltip("自动策略跳过的候选，包括非探索时的空检测、无效生存上下文及严格近黑/近白画面；与队列丢弃、去重分别计数。不能保证排除所有菜单或评分板。");
    ImGui::Text("已写入 %.2f MiB", static_cast<double>(collection.bytes) / (1024.0 * 1024.0));
    const auto session_utf8 = collection.session_directory.u8string();
    ImGui::TextWrapped("当前会话：%s", reinterpret_cast<const char*>(session_utf8.c_str()));
    ImGui::Separator();
    if (ImGui::CollapsingHeader("采集策略")) {
        ImGui::BeginDisabled(!idle);
        if (begin_form("collection_strategy", 160.0f)) {
            form_row("候选间隔 / ms", "按需检查候选画面的最小时间间隔；近重复画面仍会被过滤，不代表定时必存。");
            ImGui::InputInt("##collection_interval", &settings.interval_ms);
            form_row("探索间隔 / ms", "为模型完全漏检的画面保留有限探索机会；无框图片仍是待审核样本，不能自动确认负样本。");
            ImGui::InputInt("##collection_exploration", &settings.exploration_interval_ms);
            ImGui::EndTable();
        }
        ImGui::EndDisabled();
    }
    if (ImGui::CollapsingHeader("自动整理与批量审核", ImGuiTreeNodeFlags_DefaultOpen)) {
        const bool review_idle = idle && runtime.state == RuntimeState::STOPPED;
        ImGui::TextWrapped("已有预览可随时打开；停止 Runtime 后整理、选择文件和导入。");
        show_help_tooltip("先自动整理重复图与疑难图，再批量看图确认。打开已生成预览无需停止 Runtime、采集或后台作业，不影响原始图片和自动标注。");
        workspace_button("自动整理并生成预览", "离线检查完整性、归组重复图并排列疑难样本，生成本地带框预览；不自动判定负样本、不启动训练。可使用训练页指定的离线预标注作对比。", Action::CURATE_REVIEW,
            review_idle && settings.class_schema_confirmed, actions);
        ImGui::SameLine();
        workspace_button("打开批量预览", "在浏览器打开本地审核页，支持筛选、多选、批量确认与少量改框。完成后导出审核结果JSON；关闭前先导出草稿。", Action::OPEN_REVIEW,
            !settings.review_preview_path.empty(), actions);
        workspace_button("选择审核结果文件", "选择浏览器下载的review-decisions.json，或已有外部审核review.json；选择本身不会导入。", Action::PICK_REVIEW_MANIFEST,
            review_idle, actions);
        ImGui::SameLine();
        workspace_button("导入审核结果", "校验图片身份、类别、正负状态和审核版本后追加审核记录；旧图原始标注不覆盖，只有已明确审核的结果进入训练导出。", Action::IMPORT_LABELS,
            review_idle && settings.class_schema_confirmed && !settings.review_manifest.empty(), actions);
        ImGui::TextWrapped("已选审核文件：%s", settings.review_manifest.c_str());
        workspace_button("取消整理作业", "请求当前后台作业取消，原始图片和已有审核结果保持；不停止或启动Runtime。", Action::CANCEL_JOB,
            workspace.job_running, actions);
    }
    ImGui::Separator();
}

void Overlay::Impl::render_training(
        const RuntimeSnapshot& runtime,
        model_workspace::Settings& settings,
        const model_workspace::Snapshot& workspace,
        OverlayActions& actions) {
    using Action = model_workspace::Action;
    const bool idle = !workspace.job_running && !workspace.collection.active && !workspace.collection.draining;
    const bool stopped = runtime.state == RuntimeState::STOPPED;
    workspace_status(workspace, actions);
    if (workspace.collection.draining)
        ImGui::TextWrapped("素材正在完成写入，请等待采集收尾后再运行数据或训练作业。");
    ImGui::TextWrapped("审核 → 导出数据集 → 训练 → 评估。未审核、失败、未知样本不能当负样本。");
    show_help_tooltip("流程：检查素材 → 自动预标注 → 采集页批量审核 / CVAT → 导入标签 → 导出数据集 → 训练 → 评估候选。未审核、失败、未知样本不能作为空标签训练。");
    ImGui::TextWrapped("环境检查：%s", workspace.environment_ready ? "已通过检查" : "未就绪 / 待检查");
    ImGui::TextWrapped("%s", workspace.environment_message.c_str());
    ImGui::TextWrapped("PT 检查：%s", workspace.weights_ready ? "已通过检查" : "未就绪 / 待检查");
    ImGui::TextWrapped("%s", workspace.weights_message.c_str());
    if (ImGui::CollapsingHeader("训练环境", workspace.environment_ready && workspace.weights_ready
            ? ImGuiTreeNodeFlags_None : ImGuiTreeNodeFlags_DefaultOpen)) {
        ImGui::BeginDisabled(!idle);
        if (begin_form("training_environment", 156.0f)) {
            form_row("基础 Python", "填写用于创建独立训练环境的 Python 可执行文件完整路径；安装流程不会修改该基础环境。");
            ImGui::InputText("##training_base_python", &settings.base_python_executable);
            form_row("专用环境根目录", "安装或修复时在此目录内创建新的独立环境，保留旧环境；需要可写磁盘空间和联网下载依赖。");
            ImGui::InputText("##training_environment_root", &settings.environment_root);
            form_row("训练 Python", "当前执行训练作业的解释器。安装成功后切换为专用环境中的 Python；也可填写已有环境后点击检查环境验证依赖。");
            ImGui::InputText("##training_python", &settings.python_executable);
            form_row("可训练权重 / .pt", "填写来源明确的 PyTorch .pt 权重。用于训练初始化与 PT 检查；现有 ONNX 不能当作 .pt 恢复训练。修改路径后需重新确认来源。");
            if (ImGui::InputText("##training_weights", &settings.weights_path)) settings.trusted_weights = false;
            form_row("确认 PT 来源可信", "仅对你信任的权重勾选；PT 加载可能执行序列化内容。此确认不代表类别兼容或训练通过，检查 PT 无需先确认采集类别。");
            ImGui::Checkbox("##training_trusted_weights", &settings.trusted_weights);
            ImGui::EndTable();
        }
        ImGui::EndDisabled();
        workspace_button("检查环境", "停止 Runtime 后检查当前训练 Python 与依赖，结果显示在下方；检查或合成验证成功不代表真实数据训练成功。", Action::ENV_CHECK,
            idle && stopped, actions);
        ImGui::SameLine();
        workspace_button("安装 / 修复环境", "将联网下载训练依赖，在专用环境根目录创建新的独立环境并保留旧环境；需要 Runtime 停止且没有采集或后台作业。", Action::ENV_INSTALL,
            idle && stopped, actions);
        ImGui::SameLine();
        const auto& weights = settings.weights_path;
        const bool pt_selected = weights.size() >= 3 && weights[weights.size() - 3] == '.' &&
            (weights[weights.size() - 2] == 'p' || weights[weights.size() - 2] == 'P') &&
            (weights.back() == 't' || weights.back() == 'T');
        workspace_button("检查 PT", "加载可训练权重字段中已确认来源的 .pt，检查可加载性与模型信息；不要求采集类别已确认，不启动真实训练或设备。", Action::PT_CHECK,
            idle && stopped && settings.trusted_weights && pt_selected, actions);
    }
    ImGui::BeginDisabled(!idle);
    if (begin_form("training_tools", 156.0f)) {
        form_row("工具脚本", "填写仓库提供的模型数据流程 Python 脚本完整路径；后台作业通过该脚本执行，并在作业目录记录状态。");
        ImGui::InputText("##training_script", &settings.script_path);
        form_row("数据根目录", "与采集页共享的素材根目录；检查与预标注从这里读取素材。");
        ImGui::InputText("##training_root", &settings.root_directory);
        form_row("数据集目录", "填写导出的版本目录，目录内必须包含 data.yaml、dataset.json 和 dataset_identity.json；不要填写 YAML 文件本身。训练和评估校验已冻结的分组划分。");
        ImGui::InputText("##training_dataset", &settings.dataset_path);
        form_row("评估 / 预标注模型", "填写用于预标注或评估的 .onnx / .pt 完整路径；类别顺序必须兼容。检查素材可读取 ONNX metadata；只有评估通过兼容检查的 ONNX 可导入候选。");
        ImGui::InputText("##training_model", &settings.model_path);
        form_row("预标注结果 / JSON", "自动预标注成功后回填 prelabels.json；导出审核包使用该文件。可清空以采用采集时的原始预测框，已有人工审核标签优先。");
        ImGui::InputText("##training_prelabels", &settings.prelabels_path);
        form_row("审核清单 / JSON", "填写外部审核完成的 review.json 路径。顶层填写 reviewer；逐图 state 设为 VERIFIED_POSITIVE、VERIFIED_NEGATIVE 或 EXCLUDED。补全所有框；缺失标签不能当作负样本。");
        ImGui::InputText("##training_review", &settings.review_manifest);
        ImGui::EndTable();
    }
    ImGui::EndDisabled();
    if (ImGui::CollapsingHeader("1. 数据准备与审核", ImGuiTreeNodeFlags_DefaultOpen)) {
        workspace_button("检查素材", "停止 Runtime 后检查素材并读取待评估模型的 ONNX metadata，帮助核对原始类别语义；无需先勾选类别确认。结果见作业目录的检查报告。", Action::INSPECT_DATA, idle && stopped, actions);
        ImGui::SameLine();
        workspace_button("自动预标注", "用评估 / 预标注模型字段中的 ONNX 或 .pt 生成待审核框；结果回填预标注结果路径，导出审核包继续使用。模型结果不直接成为已确认训练标签。", Action::PRELABEL, idle && stopped, actions);
        workspace_button("导出审核包", "导出图片与预标注，在 CVAT / 外部编辑器审核整张图的所有目标，将 YOLO 标签放回对应路径。review.json 顶层填写 reviewer，逐图 state 设 VERIFIED_POSITIVE / VERIFIED_NEGATIVE / EXCLUDED；缺失标签不能确认为负样本。", Action::EXPORT_REVIEW, idle && stopped, actions);
        ImGui::SameLine();
        workspace_button("导入审核标签", "读取审核清单路径中的 review.json 和对应标签；必须填写 reviewer 与逐图明确状态。未知、失败、缺失标签不视为空标注。", Action::IMPORT_LABELS, idle && stopped && !settings.review_manifest.empty(), actions);
        workspace_button("导出训练数据集", "只导出已审核正样本和显式确认的负样本，按会话分组留出验证数据；采集期间禁止导出。完成后把生成的版本目录填入数据集目录。", Action::EXPORT_DATASET, idle && stopped, actions);
    }
    if (ImGui::CollapsingHeader("2. 离线训练", ImGuiTreeNodeFlags_DefaultOpen)) {
        ImGui::BeginDisabled(!idle);
        if (begin_form("training_parameters", 156.0f)) {
            form_row("恢复未完成训练", "勾选后权重须为本工具未完成作业的 last.pt，数据版本、总轮数和输入尺寸保持原值；恢复优化器及epoch到新目录，保留原作业。更换数据请取消勾选，作为新的微调实验。");
            ImGui::Checkbox("##training_resume", &settings.resume_training);
            form_row("训练轮数", "完整遍历训练集的最大轮数；建议先用小规模已审核数据验证流程，再比较固定评估集。");
            ImGui::InputInt("##training_epochs", &settings.epochs);
            form_row("输入尺寸 / px", "训练输入边长，须与候选模型导出和 Runtime 输入契约相容；修改后需重新评估延迟与准确率。");
            ImGui::InputInt("##training_imgsz", &settings.image_size);
            form_row("批量大小 / 张", "一次训练迭代的图像数量；更大批量会减少每轮更新次数，需重新评估训练轮数。显存不足时减小并重新开始，不会自动修改正在执行的作业。");
            ImGui::InputInt("##training_batch", &settings.batch_size);
            form_row("数据加载进程", "0–8；0为主进程同步加载，增加可提前解码与增强图片，但会占用更多内存。按实测耗时选择，恢复训练须保持原值；仅在新作业生效。");
            ImGui::InputInt("##training_workers", &settings.loader_workers);
            form_row("训练设备", "填写 GPU 编号（例如 0）或 cpu。训练需先停止 Runtime，避免占用检测资源。");
            ImGui::InputText("##training_device", &settings.device);
            ImGui::EndTable();
        }
        ImGui::EndDisabled();
        workspace_button("开始训练", "使用已填写的 .pt 和数据集版本目录启动离线训练；必须停止 Runtime、结束采集且没有其他作业。不会自动替换生产模型。", Action::TRAIN,
            idle && stopped && settings.trusted_weights && !settings.weights_path.empty() && !settings.dataset_path.empty(), actions);
    }
    if (ImGui::CollapsingHeader("3. 评估与候选模型", ImGuiTreeNodeFlags_DefaultOpen)) {
        workspace_button("评估模型", "在固定验证数据上评估待评估模型；读取精确率、召回及误报报告，不能仅凭训练损失认定提升。", Action::EVALUATE,
            idle && stopped && !settings.model_path.empty() && !settings.dataset_path.empty(), actions);
        ImGui::SameLine();
        workspace_button("导入候选模型", "校验并登记评估后的候选模型；不自动重载 Runtime，不表示真实闭环验收通过。", Action::IMPORT_CANDIDATE,
            idle && stopped && workspace.job_operation == "evaluate" && workspace.job_state == "SUCCEEDED", actions);
        workspace_button("打开数据目录", "打开原始素材根目录查看采集会话和图片；此目录与后台作业目录不同。", Action::OPEN_DATA_DIRECTORY, !settings.root_directory.empty(), actions);
    }
}

void Overlay::Impl::render_workspace(
        const RuntimeSnapshot& snapshot,
        const std::shared_ptr<const RuntimePreviewFrame>& preview,
        const OverlayModelCatalog& model_catalog,
        const OverlayBackendCatalog& backend_catalog,
        AppConfig& app_config,
        model_workspace::Settings& workspace_settings,
        const model_workspace::Snapshot& workspace_snapshot,
        const std::string& app_message,
        OverlayActions& actions,
        const debug_session::Snapshot* debug_snapshot,
        const SessionArchiveStatus* archive_status) {
    const bool can_edit = editable(snapshot) && !(debug_snapshot && debug_snapshot->busy);
    const bool can_save = can_edit ||
        (active_page == WorkspacePage::DETECTION &&
         snapshot.state == RuntimeState::RUNNING &&
         snapshot.detector_reload_state !=
             DetectorReloadState::LOADING);
    const WorkspacePage capture_page = hotkey_binding_target == HotkeyBindingTarget::DEBUG_TEST
        ? WorkspacePage::DEBUG :
        (hotkey_binding_target == HotkeyBindingTarget::AUTO_STOP || hotkey_binding_target == HotkeyBindingTarget::AUTO_STOP_RELEASE || hotkey_binding_target == HotkeyBindingTarget::TRIGGER)
            ? WorkspacePage::AUXILIARY : WorkspacePage::SETTINGS;
    if (hotkey_capture_state.active &&
        (active_page != capture_page || !can_edit || show_log_panel)) {
        hotkey_capture_state = {};
        hotkey_binding_target = HotkeyBindingTarget::NONE;
        hotkey_capture_message.clear();
    }
    ImGui::PushStyleColor(ImGuiCol_ChildBg, rgba(kSurface));
    ImGui::PushStyleVar(
        ImGuiStyleVar_WindowPadding, ImVec2(28.0f, 16.0f));
    ImGui::BeginChild(
        "content", ImVec2(0.0f, 0.0f),
        ImGuiChildFlags_AlwaysUseWindowPadding);

    render_page_heading(can_save, actions);
    render_notice(
        "app_notice", app_message, kAccentStrong, kAccentSoft);
    render_notice(
        "runtime_error", snapshot.last_error, kDanger, kDangerSoft);
    render_notice(
        "gsi_error", snapshot.gsi_error, kWarning, kWarningSoft);
    render_notice(
        "detector_reload_error", snapshot.detector_reload_error,
        kDanger, kDangerSoft);

    if (archive_status) {
        ImGui::BeginDisabled(!app_config.runtime.diagnostics_enabled || !archive_status->active);
        if (ImGui::Button("标记异常")) actions.anomaly_mark_requested = true;
        show_help_tooltip(app_config.runtime.diagnostics_enabled
            ? "标记当前时刻，关联前后各30秒的数据；默认快捷键F9。需要正在记录，不改变武装或发送输入。"
            : "详细运行记录已关闭；可在设置页开启后再标记异常。");
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (!app_config.runtime.diagnostics_enabled) ImGui::TextDisabled("详细运行记录已关闭");
        else ImGui::TextWrapped("归档%s | 已保存 %llu 段 / %llu 帧 | 标记 %llu",
            archive_status->active ? "进行中" : "已停止",
            static_cast<unsigned long long>(archive_status->written_segments),
            static_cast<unsigned long long>(archive_status->written_samples),
            static_cast<unsigned long long>(archive_status->marker_count));
        if (archive_status->dropped_samples || archive_status->trigger_events_dropped || archive_status->dropped_batches) {
            ImGui::TextColored(rgba(kDanger), "归档缺口：帧 %llu，事件 %llu，批次 %llu",
                static_cast<unsigned long long>(archive_status->dropped_samples),
                static_cast<unsigned long long>(archive_status->trigger_events_dropped),
                static_cast<unsigned long long>(archive_status->dropped_batches));
        }
        render_notice("archive_error", archive_status->last_error, kDanger, kDangerSoft);
    }

    if (show_log_panel) {
        render_log_panel();
    } else {
        switch (active_page) {
            case WorkspacePage::OVERVIEW:
                render_overview(snapshot, archive_status);
                break;
            case WorkspacePage::DETECTION:
                render_detection_config(
                    snapshot, preview, model_catalog, backend_catalog,
                    app_config, can_edit, actions);
                break;
            case WorkspacePage::AIM:
                render_aim_config(snapshot, app_config, can_edit);
                break;
            case WorkspacePage::AUXILIARY:
                render_auxiliary_config(snapshot, app_config, can_edit, actions);
                break;
            case WorkspacePage::COLLECTION:
                render_collection(snapshot, workspace_settings, workspace_snapshot, actions);
                break;
            case WorkspacePage::TRAINING:
                render_training(snapshot, workspace_settings, workspace_snapshot, actions);
                break;
            case WorkspacePage::DEBUG:
                render_debug(snapshot, app_config, can_edit, actions, debug_snapshot);
                break;
            case WorkspacePage::SETTINGS:
                // 记录与日志可实时切换，放在设置首屏，不进入设备参数编辑锁。
                render_log_settings(app_config, actions);
                ImGui::Dummy(ImVec2(0.0f, 8.0f));
                recoil_panel.render_connections(app_config, can_edit);
                render_input_config(
                    snapshot, app_config, can_edit, actions);
                ImGui::Dummy(ImVec2(0.0f, 12.0f));
                render_settings(app_config, can_edit);
                break;
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
}
