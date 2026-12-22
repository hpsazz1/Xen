#!/usr/bin/env python3
"""私训设备探针的 Python 入口。沿用唯一的 PowerShell 协议、监护和释放逻辑。"""
import argparse
import subprocess
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--config", required=True)
    parser.add_argument("--output", required=True)
    parser.add_argument("--guard-file", required=True)
    parser.add_argument("--allow-physical-output", action="store_true", required=True)
    parser.add_argument("mode", choices=["tap", "strafe_fire", "spray"])
    options = {
        "shots": "Shots", "interval-ms": "IntervalMs", "hold-ms": "HoldMs",
        "move-ms": "MoveMs", "counter-hold-ms": "CounterHoldMs", "shot-delay-ms": "ShotDelayMs",
        "duration-ms": "DurationMs", "direction": "Direction", "events-json": "EventsJson",
    }
    for name in options:
        parser.add_argument("--" + name, type=str if name in ("direction", "events-json") else int)
    parser.add_argument("--release-before-shot", action="store_true")
    args = parser.parse_args()
    command = ["powershell.exe", "-NoProfile", "-NonInteractive", "-File", str(Path(__file__).with_suffix(".ps1")),
               "-ConfigPath", args.config, "-OutputPath", args.output, "-Mode", args.mode,
               "-GuardFile", args.guard_file, "-AllowPhysicalOutput"]
    for name, key in options.items():
        value = getattr(args, name.replace("-", "_"))
        if value is not None:
            command.extend(["-" + key, str(value)])
    if args.release_before_shot:
        command.append("-ReleaseBeforeShot")
    return subprocess.run(command, check=False).returncode


if __name__ == "__main__":
    raise SystemExit(main())
