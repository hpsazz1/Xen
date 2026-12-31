# 实测案例素材说明

2026-12-31 全面刷新：除保留历史追踪三模式对比外，压枪、急停开火循环、脱敏实战演示、现役 8 条雷达身法及 OBS 道具助手素材均于 2026-12-31 在双机环境重新采集。

## 压枪与急停开火（2026-12-31）

| 文件 | 内容 | 备注 |
| :-- | :-- | :-- |
| [recoil-ak47.gif](recoil-ak47.gif) | AK-47 现役 `r4` 曲线整匣压枪实录 | CS2 私人训练场，`sv_showimpacts 1`，KMBOX NET 输出 |
| [recoil-m4a1s.gif](recoil-m4a1s.gif) | M4A1-S 现役 `r4` 曲线整匣压枪实录 | 同上 |
| [autostop-cycle-fire.gif](autostop-cycle-fire.gif) | AK-47 开火 → 左移 → 反向急停 → 开火 6 发循环 | `cl_showpos 1` 显示速度归零与墙面弹着点 |

## 实战综合演示（2026-12-31 · 已脱敏）

| 文件 | 内容 | 规格 |
| :-- | :-- | :-- |
| [match-demo.mp4](match-demo.mp4) | 完整实战演示（22.9 秒，无音频） | `1280×720`，30 fps，H.264 |
| [match-demo.gif](match-demo.gif) | 精彩片段预览（原视频 7–15 秒） | `480×270`，10 fps，原速 |

已对右上角击杀记录与画面下方中间玩家头像及昵称施加像素化 + 高斯模糊脱敏处理。

## 现役雷达身法演示（2026-12-31 · 全 8 条成功案例）

全部采自辅机现役 `cache/radar/movement-anchors.json` 启用路线，保留左侧 OBS 身法文字 HUD，均经 `getpos` 与末尾帧核实成功到达目标区域；旧版旋转跳 / Long Jump 历史 GIF 已移除。

| 文件 | 地图 | ID | 路线 | 模式 |
| :-- | :-- | :-- | :-- | :-- |
| [movement-mirage-a-to-a2.gif](movement-mirage-a-to-a2.gif) | `de_mirage` | `MH-MIRAGE-01-NEAR` | A包上A2 | `flying` |
| [movement-mirage-mid-to-vip.gif](movement-mirage-mid-to-vip.gif) | `de_mirage` | `MH-MIRAGE-04` | 中路上VIP | `flying` |
| [movement-mirage-cat-to-vip.gif](movement-mirage-cat-to-vip.gif) | `de_mirage` | `MH-MIRAGE-05` | 小道上VIP | `flying` |
| [movement-mirage-b-to-b2.gif](movement-mirage-b-to-b2.gif) | `de_mirage` | `MH-MIRAGE-06` | B包上B2 | `flying` |
| [movement-mirage-vip-to-cat.gif](movement-mirage-vip-to-cat.gif) | `de_mirage` | `MH-MIRAGE-11` | VIP上B小 | `flying` |
| [movement-mirage-arch-to-cat.gif](movement-mirage-arch-to-cat.gif) | `de_mirage` | `MH-MIRAGE-12` | 拱门上B小 | `corner_snap` |
| [movement-mirage-mid-to-ladder.gif](movement-mirage-mid-to-ladder.gif) | `de_mirage` | `MH-MIRAGE-14` | 中路过VIP上黑屋 | `corner_snap` |
| [movement-ancient-vip-to-boost.gif](movement-ancient-vip-to-boost.gif) | `de_ancient` | `MH-ANCIENT-06` | VIP上跳台 | `corner_snap` |

## OBS 道具助手演示（2026-12-31）

| 文件 | 内容 |
| :-- | :-- |
| [grenade-menu.png](grenade-menu.png) | 主机 OBS 左侧道具推荐菜单（站位列表、站位图、瞄点图与投法） |
| [grenade-card.png](grenade-card.png) | 站位就绪后左侧 OBS 参考卡与推荐文字提示 |
| [grenade-demo.gif](grenade-demo.gif) | Mirage T 阵营 `T右楼梯 跳台烟`：参考卡 → `↑` 视觉精对（`hf_consensus inliers=6/6`）→ `↓` 拉环松开投掷 |

## 历史追踪模块展示（2026-09-29）

| 文件 | 模式 | 原录像截取区间 |
| :-- | :-- | :-- |
| [tracking.gif](tracking.gif) | 基础追踪 | 1–6 秒 |
| [tracking-compensation.gif](tracking-compensation.gif) | 基础＋补偿 | 2–7 秒 |
| [tracking-prediction.gif](tracking-prediction.gif) | 基础＋补偿＋预测 | 16–21 秒 |

三段均为 2026-09-29 历史素材（`768×432`，10 fps，原速 5 秒），保留作追踪模式示意；游戏画面及相关素材的权利归各自权利人。
