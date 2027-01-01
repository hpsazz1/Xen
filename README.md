<div align="center">
  <img src="Xen/app/xen-icon.png" width="88" alt="Xen 标志">
  <h1>Xen</h1>
  <p><strong>从画面采集到类人视觉控制，从雷达身法道具到数据训练闭环。</strong></p>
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
    <a href="#数据与模型工作流">数据与模型工作流</a> ·
    <a href="#构建与开发">构建与开发</a> ·
    <a href="#仓库结构">仓库结构</a> ·
    <a href="#使用指南">使用指南</a> ·
    <a href="assets/guide/releases/2026-12-31.md">更新记录</a>
  </p>
</div>

---

Xen 将**低延迟画面采集、ONNX 模型推理、类人瞄准（Schema 3）、急停/扳机/ILC+PCHIP 弹道控制、雷达定位身法与 OBS 道具助手、素材双强教师清洗训练与 240FPS 复盘飞轮**整合在原生 Windows 桌面工作台中，支持单机与双机（主机采集/OBS + 辅机推理/KMBOX）工作流。

> **当前主线状态（2026-12-31）**：见 [2026-12-31 更新记录](assets/guide/releases/2026-12-31.md)（历史：[2026-12-26](assets/guide/releases/2026-12-26.md) · [2026-10-12](assets/guide/releases/2026-10-12.md) · [2026-10-07](assets/guide/releases/2026-10-07.md) · [2026-09-29](assets/guide/releases/2026-09-29.md)）。构建测试、离线回放与真实设备实局效果分别陈述，互不替代。

## 功能概览

| 模块 | 核心能力 |
| :-- | :-- |
| **画面采集** | 本机 DXGI 桌面采集，以及 UDP MJPEG、XUDP JPEG（`XenSender`）、NDI 双机低延迟视频输入；支持固定直连网口地址。 |
| **模型推理与场景守卫** | ONNX Runtime 支持检测/分割/姿态/旋转框与原生无 NMS `END_TO_END`（`[B, N, 6]`）；按模型 SHA-256 前缀隔离 TensorRT Engine 缓存；集成闪光白屏守卫、浓烟盲区低置信抑制、火焰强光诊断比例、开镜十字修补与清晰态识别。现役权重 `95K-v11n-0.4.onnx`（离线 Test mAP50 `0.9910` / 133 HN@0.45 `3.01%`，待下一轮 CS2 实局复测）。 |
| **类人瞄准（Schema 3）** | 4×3 背景光流 + IMM 目标追踪；接入 Fitts 非对称钟形包络、Smith 预测在途制动、单侧浅 C 弧 / 直拉混合、生理微波动、沙鹰三段式重瞄、狙击胸部瞄点与肩空护栏。 |
| **急停与自动扳机** | 接入 9 把核心武器实测周期表（`assets/weapon_fire_intervals.json`）与阶段二六段纠正循环目录（`assets/p3-cycle-profiles.json` `r6`，AK-47 `300 ms` / M4A1-S `260 ms` / Deagle `600 ms`）；通过 HUD 速度影子模型与 `Aim → Trigger` 观测联动控制开火。 |
| **自动压枪（ILC+PCHIP）** | 7 把主力全自动武器（`AK-47`、`M4A4`、`M4A1-S`、`FAMAS`、`Galil AR` `r4`；`MP9`、`MAC-10` `r3`）经双机靶场阻尼 ILC + 10 ms PCHIP 保形样条 + 相位扫频重训；落地零均值守恒微拟人整形与压枪期自瞄 X 双态转火 / 可选 Y 纠偏。 |
| **现役雷达身法** | 基于小地图定位与朝向校验，任意手持可触发并自动切刀（`3`）；覆盖 **8 条现役路线**（`de_mirage` 7 条 + `de_ancient` 1 条），支持 `flying` 助跑起跳与 `corner_snap` 顶角起跑两类模式，配套左侧 OBS 文字 HUD 提示。 |
| **OBS 道具与雷达定位** | 主机 [OBS 道具插件](tools/obs_grenade_overlay/README.md) 承载 5v5 零固定色表自动锁色雷达抓帧、左侧道具推荐菜单与参考卡、PgUp/PgDn 独立采图及 24 套投法预设；辅机支持五图 keep75 道具库、非出生点 KMBOX 自动走位与 10-bin 实测人手速度包络视觉精对。 |
| **数据闭环与 240FPS 复盘** | 游戏内按需采集与离线视频抽帧（`xen_video_collect`）、双强教师清洗仲裁硬负、黄金难例离线回归评分卡（`golden_regression_scorecard.py`）；独立 [XenRecorder](tools/recorder/README.md)（NVENC 240FPS + 首尾 `SYNC` 锚点）与 `review_run.py` / `post_match_pipeline.py` 全模块复盘飞轮。 |

