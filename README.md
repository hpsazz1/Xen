<div align="center">
  <img src="Xen/app/xen-icon.png" width="88" alt="Xen 标志">
  <h1>Xen</h1>
  <p><strong>从画面采集到视觉控制，从雷达道具到数据训练闭环。</strong></p>
  <p>C++20 构建的 Windows 实时视觉与双机辅助工作台</p>
  <p>
    <img src="https://img.shields.io/badge/platform-Windows_x64-0078D4" alt="Windows x64">
    <img src="https://img.shields.io/badge/C%2B%2B-20-00599C" alt="C++20">
    <img src="https://img.shields.io/badge/inference-ONNX_Runtime-5B5FC7" alt="ONNX Runtime">
    <img src="https://img.shields.io/badge/UI-Dear_ImGui-009688" alt="Dear ImGui">
    <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-green" alt="MIT License"></a>
  </p>
  <p>
    <a href="#功能概览">功能概览</a> ·
    <a href="#项目架构">项目架构</a> ·
    <a href="#快速开始">快速开始</a> ·
    <a href="#界面预览">界面预览</a> ·
    <a href="#实测案例">实测案例</a> ·
    <a href="#构建与开发">构建与开发</a> ·
    <a href="#仓库结构">仓库结构</a> ·
    <a href="#使用指南">使用指南</a> ·
    <a href="assets/guide/releases/2026-12-26.md">更新记录</a> ·
    <a href="SUPPORT.md">使用帮助</a>
  </p>
</div>

---

Xen 将**画面采集、模型推理、瞄准与急停/扳机/弹道控制、雷达定位与 OBS 道具辅助、素材审核与模型训练**整合在原生 Windows 桌面工作台中，支持本机单机与双机（主机采集/OBS + 辅机推理/KMBOX）工作流。

> **当前主线状态（2026-12-26）**：见 [2026-12-26 更新与整理记录](assets/guide/releases/2026-12-26.md)（历史快照：[2026-10-12](assets/guide/releases/2026-10-12.md) · [2026-10-07](assets/guide/releases/2026-10-07.md) · [2026-09-29](assets/guide/releases/2026-09-29.md)）。构建测试、离线回放与真实设备实局效果分别记录，互不替代。

## 功能概览

| 模块 | 核心能力 |
| :-- | :-- |
| **画面采集** | 本机 DXGI 桌面采集，以及 UDP MJPEG、XUDP JPEG（`XenSender`）、NDI 双机低延迟视频输入。 |
| **模型推理** | 基于 ONNX Runtime 支持检测、分割、姿态与旋转框模型；支持类别筛选、热重载及按模型 SHA-256 前缀隔离 TensorRT Engine 缓存。 |
| **瞄准控制** | 目标追踪与选择、ROI 范围、软化区与延迟补偿；结合 GSI 上下文执行阵营筛选与状态守卫。 |
| **急停、扳机与弹道** | 接入 9 把核心武器实测射击周期表；支持 HUD/H40 急停、速度影子与六段纠正周期候选（默认关闭，保留一键回退旧站桩）；支持 schema3 离散弹道采集、复测对比、摘要确认采用与回滚。 |
| **身法与时间轴编排** | 旋转跳与 Long Jump 独立触发与清理保护；支持自定义时间轴身法编排与 Mirage 等固定点位锚点辅助。 |
| **OBS 道具与雷达定位** | 主机 [OBS 道具插件](tools/obs_grenade_overlay/README.md) 承载道具菜单、参考卡、雷达抓帧（5v5 零固定色表差分 FOV 自动锁色）、PgUp/PgDn 采图与 24 套投法预设；按视觉特征精对并执行投掷。 |
| **数据采集与训练闭环** | 游戏内按需采集与离线视频抽帧（`xen_video_collect`）、批量网页审核、冻结数据集、专用环境训练、独立评价与手动采用候选模型。 |
| **240FPS 录制与诊断** | 独立 [XenRecorder](tools/recorder/README.md)（共享 GPU 纹理 NVENC 240FPS 录制 + 首尾 SYNC 时钟锚点）、运行归档与 `scripts/review_run.py` 单 Run 离线复盘。 |

