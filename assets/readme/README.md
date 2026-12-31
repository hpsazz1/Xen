# README 展示资源

2026-12-31 全面刷新：重绘系统架构图 `architecture.svg`，补齐辅机当前生产版本 6 个侧边栏页面的实机配置截图，并更新全部实测案例素材（见 [showcase/README.md](showcase/README.md)）。

## 程序界面截图（2026-12-31 辅机实采）

以下截图于 2026-12-31 直接采自辅机 `Xen.exe`（Session 1 交互桌面，窗口 `1180×900`，浅色主题，原图展示）：

- `ui-overview.png`：概览页（运行状态、延迟链路、运行检查、帧与目标统计、实时算法遥测与录像同步）
- `ui-detection.png`：检测页（`90K-v11n-0.3.onnx`、TensorRT 推理参数与 NDI 画面设置）
- `ui-aim.png`：瞄准页（核心手感、Schema 3 类人轨迹引擎、沙鹰三段式重瞄与搜索范围）
- `ui-auxiliary.png`：辅助页（自动扳机、阶段二移动点射循环急停与自动压枪）
- `ui-collection.png`：采集页（训练素材采集状态、已保存计数与素材目录）
- `ui-settings.png`：设置页（详细运行记录、安全门、KMBOX NET 与雷达身法快捷键）

旧版合成预览图（`aim.png`、`collection.png`、`training.png`）已移除。

## 项目架构图

`architecture.svg` 于 2026-12-31 重绘（`1200×780` 矢量图），涵盖 6 页控制台、`Runtime` 实时主链（`Capture → Detector → Aim / AutoStop / Trigger / Recoil / Movement / GrenadeAlignment → OutputLease → Mouse / Input`）、主机 OBS 道具/雷达/身法 `5015` 协作链、数据双强教师闭环与 240FPS 复盘飞轮。
