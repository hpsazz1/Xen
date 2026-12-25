#include "overlay/overlay_impl_internal.h"
#include "overlay/model_selector_internal.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <iterator>
#include <vector>

#include <misc/cpp/imgui_stdlib.h>

using namespace overlay::detail;

void Overlay::Impl::begin_config_panel(const char* id, const char* title) {
    ImGui::PushFont(small_font);
    ImGui::TextColored(rgba(kFaintInk), "%s", title);
    ImGui::PopFont();
    ImGui::Dummy(ImVec2(0.0f, 3.0f));
    // 参数卡片随内容增长，滚轮只需操作外层页面；列表/历史图仍保留独立视口。
    begin_surface(id, ImVec2(0.0f, 0.0f), ImGuiChildFlags_AutoResizeY);
}

void Overlay::Impl::end_config_panel() {
    end_surface();
}

void Overlay::Impl::render_capture_geometry_panel(
        const RuntimeSnapshot& snapshot) {
    begin_config_panel("capture_geometry_panel", "坐标契约");
    if (ImGui::BeginTable(
            "capture_geometry", 2,
            ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn(
            "项目", ImGuiTableColumnFlags_WidthStretch, 0.8f);
        ImGui::TableSetupColumn(
            "数值", ImGuiTableColumnFlags_WidthStretch, 1.2f);
#define XEN_GEOMETRY_ROW(label, format, ...) \
        ImGui::TableNextRow(ImGuiTableRowFlags_None, 24.0f); \
        ImGui::TableSetColumnIndex(0); \
        ImGui::TextColored(rgba(kMutedInk), "%s", label); \
        ImGui::TableSetColumnIndex(1); \
        ImGui::Text(format, __VA_ARGS__)
        XEN_GEOMETRY_ROW(
            "编码画面", "%d x %d",
            snapshot.encoded_width, snapshot.encoded_height);
        XEN_GEOMETRY_ROW(
            "主机 FOV", "%d x %d",
            snapshot.source_width, snapshot.source_height);
        XEN_GEOMETRY_ROW(
            "主机 ROI", "%.1f, %.1f / %d x %d",
            snapshot.capture_roi_x, snapshot.capture_roi_y,
            snapshot.capture_roi_width, snapshot.capture_roi_height);
        XEN_GEOMETRY_ROW(
            "主机像素比例", "%.3f x %.3f",
            snapshot.source_pixels_per_pixel_x,
            snapshot.source_pixels_per_pixel_y);
#undef XEN_GEOMETRY_ROW
        ImGui::EndTable();
    }
    end_config_panel();
}

void Overlay::Impl::render_roi_preview(
        const RuntimeSnapshot& snapshot,
        const std::shared_ptr<const RuntimePreviewFrame>& preview) {
    const float maximum_width =
        std::max(1.0f, ImGui::GetContentRegionAvail().x - 26.0f);
    const auto display = preview
        ? fit_preview_size(
            preview->width, preview->height, maximum_width, 320.0f)
        : PreviewSize{};
    const bool has_image = preview_requested && preview &&
                           display.width > 0.0f &&
                           display.height > 0.0f;
    begin_config_panel(
        "roi_preview_panel", "实时 ROI 诊断");

    const bool preview_supported =
        !snapshot.d3d11_cuda_interop &&
        !snapshot.d3d11_directml_interop;
    if (!preview_supported) {
        preview_requested = false;
        detached_preview_requested = false;
    }
    if (ImGui::BeginTable(
            "roi_preview_header", 3,
            ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn(
            "状态", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn(
            "页面", ImGuiTableColumnFlags_WidthFixed, 58.0f);
        ImGui::TableSetupColumn(
            "置顶", ImGuiTableColumnFlags_WidthFixed, 58.0f);
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        ImGui::TextUnformatted("同帧图像、检测框与 Aim 目标");
        ImGui::TextColored(
            rgba(kFaintInk), "最长边 512 / 最高 10 FPS / 三槽最新帧");
        ImGui::TableSetColumnIndex(1);
        ImGui::TextColored(rgba(kFaintInk), "页面");
        ImGui::BeginDisabled(!preview_supported);
        toggle_switch("##roi_preview_enabled", &preview_requested);
        show_help_tooltip(
            "在检测页显示同帧 ROI 图像、检测框和 Aim 目标；关闭后若无独立窗口，Runtime 停止预览颜色转换与复制。");
        ImGui::EndDisabled();
        ImGui::TableSetColumnIndex(2);
        ImGui::TextColored(rgba(kFaintInk), "置顶");
        ImGui::BeginDisabled(!preview_supported);
        toggle_switch(
            "##detached_preview_enabled",
            &detached_preview_requested);
        show_help_tooltip(
            "打开独立置顶检测预览窗口；切换主控制台页面后仍保持订阅，关闭独立窗口不会退出 Xen。");
        ImGui::EndDisabled();
        ImGui::EndTable();
    }

    if (!preview_supported) {
        ImGui::TextColored(
            rgba(kWarning),
            "GPU 互操作会话不执行 CPU 预览回读，实时画面不可用。");
        end_config_panel();
        return;
    }

    if (!preview_requested) {
        ImGui::TextColored(
            rgba(kMutedInk),
            detached_preview_requested
                ? "页面预览已关闭，独立置顶窗口继续显示。"
                : "预览已关闭，Runtime 不执行颜色转换或图像复制。");
        end_config_panel();
        return;
    }
    if (!snapshot.preview_enabled) {
        ImGui::TextColored(rgba(kWarning), "预览通道切换中。");
        end_config_panel();
        return;
    }
    if (!has_image) {
        // Runtime 会话可能从序号 1 重新开始；无图像阶段清除上传序号，
        // 防止新会话首帧与旧序号相同时跳过纹理更新。
        preview_uploaded_sequence = 0;
        ImGui::TextColored(
            rgba(kMutedInk),
            snapshot.state == RuntimeState::RUNNING
                ? "等待下一帧 ROI 预览。"
                : "Runtime 未运行，启动后将发布新会话首帧。");
        end_config_panel();
        return;
    }
    if (!upload_preview(preview)) {
        ImGui::TextColored(rgba(kDanger), "D3D11 预览纹理上传失败。");
        end_config_panel();
        return;
    }

    const ImTextureID texture_id = static_cast<ImTextureID>(
        reinterpret_cast<std::uintptr_t>(preview_srv.Get()));
    ImGui::Image(
        ImTextureRef(texture_id), ImVec2(display.width, display.height));
    const ImVec2 image_min = ImGui::GetItemRectMin();
    ImDrawList* draw_list = ImGui::GetWindowDrawList();
    const float display_scale_x =
        display.width / static_cast<float>(preview->width);
    const float display_scale_y =
        display.height / static_cast<float>(preview->height);
    const float coordinate_scale_x =
        preview->scale_x * display_scale_x;
    const float coordinate_scale_y =
        preview->scale_y * display_scale_y;

    const std::size_t detection_count = std::min(
        preview->detection_count, preview->detections.size());
    for (std::size_t index = 0; index < detection_count; ++index) {
        const Detection& detection = preview->detections[index];
        const auto role = classify_detection_role(
            detection.class_id, person_class_ids, head_class_ids);
        const auto rectangle = map_preview_rect(
            detection.x1, detection.y1, detection.x2, detection.y2,
            coordinate_scale_x, coordinate_scale_y,
            display.width, display.height);
        if (rectangle.x2 - rectangle.x1 < 1.0f ||
            rectangle.y2 - rectangle.y1 < 1.0f) {
            continue;
        }
        const ImVec2 minimum(
            image_min.x + rectangle.x1, image_min.y + rectangle.y1);
        const ImVec2 maximum(
            image_min.x + rectangle.x2, image_min.y + rectangle.y2);
        const ImU32 color = ImGui::GetColorU32(
            role == DetectionRole::HEAD
                ? raw_rgba(0xf5b942)
                : role == DetectionRole::PERSON
                    ? raw_rgba(0x42bebf)
                    : rgba(kAccent));
        draw_list->AddRect(minimum, maximum, color, 0.0f, 0, 1.5f);
    }

    constexpr std::size_t kMaximumLabelRows = 8;
    const std::size_t label_count = std::min(
        detection_count, kMaximumLabelRows);
    if (label_count > 0) {
        float panel_width = 0.0f;
        std::array<std::array<char, 48>, kMaximumLabelRows> labels{};
        for (std::size_t index = 0; index < label_count; ++index) {
            const Detection& detection = preview->detections[index];
            const auto role = classify_detection_role(
                detection.class_id, person_class_ids, head_class_ids);
            const char* role_name =
                role == DetectionRole::HEAD
                    ? "头部"
                    : role == DetectionRole::PERSON
                        ? "身体"
                        : "类别";
            std::snprintf(
                labels[index].data(), labels[index].size(),
                "%s C%d  %.1f%%", role_name, detection.class_id,
                std::clamp(detection.confidence, 0.0f, 1.0f) * 100.0f);
            panel_width = std::max(
                panel_width,
                ImGui::CalcTextSize(labels[index].data()).x);
        }
        const float row_height = ImGui::GetTextLineHeight() + 4.0f;
        const ImVec2 panel_min(image_min.x + 6.0f, image_min.y + 6.0f);
        const ImVec2 panel_max(
            std::min(
                image_min.x + display.width - 6.0f,
                panel_min.x + panel_width + 12.0f),
            std::min(
                image_min.y + display.height - 6.0f,
                panel_min.y + row_height * static_cast<float>(label_count) +
                    4.0f));
        draw_list->AddRectFilled(
            panel_min, panel_max,
            ImGui::GetColorU32(raw_rgba(0x101010, 0.82f)), 2.0f);
        for (std::size_t index = 0; index < label_count; ++index) {
            const Detection& detection = preview->detections[index];
            const auto role = classify_detection_role(
                detection.class_id, person_class_ids, head_class_ids);
            const ImU32 color = ImGui::GetColorU32(
                role == DetectionRole::HEAD
                    ? raw_rgba(0xf5b942)
                    : role == DetectionRole::PERSON
                        ? raw_rgba(0x42bebf)
                        : rgba(kAccent));
            draw_list->AddText(
                ImVec2(
                    panel_min.x + 6.0f,
                    panel_min.y + 2.0f +
                        static_cast<float>(index) * row_height),
                color, labels[index].data());
        }
    }

    const auto crosshair = map_preview_point(
        preview->control_center_x, preview->control_center_y,
        coordinate_scale_x, coordinate_scale_y);
    if (crosshair.x >= 0.0f && crosshair.x <= display.width &&
        crosshair.y >= 0.0f && crosshair.y <= display.height) {
        const ImVec2 center(
            image_min.x + crosshair.x, image_min.y + crosshair.y);
        const ImU32 color = ImGui::GetColorU32(
            preview->aim_range_locked
                ? (preview->aim_range_allows_control
                    ? rgba(kSuccess) : rgba(kWarning))
                : rgba(kAccent));
        const float range_radius = preview->aim_active_range_radius *
            std::min(coordinate_scale_x, coordinate_scale_y);
        if (range_radius > 0.0f) {
            draw_list->AddCircle(
                center, range_radius, color, 64, 1.5f);
        }
        draw_list->AddLine(
            ImVec2(center.x - 8.0f, center.y),
            ImVec2(center.x + 8.0f, center.y), color, 1.5f);
        draw_list->AddLine(
            ImVec2(center.x, center.y - 8.0f),
            ImVec2(center.x, center.y + 8.0f), color, 1.5f);
    }

    if (preview->has_target) {
        const AimTargetSnapshot& target = preview->target;
        const auto rectangle = map_preview_rect(
            target.x1, target.y1, target.x2, target.y2,
            coordinate_scale_x, coordinate_scale_y,
            display.width, display.height);
        const ImU32 target_color = ImGui::GetColorU32(
            target.predicted ? rgba(kWarning) : rgba(kSuccess));
        draw_list->AddRect(
            ImVec2(image_min.x + rectangle.x1,
                   image_min.y + rectangle.y1),
            ImVec2(image_min.x + rectangle.x2,
                   image_min.y + rectangle.y2),
            target_color, 0.0f, 0, 3.0f);
        const auto aim_point = map_preview_point(
            target.base_aim_x, target.base_aim_y,
            coordinate_scale_x, coordinate_scale_y);
        if (aim_point.x >= 0.0f && aim_point.x <= display.width &&
            aim_point.y >= 0.0f && aim_point.y <= display.height) {
            const ImVec2 point(
                image_min.x + aim_point.x, image_min.y + aim_point.y);
            const ImU32 base_color = ImGui::GetColorU32(rgba(kSuccess));
            draw_list->AddCircleFilled(point, 3.5f, base_color);
            draw_list->AddCircle(point, 7.0f, base_color, 16, 1.5f);
        }
        if (target.lead_active) {
            const auto prediction_point = map_preview_point(
                target.prediction_aim_x, target.prediction_aim_y,
                coordinate_scale_x, coordinate_scale_y);
            if (prediction_point.x >= 0.0f && prediction_point.x <= display.width &&
                prediction_point.y >= 0.0f && prediction_point.y <= display.height) {
                const ImVec2 point(
                    image_min.x + prediction_point.x,
                    image_min.y + prediction_point.y);
                draw_list->AddCircleFilled(point, 4.5f, target_color);
                draw_list->AddCircle(point, 8.0f, target_color, 16, 1.5f);
            }
        }
    }

    ImGui::PushFont(small_font);
    ImGui::TextColored(
        rgba(kFaintInk),
        "帧 %llu  /  ROI %d x %d -> %d x %d  /  样本 %llu  丢弃 %llu",
        static_cast<unsigned long long>(preview->sequence),
        preview->roi_width, preview->roi_height,
        preview->width, preview->height,
        static_cast<unsigned long long>(snapshot.preview_sampled_frames),
        static_cast<unsigned long long>(snapshot.preview_dropped_frames));
    ImGui::TextColored(
        rgba(kFaintInk), "Detector %s  /  Aim %s  /  目标 %s",
        DetectionStatusName(preview->detection_status),
        AimStatusName(preview->aim_status),
        preview->has_target
            ? (preview->target.predicted
                ? "预测"
                : track_state_label(preview->target.state))
            : "无");
    ImGui::TextColored(
        rgba(kFaintInk), "范围 %.1f px  /  %s  /  控制 %s",
        preview->aim_active_range_radius,
        preview->aim_range_locked ? "动态锁定" : "搜索",
        preview->aim_range_allows_control ? "范围内" : "范围外");
    if (preview->has_target) {
        ImGui::TextColored(
            rgba(kFaintInk), "轨迹 %llu  /  置信度 %.1f%%  /  基础 %.1f, %.1f  /  预测 %.1f, %.1f",
            static_cast<unsigned long long>(preview->target.track_id),
            std::clamp(preview->target.confidence, 0.0f, 1.0f) *
                100.0f,
            preview->target.base_aim_x, preview->target.base_aim_y,
            preview->target.prediction_aim_x, preview->target.prediction_aim_y);
    }
    ImGui::PopFont();
    end_config_panel();
}

void Overlay::Impl::render_detection_config(
        const RuntimeSnapshot& snapshot,
        const std::shared_ptr<const RuntimePreviewFrame>& preview,
        const OverlayModelCatalog& model_catalog,
        const OverlayBackendCatalog& backend_catalog,
        AppConfig& app_config,
        bool can_edit,
        OverlayActions& actions) {
    render_roi_preview(snapshot, preview);
    ImGui::Dummy(ImVec2(0.0f, 8.0f));
    render_detector_reload_panel(snapshot, actions);
    ImGui::Dummy(ImVec2(0.0f, 8.0f));
    const bool detector_editable =
        (can_edit || snapshot.state == RuntimeState::RUNNING) &&
        snapshot.detector_reload_state != DetectorReloadState::LOADING;
    const bool two_columns =
        ImGui::GetContentRegionAvail().x >= 650.0f;
    if (two_columns && ImGui::BeginTable(
            "detector_columns", 2,
            ImGuiTableFlags_SizingStretchSame)) {
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        ImGui::BeginDisabled(!detector_editable);
        render_detector_form(
            app_config, model_catalog, backend_catalog, actions);
        ImGui::EndDisabled();
        ImGui::TableSetColumnIndex(1);
        ImGui::BeginDisabled(!can_edit);
        render_capture_form(app_config);
        ImGui::EndDisabled();
        ImGui::EndTable();
    } else {
        ImGui::BeginDisabled(!detector_editable);
        render_detector_form(
            app_config, model_catalog, backend_catalog, actions);
        ImGui::EndDisabled();
        ImGui::Dummy(ImVec2(0.0f, 8.0f));
        ImGui::BeginDisabled(!can_edit);
        render_capture_form(app_config);
        ImGui::EndDisabled();
    }
    ImGui::Dummy(ImVec2(0.0f, 8.0f));
    ImGui::BeginDisabled(!detector_editable);
    render_detector_tuning(app_config);
    ImGui::EndDisabled();
    ImGui::Dummy(ImVec2(0.0f, 8.0f));
    render_capture_geometry_panel(snapshot);
}

void Overlay::Impl::render_detector_reload_panel(
        const RuntimeSnapshot& snapshot, OverlayActions& actions) {
    begin_config_panel("detector_reload_panel", "运行模型");
    if (ImGui::BeginTable(
            "detector_reload", 2,
            ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn(
            "状态", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn(
            "操作", ImGuiTableColumnFlags_WidthFixed, 112.0f);
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        status_dot_label(
            detector_reload_label(snapshot.detector_reload_state),
            detector_reload_color(snapshot.detector_reload_state));
        ImGui::SameLine(0.0f, 10.0f);
        ImGui::TextColored(
            rgba(kFaintInk), "第 %llu 代",
            static_cast<unsigned long long>(
                snapshot.detector_generation));
        const char* active_model = snapshot.active_model_path.empty()
            ? "未加载"
            : snapshot.active_model_path.c_str();
        ImGui::TextWrapped("%s", active_model);
        if (ImGui::IsItemHovered() &&
            !snapshot.active_model_path.empty()) {
            ImGui::SetTooltip("%s", snapshot.active_model_path.c_str());
        }
        ImGui::TableSetColumnIndex(1);
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 8.0f);
        ImGui::BeginDisabled(
            snapshot.state != RuntimeState::RUNNING ||
            snapshot.detector_reload_state ==
                DetectorReloadState::LOADING);
        push_primary_button();
        if (ImGui::Button("重载模型", ImVec2(104.0f, 34.0f))) {
            actions.reload_detector_requested = true;
        }
        show_help_tooltip(
            "Runtime 运行时在后台加载当前所选模型；成功后原子切换 Session，失败时旧模型继续服务。");
        pop_colored_button();
        ImGui::EndDisabled();
        ImGui::EndTable();
    }
    end_config_panel();
}

void Overlay::Impl::render_detector_form(
        AppConfig& app_config,
        const OverlayModelCatalog& model_catalog,
        const OverlayBackendCatalog& backend_catalog,
        OverlayActions& actions) {
    const bool openvino =
        app_config.detector.backend == BackendType::OPENVINO;
    begin_config_panel(
        "detector_panel", "推理");
    if (begin_form("detector_form", 126.0f)) {
        form_row(
            "模型",
            "从发布根 models 目录选择 ONNX 模型；保存配置或运行时重载前会再次校验规范路径和文件存在性。");
        constexpr float kRefreshWidth = 56.0f;
        const float model_combo_width = std::max(
            96.0f,
            ImGui::GetContentRegionAvail().x - kRefreshWidth - 8.0f);
        ImGui::SetNextItemWidth(model_combo_width);
        render_model_combo(model_catalog.model_names,
            model_catalog.directory, app_config.detector.model_path);
        if (ImGui::IsItemHovered() &&
            !model_catalog.directory.empty()) {
            ImGui::SetTooltip("%s", model_catalog.directory.c_str());
        }
        ImGui::SameLine(0.0f, 8.0f);
        if (ImGui::Button(
                "刷新", ImVec2(kRefreshWidth, 0.0f))) {
            actions.refresh_models_requested = true;
        }
        show_help_tooltip(
            "重新扫描发布根 models 目录中的常规 ONNX 文件；链接、目录穿越和目录外模型不会进入清单。");

        std::vector<const char*> backend_names;
        backend_names.reserve(backend_catalog.backends.size());
        int backend_index = -1;
        for (std::size_t index = 0;
             index < backend_catalog.backends.size(); ++index) {
            const BackendType candidate = backend_catalog.backends[index];
            switch (candidate) {
                case BackendType::CUDA: backend_names.push_back("CUDA"); break;
                case BackendType::TENSORRT:
                    backend_names.push_back("TensorRT"); break;
                case BackendType::DIRECTML:
                    backend_names.push_back("DirectML"); break;
                case BackendType::OPENVINO:
                    backend_names.push_back("OpenVINO"); break;
                case BackendType::CPU: backend_names.push_back("CPU"); break;
            }
            if (candidate == app_config.detector.backend) {
                backend_index = static_cast<int>(index);
            }
        }
        form_row(
            "推理后端",
            "选择发布清单授权的执行后端；跨 NVIDIA、DirectML 或 OpenVINO 运行时保存配置时会安全停止并重启 Worker。");
        ImGui::BeginDisabled(backend_index < 0 || backend_names.empty());
        if (ImGui::Combo(
                "##backend", &backend_index, backend_names.data(),
                static_cast<int>(backend_names.size()))) {
            app_config.detector.backend =
                backend_catalog.backends[
                    static_cast<std::size_t>(backend_index)];
        }
        ImGui::EndDisabled();

        if (openvino) {
            const char* devices[] = {"GPU", "CPU", "NPU"};
            int device = static_cast<int>(
                app_config.detector.openvino_device);
            form_row(
                "OpenVINO 设备",
                "选择 OpenVINO Execution Provider 使用的 GPU、CPU 或 NPU 设备类型；严格后端失败时不会静默回退 CPU。");
            if (ImGui::Combo(
                    "##openvino_device", &device, devices,
                    static_cast<int>(std::size(devices)))) {
                app_config.detector.openvino_device =
                    static_cast<OpenVinoDevice>(device);
                if (app_config.detector.openvino_device !=
                    OpenVinoDevice::GPU) {
                    app_config.detector.device_id = 0;
                }
            }
        }

        form_row(
            "设备索引",
            "选择 CUDA、TensorRT、DirectML 或 OpenVINO GPU 使用的设备编号；OpenVINO CPU/NPU 固定使用 0。");
        ImGui::BeginDisabled(
            openvino && app_config.detector.openvino_device !=
                OpenVinoDevice::GPU);
        ImGui::InputInt(
            "##device_id", &app_config.detector.device_id);
        ImGui::EndDisabled();
        const char* formats[] = {
            "Auto", "Channel first",
            "Anchor + objectness", "End to end"};
        int format =
            static_cast<int>(app_config.detector.output_format);
        form_row(
            "输出契约",
            "指定模型输出张量的解析方式；Auto 会按张量形状识别，明确选择可在歧义模型上固定契约。");
        if (ImGui::Combo(
                "##output_format", &format, formats,
                static_cast<int>(std::size(formats)))) {
            app_config.detector.output_format =
                static_cast<OutputFormat>(format);
        }
        form_row(
            "FP16",
            "请求后端以半精度执行可支持的算子；实际执行能力仍由所选 Provider、模型和设备决定。");
        toggle_switch(
            "##enable_fp16", &app_config.detector.enable_fp16);
        form_row(
            "CUDA Graph",
            "TensorRT 固定 shape 会话复用稳定设备地址并重放 CUDA Graph；变化输入正确性仍由正式回归门禁保证。");
        toggle_switch(
            "##enable_trt_cuda_graph",
            &app_config.detector.enable_trt_cuda_graph);
        form_row(
            "GPU 前处理",
            "在支持的 CUDA/TensorRT 路径把颜色转换、缩放和归一化放到 GPU；不支持时按显式契约失败或使用既定 CPU 路径。");
        toggle_switch(
            "##enable_gpu_preprocess",
            &app_config.detector.enable_gpu_preprocess);
        ImGui::EndTable();
    }
    end_config_panel();
}

void Overlay::Impl::render_detector_tuning(AppConfig& app_config) {
    begin_config_panel("tuning_panel", "检测参数");
    if (begin_form("tuning_form", 144.0f)) {
        form_row(
            "检测阈值",
            "过滤低于该置信度的候选框；提高可减少弱检测，降低会增加候选数量和误检风险。");
        slider_float_control(
            "conf_threshold",
            &app_config.detector.conf_threshold,
            0.01f, 1.0f, "%.2f");
        form_row(
            "NMS 阈值",
            "控制同类候选框非极大值抑制的 IoU 阈值；越低越容易合并重叠框。");
        slider_float_control(
            "nms_threshold",
            &app_config.detector.nms_threshold,
            0.01f, 1.0f, "%.2f");
        form_row(
            "最大候选数",
            "限制进入 NMS 和后处理的最高置信候选数量，避免异常输出放大延迟和内存占用。");
        ImGui::InputInt("##top_k", &app_config.detector.top_k);
        ImGui::EndTable();
    }
    end_config_panel();
}

void Overlay::Impl::render_capture_form(AppConfig& app_config) {
    const bool udp =
        app_config.capture.backend == CaptureBackend::UDP_MJPEG;
    const bool xudp =
        app_config.capture.backend == CaptureBackend::XUDP_JPEG;
    const bool ndi = app_config.capture.backend == CaptureBackend::NDI;
    const bool network_source_required =
        (ndi && app_config.capture.ndi_frame_layout !=
                    NetworkFrameLayout::FULL_FRAME_1_TO_1) ||
        (udp && app_config.capture.udp_frame_layout !=
                    NetworkFrameLayout::FULL_FRAME_1_TO_1);
    const bool ndi_metadata_optional_source = ndi &&
        app_config.capture.ndi_require_frame_metadata;
    const bool source_fields_visible =
        network_source_required && !ndi_metadata_optional_source;
    const bool udp_source_required = udp &&
        app_config.capture.udp_frame_layout !=
            UdpFrameLayout::FULL_FRAME_1_TO_1;
    begin_config_panel("capture_panel", "画面");
    if (begin_form("capture_form", 126.0f)) {
        const char* backends[] = {
            "本机 DXGI", "UDP MJPEG", "XUDP JPEG", "NDI"};
        int backend = static_cast<int>(app_config.capture.backend);
        form_row(
            "采集后端",
            "选择本机 DXGI 或网络 UDP、XUDP、NDI 画面来源；不同后端使用各自的连接和几何契约。");
        if (ImGui::Combo(
                "##capture_backend", &backend, backends,
                static_cast<int>(std::size(backends)))) {
            app_config.capture.backend =
                static_cast<CaptureBackend>(backend);
        }
        if (udp || xudp) {
            form_row(
                "UDP 地址",
                "填写 UDP/XUDP 监听地址，例如 udp://0.0.0.0:5000；启动时会严格解析并绑定端口。");
            ImGui::InputText(
                "##udp_url", &app_config.capture.udp_url);
            form_row(
                "读取超时 / ms",
                "单次等待网络数据的最长时间；超时用于让采集线程及时检查停止和连接状态。");
            ImGui::InputInt(
                "##udp_read_timeout_ms",
                &app_config.capture.udp_read_timeout_ms);
            form_row(
                "断流判定 / ms",
                "连续未收到完整有效帧达到该时长后判定网络源断开，并向 Runtime 报告明确失败状态。");
            ImGui::InputInt(
                "##udp_disconnect_timeout_ms",
                &app_config.capture.udp_disconnect_timeout_ms);
            if (udp) {
                const char* layouts[] = {
                    "完整画面 1:1",
                    "完整画面已缩放",
                    "主机中心 1:1 裁剪"};
                int layout = static_cast<int>(
                    app_config.capture.udp_frame_layout);
                form_row(
                    "网络画面语义",
                    "声明接收图像与主机 FOV/中心 ROI 的坐标关系；错误选择会导致检测框到主机坐标映射错误。");
                if (ImGui::Combo(
                        "##udp_frame_layout", &layout, layouts,
                        static_cast<int>(std::size(layouts)))) {
                    app_config.capture.udp_frame_layout =
                        static_cast<UdpFrameLayout>(layout);
                    if (app_config.capture.udp_frame_layout ==
                        UdpFrameLayout::FULL_FRAME_1_TO_1) {
                        app_config.capture.udp_source_width = 0;
                        app_config.capture.udp_source_height = 0;
                    }
                }
                if (udp_source_required) {
                    form_row(
                        "主机 FOV 宽度",
                        "发送端主机完整画面的像素宽度，用于把已缩放或中心裁剪网络帧映射回主机坐标。");
                    ImGui::InputInt(
                        "##udp_source_width",
                        &app_config.capture.udp_source_width);
                    form_row(
                        "主机 FOV 高度",
                        "发送端主机完整画面的像素高度，用于把已缩放或中心裁剪网络帧映射回主机坐标。");
                    ImGui::InputInt(
                        "##udp_source_height",
                        &app_config.capture.udp_source_height);
                }
            }
        } else if (ndi) {
            form_row(
                "NDI 源名称",
                "指定唯一 NDI 发送源；留空或匹配不唯一时不会猜测连接目标。");
            ImGui::InputText(
                "##ndi_source_name", &app_config.capture.ndi_source_name);
            form_row(
                "发现超时 / ms",
                "等待目标 NDI 源出现在发现列表中的最长时间，超时后启动失败并报告原因。");
            ImGui::InputInt(
                "##ndi_discovery_timeout_ms",
                &app_config.capture.ndi_discovery_timeout_ms);
            form_row(
                "接收超时 / ms",
                "单次等待 NDI 视频帧的最长时间；用于保持停止请求和断流检测有界。");
            ImGui::InputInt(
                "##ndi_receive_timeout_ms",
                &app_config.capture.ndi_receive_timeout_ms);
            form_row(
                "断流判定 / ms",
                "连续未收到有效 NDI 视频帧达到该时长后判定断流，并向 Runtime 报告明确失败。");
            ImGui::InputInt(
                "##ndi_disconnect_timeout_ms",
                &app_config.capture.ndi_disconnect_timeout_ms);
            const char* layouts[] = {
                "完整画面 1:1",
                "完整画面已缩放",
                "主机中心 1:1 裁剪"};
            int layout = static_cast<int>(
                app_config.capture.ndi_frame_layout);
            form_row(
                "网络画面语义",
                "声明 NDI 图像与主机 FOV/中心 ROI 的坐标关系；可由 Xen metadata 提供或使用下方显式尺寸。");
            if (ImGui::Combo(
                    "##ndi_frame_layout", &layout, layouts,
                    static_cast<int>(std::size(layouts)))) {
                app_config.capture.ndi_frame_layout =
                    static_cast<NetworkFrameLayout>(layout);
                if (app_config.capture.ndi_frame_layout ==
                    NetworkFrameLayout::FULL_FRAME_1_TO_1) {
                    app_config.capture.ndi_source_width = 0;
                    app_config.capture.ndi_source_height = 0;
                }
            }
            form_row(
                "要求 Xen metadata",
                "开启后每帧必须携带 Xen 几何 metadata，并以其作为主机 FOV 与 ROI 的事实源；缺失或非法时拒绝该帧。");
            toggle_switch(
                "##ndi_require_frame_metadata",
                &app_config.capture.ndi_require_frame_metadata);
            if (source_fields_visible) {
                form_row(
                    "主机 FOV 宽度",
                    "未要求 Xen metadata 时，显式填写发送端主机完整画面的像素宽度以完成坐标映射。");
                ImGui::InputInt(
                    "##ndi_source_width",
                    &app_config.capture.ndi_source_width);
                form_row(
                    "主机 FOV 高度",
                    "未要求 Xen metadata 时，显式填写发送端主机完整画面的像素高度以完成坐标映射。");
                ImGui::InputInt(
                    "##ndi_source_height",
                    &app_config.capture.ndi_source_height);
            }
        } else {
            form_row(
                "适配器",
                "选择 DXGI 显卡适配器索引；多 GPU 环境应与目标显示输出所属适配器一致。");
            ImGui::InputInt(
                "##adapter_index", &app_config.capture.adapter_index);
            form_row(
                "显示输出",
                "选择所用适配器下的 DXGI 显示输出索引，即实际需要截取的桌面显示器。");
            ImGui::InputInt(
                "##output_index", &app_config.capture.output_index);
        }
        form_row(
            "中心 ROI",
            "开启后按主机 FOV 中心自动计算 ROI 起点；关闭后使用下方 ROI X/Y 显式定位。");
        toggle_switch(
            "##center_roi", &app_config.capture.center_roi);
        form_row(
            "ROI 宽度",
            "检测输入区域的主机像素宽度；必须与模型和所选 Provider 的 shape 约束兼容。");
        ImGui::InputInt(
            "##roi_width", &app_config.capture.roi_width);
        form_row(
            "ROI 高度",
            "检测输入区域的主机像素高度；必须与模型和所选 Provider 的 shape 约束兼容。");
        ImGui::InputInt(
            "##roi_height", &app_config.capture.roi_height);
        if (!app_config.capture.center_roi) {
            form_row(
                "ROI X",
                "关闭中心 ROI 时，检测区域左上角相对主机 FOV 的水平像素坐标。");
            ImGui::InputInt("##roi_x", &app_config.capture.roi_x);
            form_row(
                "ROI Y",
                "关闭中心 ROI 时，检测区域左上角相对主机 FOV 的垂直像素坐标。");
            ImGui::InputInt("##roi_y", &app_config.capture.roi_y);
        }
        form_row(
            "超时 / ms",
            "DXGI 获取下一帧的最长等待时间；网络后端也用它约束通用采集轮询等待。");
        ImGui::InputInt(
            "##acquire_timeout_ms",
            &app_config.capture.acquire_timeout_ms);
        ImGui::EndTable();
    }
    end_config_panel();
}
