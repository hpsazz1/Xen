#!/usr/bin/env python3
"""从 cache/radar/spawns.json 生成逐号位验证 cfg。

用法（辅机）：
  python scripts/generate_spawn_verify_cfg.py --map mirage
  # 生成 cache/radar/spawn-verify-mirage.cfg，复制到 CS2 cfg 目录
  # 游戏内：exec spawn-verify-mirage
  # 控制台输入 vT1 / vCT1 ... 即可传送到候选出生点；随后打开 OBS 菜单核对徽标。

只读 spawns.json 和地图候选坐标，不联网；cfg 中的 setpos 需要你手动执行，
脚本不自动发送任何游戏命令。
"""
from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path


def build(spawns: dict, map_name: str, angle_yaw: float) -> list[str]:
    maps = spawns.get("maps", {})
    if map_name not in maps:
        raise SystemExit(f"[失败] spawns.json 没有地图 {map_name}")
    lines = [f"// Xen 雷达出生点验证：{map_name}；候选坐标未人工验证", "echo [Xen] 逐号位验证开始"]
    aliases = 0
    for team in ("T", "CT"):
        slots = maps[map_name].get(team, {})
        for slot in sorted(slots, key=int):
            point = slots[slot]
            alias = f"v{team}{slot}"
            lines.append(
                f'alias "{alias}" "setpos {point["x"]:.3f} {point["y"]:.3f} {point["z"]:.3f};'
                f'setang 0 {angle_yaw:.1f} 0;say [Xen] 候选 {team}{slot}"'
            )
            aliases += 1
            lines.append(f'echo "  {alias} -> {team}{slot} ({point["x"]:.1f},{point["y"]:.1f},{point["z"]:.1f})"')
    return lines, aliases


def main() -> int:
    parser = argparse.ArgumentParser(description="生成出生点验证 cfg")
    parser.add_argument("--spawns", type=Path, default=Path("cache/radar/spawns.json"))
    parser.add_argument("--map", required=True, help="短名，例如 mirage / dust2")
    parser.add_argument("--output", type=Path, help="默认 cache/radar/spawn-verify-<map>.cfg")
    parser.add_argument("--yaw", type=float, default=90.0, help="传送后的朝向（默认90）")
    args = parser.parse_args()
    try:
        spawns = json.loads(args.spawns.read_text(encoding="utf-8"))
    except (OSError, ValueError) as error:
        print(f"[失败] 读取 {args.spawns} 失败：{error}")
        return 1
    lines, aliases = build(spawns, args.map, args.yaw)
    output = args.output or Path("cache/radar") / f"spawn-verify-{args.map}.cfg"
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text("\n".join(lines) + "\n", encoding="utf-8")
    print(f"已写入 {output}：{aliases} 个号位")
    print("游戏内 exec 后，输入 vT1 / vCT1 ... 传送；再打开 OBS 菜单核对徽标。")
    return 0


if __name__ == "__main__":
    sys.exit(main())