**推理后端**：CPU · CUDA · TensorRT · DirectML · OpenVINO（通过 `XenLauncher.exe` 隔离各后端运行时闭包）<br>
**输入后端**：Win32 SendInput · KMBOX NET · MAKCU

| 能力 | 输入后端要求 |
| :-- | :-- |
| 鼠标移动 | Win32 SendInput、KMBOX NET、MAKCU（受配置与输出许可约束）。 |
| 自动急停、扳机联动、压枪、身法与道具执行 | 需 KMBOX NET 键盘/鼠标输出与上游 USB Host 物理输入监听读回能力。 |

## 项目架构

实时主链由 `Runtime` 统一编排：`Capture → Detector → Aim / AutoStop / Trigger / Recoil / Movement / GrenadeAlignment → OutputLease 安全输出协调 → Mouse / Input`。`Overlay` 提供精简的 **6 页控制台**（概览 / 检测 / 瞄准 / 辅助 / 采集 / 设置），主机 OBS 插件通过 HTTP `5015` 双向协作。

<p align="center">
  <img src="assets/readme/architecture.svg" width="960" alt="Xen 架构图：6 页控制台、Runtime 实时主链、主机 OBS 道具/雷达/身法协作链、数据双强教师闭环与 240FPS 复盘飞轮。">
</p>

- **实时控制链**：采集、推理与全部控制模块统一受 `SessionEnvelope` 与 `OutputLease` 编排，保留 `End` 急停、失焦/切图即停、输入归零释放 ACK 与 `cleanup_unknown` 硬阻断。
- **主机 OBS 协作链**：主机 `obs_grenade_overlay` 插件通过 HTTP `5015` 与辅机 `radar` / `grenade_web` 交互，承载 5v5 自动锁色雷达抓帧、左侧道具推荐菜单与参考卡、左侧身法文字 HUD 及 `Ctrl+F7` 同步标记，不污染中央 320×320 NDI 推理画布。
- **数据与模型闭环**：按需采集与离线抽帧经双强教师清洗仲裁与人工批量审核后冻结数据集，训练候选经黄金回归评分卡与独立评价后由用户显式采用或回滚。
- **录制与复盘飞轮**：240FPS 同步录像、运行归档与离线复盘脚本分离定位采集、推理、控制、压枪漂移与设备 ACK 问题，并将难例与漂移建议自动回流至下一轮迭代。

## 快速开始

### 1. 选择入口