**推理后端**：CPU · CUDA · TensorRT · DirectML · OpenVINO（通过 `XenLauncher.exe` 隔离各后端运行时闭包）<br>
**输入后端**：Win32 SendInput · KMBOX NET · MAKCU

| 能力 | 输入后端要求 |
| :-- | :-- |
| 鼠标移动 | Win32 SendInput、KMBOX NET、MAKCU（受配置与输出许可约束）。 |
| 自动急停、扳机联动、身法与弹道执行 | 需 KMBOX NET 键盘/鼠标输出与物理输入读回能力；定时蹲姿另校验 Left Ctrl 能力。 |

## 项目架构

实时主链由 `Runtime` 统一编排：`Capture → Detector → Aim / AutoStop / Trigger / Recoil / Movement → 安全输出协调 → Mouse / Input`；`Overlay` 负责配置提交与快照展示，独立工具与 OBS 插件通过本地/局域网接口协作。

<p align="center">
  <img src="assets/readme/architecture.svg" width="960" alt="Xen 架构：画面采集、模型检测、瞄准和辅助控制经安全门输出；素材进入审核训练，候选模型由用户手动采用。">
</p>

- **实时控制链**：采集、推理与各控制模块在统一生命周期下协作，受 `End` 急停、失焦/切图即停、输入释放确认与 `cleanup_unknown` 硬门禁保护。
- **雷达与道具链**：主机 OBS 插件通过 HTTP `5015` 与辅机 `grenade_web` / `radar` 交互，负责小地图定位、方案推荐与参考卡显示，不污染中央 320×320 NDI 推理画布。
- **数据与模型闭环**：采集素材（含离线视频抽帧）经人工审核、冻结、训练与独立评价生成候选 ONNX，由用户显式采用或回退。
- **诊断与回放链**：详细归档、240FPS 同步录像与离线复盘脚本用于分离定位采集、推理、控制与设备 ACK 问题。

## 快速开始

### 1. 选择入口