| 场景 | 启动入口 | 说明 |
| :-- | :-- | :-- |
| 便携发布包 | `Start-Xen.cmd` / `XenLauncher.exe` | 按所选推理后端自动路由 `runtimes/{nvidia,directml,openvino}/Xen.exe`，无需手配 SDK `PATH`。 |
| 源码自行编译 | `build/<backend>/Release/Xen.exe` | 按下方[构建与开发](#构建与开发)编译，依赖 DLL 随目标自动部署。 |

### 2. 基础配置与启动

全新配置默认采用 **CPU 推理 + 本机桌面采集**，物理输出与辅助总开关关闭（删除 `config.ini` 后会自动按发行默认重建，不覆盖已有配置）：

1. 将 ONNX 模型放入程序数据根的 `models/`，在 **检测** 页刷新、选择并应用。
2. 在 **检测 / 设置** 页配置画面源（DXGI / NDI / XUDP）、推理后端与 KMBOX / 双机连接（双网口环境可在 `[capture]` 设置 `ndi_source_address` 固定直连链路）。
3. 启动 Runtime（可先保持未武装），在 **概览** 页确认帧率、P95 延迟、模型加载与运行检查正常。
4. 停止 Runtime 后调整并保存 **瞄准 / 辅助** 参数，按需启用辅助功能与主机 OBS 道具插件；完整参数说明见[控制与弹道指南](assets/guide/controls.md)。

### 3. 按功能快速直达

| 任务 | 入口 |
| :-- | :-- |
| 运行状态、分段延迟与实时遥测 | UI **概览** 页 |
| 识别模型、推理后端、阈值与画面源 | UI **检测** 页 · [训练指南](assets/guide/training.md) |
| 类人瞄准手感、追踪与阵营筛选 | UI **瞄准** 页 · [控制与弹道](assets/guide/controls.md) |
| 自动扳机、阶段二急停与 7 枪压枪 | UI **辅助** 页 · [控制与弹道](assets/guide/controls.md) |
| 按需训练素材采集 | UI **采集** 页 · [训练指南](assets/guide/training.md) |
| 日志归档、GSI、KMBOX 与全局热键（含雷达身法 `E`） | UI **设置** 页 |
| 道具推荐菜单、参考卡、雷达锁色与采图 | 主机 OBS 插件（小键盘 `6` / 右键） · [道具指南](assets/guide/grenades.md) |
| 240FPS 同步录制与全模块离线复盘 | [XenRecorder](tools/recorder/README.md) · `py -3 -B scripts/review_run.py` · `scripts/post_match_pipeline.py` |

## 界面预览

以下为辅机当前生产版本 **6 个完整侧边栏页面**的实机配置截图（1180×900 浅色主题，2026-12-31 实采）：

<table>
  <tr>
    <th width="50%">概览（运行状态与分段延迟）</th>
    <th width="50%">检测（模型、后端与画面源）</th>
  </tr>
  <tr>
    <td><img src="assets/readme/ui-overview.png" alt="Xen 概览页：运行状态、延迟链路、帧与目标统计、实时算法遥测与录像同步"></td>
    <td><img src="assets/readme/ui-detection.png" alt="Xen 检测页：90K-v11n-0.3 模型、TensorRT 推理参数与 NDI 画面设置"></td>
  </tr>
  <tr>
    <th width="50%">瞄准（类人轨迹引擎与追踪控制）</th>
    <th width="50%">辅助（自动扳机、阶段二急停与压枪）</th>
  </tr>
  <tr>
    <td><img src="assets/readme/ui-aim.png" alt="Xen 瞄准页：核心手感、类人轨迹引擎、沙鹰三段式重瞄与搜索范围"></td>
    <td><img src="assets/readme/ui-auxiliary.png" alt="Xen 辅助页：自动扳机、阶段二移动点射循环急停与自动压枪"></td>
  </tr>
  <tr>
    <th width="50%">采集（训练素材目录与状态）</th>
    <th width="50%">设置（日志归档、安全门、KMBOX 与全局按键）</th>
  </tr>
  <tr>
    <td><img src="assets/readme/ui-collection.png" alt="Xen 采集页：采集状态、已保存计数与素材目录"></td>
    <td><img src="assets/readme/ui-settings.png" alt="Xen 设置页：详细运行记录、安全门、KMBOX NET 与雷达身法快捷键"></td>
  </tr>
</table>

## 实测案例

以下全部实录均采自 2026-12-31 局域网双机训练场及真实对局录像（规格与验证边界见[素材说明](assets/readme/showcase/README.md)）。

### 1. 自动压枪（7 枪 ILC + PCHIP 精调）

7 把主力全自动武器均在 CS2 私人靶场完成单趟 8 步标定、相位扫频、1 轮阻尼 ILC 残差迭代与 10 ms PCHIP 保形样条重采样，并全部通过黄金评分卡同场 A/B 门禁：

| 武器 | 现役版本 | 周期 / 相位 | 现役前 10 发 RMS | **新前 10 发 RMS** | 现役全匣 RMS | **新全匣 RMS (`Δ`)** | 平滑度 `accel_jump_max` 降幅 |
| :-- | :-- | --: | --: | --: | --: | --: | --: |
| **AK-47** | `r4` | `100 / 10 ms` | `9.76` | `11.39` | `14.34` | **`11.92` (`-2.42`)** | `-78%` |
| **M4A4** | `r4` | `90 / 10 ms` | `9.40` | **`5.88`** | `10.89` | **`7.84` (`-3.06`)** | `-67%` |
| **M4A1-S** | `r4` | `100 / 20 ms` | `8.10` | **`7.00`** | `10.48` | **`9.07` (`-1.41`)** | `-73%` |
| **FAMAS** | `r4` | `90 / 20 ms` | `12.00` | **`10.43`** | `13.43` | **`11.66` (`-1.78`)** | `-74%` |
| **Galil AR** | `r4` | `95 / 0 ms` | `12.64` | **`11.99`** | `22.11` | **`20.40` (`-1.71`)** | `-41%` |
| **MP9** | `r3` | `67 / 0 ms` | `9.45` | **`7.12`** | `30.48` | **`10.96` (`-19.52`)** | `-55%` |
| **MAC-10** | `r3` | `75 / 10 ms` | `10.55` | **`9.52`** | `14.98` | **`13.68` (`-1.30`)** | `-66%` |

| AK-47 精调压枪（`r4` 整匣实录） | M4A1-S 精调压枪（`r4` 整匣实录） |
| :--: | :--: |
| ![AK-47 r4 精调压枪训练场实录](assets/readme/showcase/recoil-ak47.gif) | ![M4A1-S r4 精调压枪训练场实录](assets/readme/showcase/recoil-m4a1s.gif) |

### 2. 急停开火循环（开火 → 走位 → 急停 → 开火）

基于阶段二六段纠正周期（`scripts/kmbox_net_client.ps1 -Mode cycle_fire` 配合 `sv_showimpacts 1; cl_showpos 1`），展示连续“站定开火 → 横移走位 → 自动反向急停 → 精准开火”6 发循环：

<p align="center">
  <img src="assets/readme/showcase/autostop-cycle-fire.gif" width="600" alt="AK-47 开火、走位、急停、开火 6 发循环实录"><br>
  AK-47 急停开火循环实录（原速，含 `cl_showpos` 速度显示与墙面弹着点）
</p>

### 3. 实战综合演示（已脱敏）

已对右上角击杀记录与画面下方中间玩家头像及昵称进行像素化 + 高斯模糊脱敏处理：

<p align="center">
  <img src="assets/readme/showcase/match-demo.gif" width="560" alt="脱敏实战综合演示片段"><br>
  实战精彩片段 GIF（8 秒原速预览） · <a href="assets/readme/showcase/match-demo.mp4">观看完整脱敏 MP4（22.9 秒，1280×720）</a>
</p>

### 4. 现役雷达身法演示（全部 8 条成功实录 · 含左侧 OBS 文字 HUD）

已移除旧版旋转跳 / Long Jump 历史视频，替换为当前现役 `cache/radar/movement-anchors.json` 中**全部 8 条启用路线**的成功落地实录（保留左侧完整 OBS 身法文字 HUD）：

| 地图 | ID | 路线名称 | 模式 | 落点验真 |
| :-- | :-- | :-- | :-- | :-- |
| `de_mirage` | `MH-MIRAGE-01-NEAR` | A包上A2 | `flying` | `z: -112.5 → 24.0`（完成） |
| `de_mirage` | `MH-MIRAGE-04` | 中路上VIP | `flying` | `z: -211.5 → -104.0`（完成） |
| `de_mirage` | `MH-MIRAGE-05` | 小道上VIP | `flying` | `x → -1196.3, z: -104.0`（完成） |
| `de_mirage` | `MH-MIRAGE-06` | B包上B2 | `flying` | `z: -96.0 → 16.0`（完成） |
| `de_mirage` | `MH-MIRAGE-11` | VIP上B小 | `flying` | `y: -985.0 → -398.1`（完成） |
| `de_mirage` | `MH-MIRAGE-12` | 拱门上B小 | `corner_snap` | `z: -198.9 → -104.7`（完成） |
| `de_mirage` | `MH-MIRAGE-14` | 中路过VIP上黑屋 | `corner_snap` | `x → -1136.1, z: 8.0`（完成） |
| `de_ancient` | `MH-ANCIENT-06` | VIP上跳台 | `corner_snap` | `y: 198.0 → -434.5`（完成） |

<table>
  <tr>
    <th width="50%">Mirage · A包上A2（flying）</th>
    <th width="50%">Mirage · 中路上VIP（flying）</th>
  </tr>
  <tr>
    <td><img src="assets/readme/showcase/movement-mirage-a-to-a2.gif" alt="Mirage A包上A2 成功实录"></td>
    <td><img src="assets/readme/showcase/movement-mirage-mid-to-vip.gif" alt="Mirage 中路上VIP 成功实录"></td>
  </tr>
  <tr>
    <th width="50%">Mirage · 小道上VIP（flying）</th>
    <th width="50%">Mirage · B包上B2（flying）</th>
  </tr>
  <tr>
    <td><img src="assets/readme/showcase/movement-mirage-cat-to-vip.gif" alt="Mirage 小道上VIP 成功实录"></td>
    <td><img src="assets/readme/showcase/movement-mirage-b-to-b2.gif" alt="Mirage B包上B2 成功实录"></td>
  </tr>
  <tr>
    <th width="50%">Mirage · VIP上B小（flying）</th>
    <th width="50%">Mirage · 拱门上B小（corner_snap）</th>
  </tr>
  <tr>
    <td><img src="assets/readme/showcase/movement-mirage-vip-to-cat.gif" alt="Mirage VIP上B小 成功实录"></td>
    <td><img src="assets/readme/showcase/movement-mirage-arch-to-cat.gif" alt="Mirage 拱门上B小 成功实录"></td>
  </tr>
  <tr>
    <th width="50%">Mirage · 中路过VIP上黑屋（corner_snap）</th>
    <th width="50%">Ancient · VIP上跳台（corner_snap）</th>
  </tr>
  <tr>
    <td><img src="assets/readme/showcase/movement-mirage-mid-to-ladder.gif" alt="Mirage 中路过VIP上黑屋 成功实录"></td>
    <td><img src="assets/readme/showcase/movement-ancient-vip-to-boost.gif" alt="Ancient VIP上跳台 成功实录"></td>
  </tr>
</table>

### 5. OBS 道具助手演示（推荐菜单 + 参考卡 + 自动视觉精对投掷）

展示 Mirage T 阵营在 `T家右楼梯` 站位使用 OBS 左侧道具推荐菜单选点、查看站位/瞄点参考卡，并通过 `↑` 触发 `hf_consensus` 视觉精对（`inliers=6/6`）与 `↓` 拉环松开自动投掷跳台烟的完整闭环：

<table>
  <tr>
    <th width="50%">OBS 道具推荐菜单（小键盘 6 / 右键）</th>
    <th width="50%">站位与瞄点参考卡 + 左侧提示文字</th>
  </tr>
  <tr>
    <td><img src="assets/readme/showcase/grenade-menu.png" alt="OBS 左侧道具推荐菜单截图：站位列表、站位图、瞄点图与投法"></td>
    <td><img src="assets/readme/showcase/grenade-card.png" alt="OBS 左侧道具参考卡与推荐文字截图"></td>
  </tr>
</table>

<p align="center">
  <img src="assets/readme/showcase/grenade-demo.gif" width="600" alt="OBS 道具自动视觉精对并投掷跳台烟实录"><br>
  道具助手动态实录：参考卡就绪 → <code>↑</code> 视觉精对锁定瞄点（<code>hf_consensus inliers=6/6</code>）→ <code>↓</code> 拉环松开投掷
</p>

<details>
<summary><strong>展开查看：历史追踪三模式对比（2026-09-29 · 死区 1.5 px · 软化区 30% / 20%）</strong></summary>

三段均按相同倍率放大准星附近画面，右上角叠加运行日志中的基础瞄点（绿点）→ 预测瞄点（橙圈）及像素距离：

- **基础追踪**：<img src="assets/readme/showcase/tracking.gif" width="680" alt="基础追踪">
- **基础＋补偿**：<img src="assets/readme/showcase/tracking-compensation.gif" width="680" alt="基础＋补偿">
- **基础＋补偿＋预测**：<img src="assets/readme/showcase/tracking-prediction.gif" width="680" alt="基础＋补偿＋预测">

</details>

## 数据与模型工作流

```mermaid
flowchart LR
    A[按需采集 / 离线抽帧] --> B[双强教师清洗仲裁]
    B --> C[人工批量审核]
    C --> D[冻结数据集]
    D --> E[训练候选模型]
    E --> F[黄金评分卡与独立评价]
    F --> G[显式采用或回滚]
```

双机部署中通常由**辅机负责实时采集与推理、主机负责训练与评价**；按对局划分集合防数据泄漏，候选模型通过 `scripts/golden_regression_scorecard.py` 与独立测试集评估后再由用户手动采用（完整操作见[训练指南](assets/guide/training.md)）。运行数据目录以程序根为基准：

| 目录 | 用途 |
| :-- | :-- |
| `models/` | ONNX 推理模型（现役 `95K-v11n-0.4.onnx`，保留 `90K-v11n-0.3.onnx` 回滚） |
| `cache/tensorrt/` | 按模型 SHA-256 前缀隔离的 TensorRT Engine 缓存 |
| `cache/recoil/` | 弹道档案（ILC+PCHIP / Schema 3）、武器实测周期、`active.json` 与回滚备份 |
| `cache/human-motion/` | 个人手感与运动学画像（`profile.json`，供 Aim 与道具精对共用） |
| `cache/movement/` | 雷达身法时间轴方案库（`plans/`） |
| `cache/radar/` & `cache/grenade/` | 雷达标定、身法锚点（`movement-anchors.json`）、道具方案与参考图 |
| `cache/datasets/` & `cache/model-workspace/` | 采集素材、审核数据、工作台设置（强绑定模型 SHA-256）与训练作业 |
| `cache/runtime/` & `logs/` | 运行报告、归档与应用日志 |

> 升级或清理前请勿盲删整个 `cache/`，应保留用户配置、模型、弹道、雷达、身法与凭据；测试临时产物与录像请先用 `scripts/clean_test_artifacts.ps1 -DryRun` 核对后清理。

## 构建与开发

核心技术栈：**C++20 · CMake 4.2+ · Visual Studio 2026 (MSVC) · ONNX Runtime 1.27.1 · TensorRT 10.16 · OpenCV 4.14 · Dear ImGui · spdlog · nlohmann/json**。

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
- **文档与防堆积检查**：`py -3 -X utf8 scripts/check_public_docs.py` 与 `python -I -B scripts/check_docs_hygiene.py`
- **测试产物清理**：`pwsh -NoProfile -File scripts/clean_test_artifacts.ps1 -DryRun`

完整依赖、SDK 矩阵、可执行目标与差量发布流程见[开发与诊断指南](assets/guide/development.md)。

## 仓库结构

```text
仓库根目录/
├── Xen/                         C++20 应用与核心业务模块（33 个子目录）
│   ├── app/                     应用入口、启动器与输入路由
│   ├── common/                  通用契约（angle、timing、session_envelope、winhttp_client）
│   ├── overlay/                 Dear ImGui 原生 6 页控制台与功能面板
│   ├── config/                  ConfigStore、解析、保存与校验
│   ├── capture/ & sender/       DXGI / UDP / XUDP / NDI 采集与双机发送端
│   ├── detector/                ONNX 推理、END_TO_END 解码、闪光与开镜守卫、TRT 缓存隔离
│   ├── aim/                     4×3 光流 + IMM 追踪、Schema 3 类人手运动学轨迹
│   ├── runtime/                 生命周期、队列、OutputLease 安全协调
│   ├── mouse/ & mouse_benchmark/键鼠后端（SendInput / KMBOX NET / MAKCU）与基准
│   ├── keyboard/                物理键态监听与热键路由
│   ├── trigger/                 自动扳机与 Aim 观测联动
│   ├── auto_stop/ & auto_stop_probe/ HUD 速度影子、六段纠正急停与双路径探针
│   ├── recoil/                  弹道库、ILC+PCHIP 执行与零均值守恒微拟人
│   ├── movement/                雷达身法（flying / corner_snap）与时间轴编排
│   ├── radar/                   小地图雷达定位与 5v5 零固定色表自动锁色
│   ├── grenade_alignment/       道具视觉精对、自动走位与 10-bin 速度包络
│   ├── grenade_web/             OBS 道具菜单与 HTTP 5015 内部接口
│   ├── weapon/                  武器资料、9 武器实测周期与 GSI
│   ├── data_collection/         游戏内按需素材采集
│   ├── video_collect/           离线视频转采集会话工具
│   ├── model_workspace/         审核、数据集、训练与候选管理
│   ├── input_training/          输入训练与评价模块
│   ├── source_context/ & clock_sync/ 双机焦点桥接与时钟同步
│   ├── debug/ & debug_session/  运行归档、调试会话与离线统计
│   ├── benchmark/ & platform/   性能基准与平台工具
│   └── log/ & crash/            异步日志与崩溃诊断
├── tools/                       独立主机工具与 OBS 插件
│   ├── obs_grenade_overlay/     OBS 道具菜单、雷达抓帧、左侧 HUD 与 SYNC 标记插件
│   ├── grenade_capture/         PgUp/PgDn 站位与瞄点采图作业
│   ├── recorder/                240FPS 独立 NVENC 录制与同步标记
│   └── smoke_plans/             烟雾初稿生成器与迁移脚本
├── scripts/                     构建、发布、双机验证、压枪 ILC、复盘与清理脚本
│   ├── auxiliary_worker_ctl.py  辅机优雅启停、差量部署与一键回滚
│   ├── cs2_practice_session.py  主机 CS2 私人训练场启停与切图
│   ├── recoil_schema3_harness.py / recoil_capture_schema3.py / recoil_scorecard.py
│   ├── fit_human_aim_profile.py / golden_regression_scorecard.py
│   ├── review_run.py / post_match_pipeline.py
│   ├── clean_test_artifacts.ps1 / check_docs_hygiene.py / check_public_docs.py
│   └── archive/                 已归档早期一次性脚本
├── tests/                       单元、集成、契约测试与 63 份历史专项验证报告
├── assets/
│   ├── config/                  完整发行默认配置
│   ├── guide/                   用户、工具、开发与发布指南
│   ├── movement/                身法固定启动方案与锚点配置
│   ├── readme/                  新版架构 SVG、6 页 UI 实机截图与最新实录 GIF/MP4
│   ├── recoil/                  弹道导入说明与清单
│   ├── weapon_fire_intervals.json 九把核心武器实测射击周期表
│   └── p3-cycle-profiles.json   阶段二急停六段纠正周期表（r6）
├── .github/                     文档 CI 工作流、Issue 与 PR 模板
├── CMakeLists.txt               依赖、目标与 CTest 登记
└── README.md / CONTRIBUTING.md / SUPPORT.md / SECURITY.md / LICENSE
```

`docs/`、`AGENTS.md` 与 `.agents/` 仅本地维护；`build/`、`cache/`、`logs/`、`runs/`、`temp/`、`tmp/` 和本机 `config.ini` 不进入公开源码。

## 使用指南

| 指南 | 内容 |
| :-- | :-- |
| [采集、审核与模型训练](assets/guide/training.md) | 按需采图、离线抽帧、双强教师清洗、黄金评分卡与训练评价。 |
| [瞄准、辅助与弹道](assets/guide/controls.md) | Schema 3 类人瞄准、阶段二急停/扳机、9 武器周期与 7 枪 ILC+PCHIP 弹道。 |
| [身法指南](assets/guide/movement.md) | 现役 8 条雷达身法路线（`flying` / `corner_snap`）、手动时间轴编排与触发核对。 |
| [OBS 道具菜单与找点](assets/guide/grenades.md) | 主机 OBS 菜单、雷达锁色、自动走位、10-bin 精对、24 套投法与 PgUp/PgDn 采图。 |
| [录制、分析与实验工具](assets/guide/tools.md) | 输入评价、有界设备探针、离线复盘与双机验证命令参数。 |
| [构建与开发](assets/guide/development.md) | 依赖配置、可执行目标、脚本导航、发布布局与诊断。 |
| [更新记录](assets/guide/releases/2026-12-31.md) · [测试报告索引](tests/README.md) | 近期主线演进与各日期历史专项验证记录。 |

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

感谢 ONNX Runtime、OpenCV、Dear ImGui、spdlog、SimpleIni、nlohmann/json 及相关开源项目。

Xen 原创源码及随附文档采用 [MIT License](LICENSE)；第三方依赖、SDK、模型权重及独立目录（如 `tools/obs_grenade_overlay`、`tools/recorder` 的 GPL-2.0-or-later）继续遵循各自许可证。