| 场景 | 启动入口 | 说明 |
| :-- | :-- | :-- |
| 便携发布包 | `Start-Xen.cmd` / `XenLauncher.exe` | 按所选推理后端自动路由 `runtimes/{nvidia,directml,openvino}/Xen.exe`，无需手配 SDK `PATH`。 |
| 源码自行编译 | `build/<backend>/Release/Xen.exe` | 按下方[构建与开发](#构建与开发)编译，依赖 DLL 随目标自动部署。 |

### 2. 基础配置与启动

全新配置默认采用 **CPU 推理 + 本机桌面采集**，物理输出与辅助总开关关闭（删除 `config.ini` 后会自动按发行默认重建，不会覆盖已有配置）：

1. 将 ONNX 模型放入程序数据根的 `models/`，在 **检测** 页刷新、选择并应用。
2. 在 **检测 / 设置** 页配置画面源（DXGI / NDI / XUDP）、推理后端与双机连接（双网口环境可在 `[capture]` 设置 `ndi_source_address` 固定直连链路）。
3. 启动 Runtime（保持物理输出未武装），确认预览、类别映射、后端状态与日志无异常。
4. 停止 Runtime 后调整并保存控制参数，按需启用辅助功能；详细参数与安全门禁见[控制与弹道指南](assets/guide/controls.md)。

### 3. 按功能快速直达

| 任务 | 入口 |
| :-- | :-- |
| 识别模型、阈值与画面源 | UI **检测** 页 · [训练指南](assets/guide/training.md) |
| 瞄准、急停、扳机、弹道与武器周期 | UI **瞄准 / 辅助** 页 · [控制与弹道](assets/guide/controls.md) |
| 旋转跳、Long Jump 与手动身法编排 | UI **辅助 / 调试** 页 · [身法指南](assets/guide/movement.md) |
| OBS 道具菜单、雷达锁色与采图 | 主机 OBS 插件 · [道具指南](assets/guide/grenades.md) |
| 240FPS 同步录制与单 Run 离线复盘 | [独立录制](tools/recorder/README.md) · `py -3 -B scripts/review_run.py` |

## 界面预览

以下为浅色主题生产 UI 截图（基线记录自 2026-09-29，展示核心工作台布局；后续新增面板与选项以当前程序和对应指南为准）。

<p align="center">
  <img src="assets/readme/collection.png" width="880" alt="Xen 浅色采集页面：采集状态、批量审核与素材目录设置">
</p>

<table>
  <tr>
    <th width="50%">瞄准与阵营筛选</th>
    <th width="50%">训练与候选评价</th>
  </tr>
  <tr>
    <td><img src="assets/readme/aim.png" alt="Xen 瞄准页面：阵营类别、目标置信度、搜索范围与移动比例"></td>
    <td><img src="assets/readme/training.png" alt="Xen 白色训练页面：专用环境、可信权重检查与训练数据设置"></td>
  </tr>
  <tr>
    <td>按模型设置类别映射、搜索范围与追踪控制参数。</td>
    <td>检查专用环境与可信权重，执行冻结数据训练与独立评价。</td>
  </tr>
</table>

## 实测案例

以下历史实录均采自局域网双机环境，保留原速并裁去昵称与聊天区域，仅用于展示对应时点的功能表现（详见[素材说明](assets/readme/showcase/README.md)）。

| 压枪 · 5 秒（2026-09-29） | 急停＋扳机 · 6 秒（2026-09-29） |
| :--: | :--: |
| ![靶场连续射击实录](assets/readme/showcase/recoil.gif) | ![靶场移动与射击实录](assets/readme/showcase/stop-trigger-01-07.gif) |
| [查看 MP4](https://github.com/hpsazz1/Xen/releases/download/v2026.09.29/recoil.mp4) | [查看 MP4](https://github.com/hpsazz1/Xen/releases/download/v2026.09.29/stop-trigger.mp4) |

<p align="center">
  <img src="assets/readme/showcase/match.gif" width="480" alt="本人视角的实际对局片段，原速5秒"><br>
  实战片段 · 5 秒 · <a href="https://github.com/hpsazz1/Xen/releases/download/v2026.09.29/match.mp4">查看 MP4</a>
</p>

### 身法演示

以下为 2026-10-07 补充的原速身法实录，配置与手动时间轴编排见[身法简明说明](assets/guide/movement.md)。

| Long Jump · 4.4 秒 | 旋转跳 · 7.5 秒 |
| :--: | :--: |
| ![Long Jump 原速实录：助跑、起跳与落地](assets/readme/showcase/longjump.gif) | ![旋转跳原速实录：起跳与一轮转向](assets/readme/showcase/spin-jump.gif) |

<details>
<summary><strong>展开查看：追踪、延迟补偿与预测三模式对比（死区 1.5 px · 软化区 30% / 20%）</strong></summary>

三段均按相同倍率放大准星附近画面，右上角叠加运行日志中的**基础瞄点（绿点）→ 预测瞄点（橙圈）**及原画面像素距离：

- **基础追踪**（原录像 1–6 秒 · [高清 MP4](https://github.com/hpsazz1/Xen/releases/download/v2026.09.29/tracking.mp4)）

  <img src="assets/readme/showcase/tracking.gif" width="760" alt="基础追踪">

- **基础＋补偿**（原录像 2–7 秒 · [高清 MP4](https://github.com/hpsazz1/Xen/releases/download/v2026.09.29/tracking-compensation.mp4)）

  <img src="assets/readme/showcase/tracking-compensation.gif" width="760" alt="基础＋补偿">

- **基础＋补偿＋预测**（原录像 16–21 秒 · [高清 MP4](https://github.com/hpsazz1/Xen/releases/download/v2026.09.29/tracking-prediction.mp4)）

  <img src="assets/readme/showcase/tracking-prediction.gif" width="760" alt="基础＋补偿＋预测">

</details>

## 数据与模型工作流

```mermaid
flowchart LR
    A[按需采集 / 离线抽帧] --> B[去重整理与预标注]
    B --> C[人工批量审核]
    C --> D[冻结数据集]
    D --> E[训练候选]
    E --> F[独立评价]
    F --> G[显式采用或回退]
```

双机部署中通常由**辅机负责实时采集与推理、主机负责训练与评价**；按对局划分集合防数据泄漏，训练结果经独立评价后再手动采用（完整操作见[训练指南](assets/guide/training.md)）。运行数据目录以程序根为基准：

| 目录 | 用途 |
| :-- | :-- |
| `models/` | ONNX 推理模型 |
| `cache/tensorrt/` | 按模型 SHA-256 前缀隔离的 TensorRT Engine 缓存 |
| `cache/recoil/` | 弹道档案（含 schema3 离散曲线）、活动索引与回滚版本 |
| `cache/radar/` & `cache/grenade/` | 雷达标定、出生点/站位映射与道具复核数据 |
| `cache/datasets/` & `cache/model-workspace/` | 采集素材、审核数据、工作台设置与训练作业 |
| `cache/runtime/` & `logs/` | 运行报告、归档与应用日志 |

> 升级或清理前请勿盲删整个 `cache/`，应保留用户配置、模型、弹道、雷达数据与凭据；测试临时产物与录像请使用 `scripts/clean_test_artifacts.ps1 -DryRun` 核对后清理。

## 构建与开发

核心技术栈：**C++20 · CMake 4.2+ · Visual Studio 2026 (MSVC) · ONNX Runtime · OpenCV · Dear ImGui · spdlog · nlohmann/json**。

```powershell
$env:ONNXRUNTIME_ROOT = "C:\path\to\onnxruntime"
$env:OpenCV_DIR = "C:\path\to\opencv\build\x64\vc16\lib"
$buildDirectory = "build/nvidia" # 按所选后端使用 build/nvidia、build/directml 或 build/openvino

cmake -S . -B $buildDirectory -G "Visual Studio 18 2026" -A x64 `
  -DONNXRUNTIME_ROOT="$env:ONNXRUNTIME_ROOT" `
  -DOpenCV_DIR="$env:OpenCV_DIR" `
  -DBUILD_TESTING=ON

cmake --build $buildDirectory --config Release --target xen_app --parallel
```

- **增量测试**：`ctest --test-dir build/nvidia -C Release -R '<regex>' --output-on-failure`
- **文档与防堆积检查**：`py -3 -X utf8 scripts/check_public_docs.py` 与 `py -3 -X utf8 scripts/check_docs_hygiene.py`
- **测试产物清理**：`pwsh -NoProfile -File scripts/clean_test_artifacts.ps1 -DryRun`

完整依赖、SDK 矩阵、可执行目标与差量发布流程见[开发与诊断指南](assets/guide/development.md)。

## 仓库结构

```text
仓库根目录/
├── Xen/                         C++20 应用与核心业务模块
│   ├── app/                     应用入口、启动器与输入路由
│   ├── overlay/                 Dear ImGui 原生界面与功能面板
│   ├── config/                  配置解析、保存与校验
│   ├── capture/                 DXGI / UDP / XUDP / NDI 画面采集
│   ├── sender/                  双机 XUDP 画面发送端
│   ├── detector/                ONNX Runtime 推理、预处理与后处理
│   ├── aim/                     目标追踪、选择与瞄准控制
│   ├── runtime/                 生命周期、队列、安全门与控制协调
│   ├── mouse/ & keyboard/       键鼠输出后端、热键与物理监听
│   ├── trigger/ & auto_stop/    自动扳机、急停策略与周期目录
│   ├── recoil/                  弹道档案、schema3 离散执行与校准
│   ├── movement/                旋转跳、Long Jump 与身法时间轴
│   ├── radar/                   小地图雷达定位与 5v5 自动锁色
│   ├── grenade_alignment/       道具视觉精对与投掷控制
│   ├── grenade_web/             OBS 道具菜单与 5015 内部接口
│   ├── weapon/                  武器资料、实测周期与 GSI
│   ├── data_collection/         游戏内按需素材采集
│   ├── video_collect/           离线视频转采集会话工具
│   ├── model_workspace/         审核、数据集、训练与候选管理
│   ├── source_context/          双机源端焦点与状态桥接
│   ├── clock_sync/              时钟同步与时间映射
│   └── debug/ & log/ & crash/   运行归档、异步日志与崩溃诊断
├── tools/                       独立主机工具与 OBS 插件
│   ├── obs_grenade_overlay/     OBS 道具菜单、雷达抓帧与参考卡插件
│   ├── grenade_capture/         PgUp/PgDn 站位与瞄点采图作业
│   ├── recorder/                240FPS 独立录制与同步标记
│   └── smoke_plans/             烟雾初稿生成器与迁移脚本
├── scripts/                     构建、发布、双机验证、复盘与清理脚本
│   ├── review_run.py            单 Run 离线复盘
│   ├── model_data_pipeline.py   素材审核与数据集处理
│   ├── clean_test_artifacts.ps1 主辅机测试产物统计与清理
│   ├── check_docs_hygiene.py    公开与本地文档防堆积卫生检查
│   └── archive/                 已归档的早期一次性脚本
├── tests/                       单元、集成与契约测试
│   ├── README.md                当前测试入口与报告索引
│   ├── reports/                 63 份带日期的历史专项验证报告
│   └── fixtures/                测试素材与夹具
├── assets/
│   ├── config/                  完整发行默认配置
│   ├── guide/                   用户、工具、开发与发布指南
│   ├── movement/                身法固定启动方案与锚点配置
│   ├── readme/                  UI 截图、架构 SVG 与实录 GIF
│   ├── recoil/                  弹道导入说明与清单
│   ├── reference_assessment/    独立参考评估示例与第三方许可
│   └── weapon_fire_intervals.json 九把核心武器实测射击周期表
├── .github/                     文档 CI 工作流、Issue 与 PR 模板
├── CMakeLists.txt               依赖、目标与 CTest 登记
└── README.md / CONTRIBUTING.md / SUPPORT.md / SECURITY.md / LICENSE
```

`docs/`、`AGENTS.md` 与 `.agents/` 仅本地维护；`build/`、`cache/`、`logs/`、`runs/`、`temp/`、`tmp/` 和本机 `config.ini` 不进入公开源码。

## 使用指南

| 指南 | 内容 |
| :-- | :-- |
| [采集、审核与训练](assets/guide/training.md) | 按需采图、离线抽帧、批量审核、冻结数据集与模型训练评价。 |
| [瞄准、辅助与弹道](assets/guide/controls.md) | 瞄准调参、阵营筛选、急停/扳机、九武器周期与 schema3 弹道工作流。 |
| [身法简明说明](assets/guide/movement.md) | 旋转跳、Long Jump、手动时间轴编排与 Mirage 固定点位启动。 |
| [OBS 道具菜单与找点](assets/guide/grenades.md) | 主机 OBS 菜单、雷达锁色、站位推荐、24 套投法与 PgUp/PgDn 采图。 |
| [录制、分析与实验工具](assets/guide/tools.md) | 输入评价、有界设备探针、离线复盘与双机验证命令参数。 |
| [构建与开发](assets/guide/development.md) | 依赖配置、可执行目标、脚本导航、发布布局与诊断。 |
| [独立参考评估](assets/reference_assessment/GUIDE.md) | 参考评分与 Xen 输入评估并列比较。 |
| [更新记录](assets/guide/releases/2026-12-26.md) · [测试报告索引](tests/README.md) | 近期主线演进与各日期历史专项验证记录。 |

## 反馈与贡献

| 需要什么 | 入口 |
| :-- | :-- |
| 使用帮助与排查 | [支持说明](SUPPORT.md) · 本页[使用指南](#使用指南) |
| 报告故障或建议 | [创建 Issue](https://github.com/hpsazz1/Xen/issues/new/choose) |
| 提交代码或文档 | [贡献指南](CONTRIBUTING.md) |
| 报告安全漏洞 | [安全政策与私密渠道](SECURITY.md) |
| 社区交流规范 | [行为准则](CODE_OF_CONDUCT.md) |

反馈问题时请附提交/包版本、推理后端、画面源、复现步骤及脱敏日志，切勿上传设备凭据、私人配置或未授权数据。

## 致谢与许可说明

感谢 ONNX Runtime、OpenCV、Dear ImGui、spdlog、SimpleIni、nlohmann/json 及相关开源项目。独立输入评估参考的 cs-match-hud 许可与来源保存于 [reference_assessment](assets/reference_assessment/)。

Xen 原创源码及随附文档采用 [MIT License](LICENSE)；第三方依赖、SDK、模型权重及独立目录（如 `tools/obs_grenade_overlay`、`tools/recorder` 的 GPL-2.0-or-later）继续遵循各自许可证。
