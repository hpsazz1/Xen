#!/usr/bin/env python3
"""辅机 (xen-aux) Worker/Launcher 优雅启停、原子差量部署与回滚正式复用入口。

设计防线：
- 停止辅机 Worker 时严禁盲目 Stop-Process -Force：通过 invoke_auxiliary_powershell.ps1 -RequireAdministrator
  在辅机交互桌面会话（Session 1，RunLevel Highest）精确绑定窗口类 XenCodexOverlay + 窗口标题
  'Xen Precision Runtime' + Xen.exe 路径与 PID，发送 WM_CLOSE (0x0010) 优雅退出并确认 5013/5015 端口释放。
- 启动辅机生产环境统一走计划任务 XenRestartNow，确认 5013/5015 监听就绪与 context.json 可读。
- 差量部署复用正式 scripts/apply_worker_delta.ps1（先 -CheckOnly 再原子替换，自动生成 rollback.json 与 backup-*），
  显式保护 config.ini 与 cache/model-workspace/settings.json 字节哈希不变，并为远端执行的 PS1 写入 UTF-8 BOM
  兼容 Windows PowerShell 5.1。
"""
from __future__ import annotations

import argparse
import base64
from datetime import datetime, timezone
import hashlib
import json
import shutil
import subprocess
import sys
import tempfile
import time
import urllib.request
import uuid
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
AUX_HOST_DEFAULT = "xen-aux"
AUX_SMB_ROOT = Path(r"\\192.168.3.20\XenLab$")
AUX_LOCAL_PACKAGE = r"C:\XenLab\releases\Xen-current"
AUX_SMB_PACKAGE = AUX_SMB_ROOT / "releases" / "Xen-current"
AUX_LOCAL_TEMP = r"C:\XenLab\temp\worker-lifecycle"
AUX_SMB_TEMP = AUX_SMB_ROOT / "temp" / "worker-lifecycle"
CONTEXT_URL_DEFAULT = "http://192.168.3.20:5015/context.json"
INVOKE_AUX_PS1 = ROOT / "scripts" / "invoke_auxiliary_powershell.ps1"
APPLY_DELTA_PS1 = ROOT / "scripts" / "apply_worker_delta.ps1"
PATH_SAFETY_PSM1 = ROOT / "scripts" / "path_safety.psm1"


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while chunk := f.read(1 << 20):
            h.update(chunk)
    return h.hexdigest().lower()


def run_ssh_ps(ps_code: str, ssh_host: str = AUX_HOST_DEFAULT, timeout_s: float = 45.0) -> str:
    wrapped = (
        "$ErrorActionPreference='Stop'; "
        "$ProgressPreference='SilentlyContinue'; "
        "$global:LASTEXITCODE=0; "
        "[Console]::OutputEncoding=[Text.UTF8Encoding]::new($false); "
        "$OutputEncoding=[Console]::OutputEncoding;\n"
        + ps_code
    )
    encoded = base64.b64encode(wrapped.encode("utf-16le")).decode("ascii")
    res = subprocess.run(
        [
            "ssh", "-o", "BatchMode=yes", "-o", "StrictHostKeyChecking=yes",
            "-o", "ConnectTimeout=6", ssh_host,
            "powershell.exe", "-NoProfile", "-NonInteractive", "-OutputFormat", "Text", "-EncodedCommand", encoded,
        ],
        capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=timeout_s, check=False,
    )
    if res.returncode != 0:
        detail = f"stdout={res.stdout.strip()} | stderr={res.stderr.strip()}"
        raise RuntimeError(f"辅机 SSH 命令失败 (exit={res.returncode}): {detail[:500]}")
    return res.stdout.strip()


def query_aux_status(ssh_host: str = AUX_HOST_DEFAULT, package_local: str = AUX_LOCAL_PACKAGE,
                     context_url: str = CONTEXT_URL_DEFAULT) -> dict:
    ps = f"""
$pkg = '{package_local}'
$procs = @(Get-Process -Name Xen,XenLauncher,auto_stop_counterpulse -ErrorAction SilentlyContinue | ForEach-Object {{
    [ordered]@{{ name=$_.ProcessName; pid=$_.Id; session_id=$_.SessionId; path=$_.Path }}
}})
$ports = @(Get-NetTCPConnection -LocalPort 5013,5015 -State Listen -ErrorAction SilentlyContinue | ForEach-Object {{
    [ordered]@{{ port=[int]$_.LocalPort; owning_pid=[int]$_.OwningProcess }}
}})
function HashOrNull([string]$rel) {{
    $p = Join-Path $pkg $rel
    if (Test-Path -LiteralPath $p -PathType Leaf) {{ return (Get-FileHash -LiteralPath $p -Algorithm SHA256).Hash.ToLowerInvariant() }}
    return $null
}}
[ordered]@{{
    package_root = $pkg
    processes = $procs
    listening_ports = $ports
    hashes = [ordered]@{{
        xen_exe = HashOrNull 'runtimes\\nvidia\\Xen.exe'
        config_ini = HashOrNull 'config.ini'
        settings_json = HashOrNull 'cache\\model-workspace\\settings.json'
        manifest_json = HashOrNull 'manifest.json'
        worker_update_json = HashOrNull 'tools\\acceptance\\WORKER-UPDATE.json'
    }}
}} | ConvertTo-Json -Depth 6 -Compress
"""
    status = json.loads(run_ssh_ps(ps, ssh_host=ssh_host))
    try:
        raw_ctx = urllib.request.urlopen(context_url, timeout=2.5).read().decode("utf-8", errors="replace")
        ctx = json.loads(raw_ctx)
        status["context"] = {
            "reachable": True,
            "valid": ctx.get("valid"),
            "map": ctx.get("map"),
            "team": ctx.get("team"),
            "round_phase": ctx.get("round_phase"),
            "held_weapon": (ctx.get("held_weapon") or {}).get("raw") if isinstance(ctx.get("held_weapon"), dict) else None,
        }
    except Exception as exc:
        status["context"] = {"reachable": False, "error": type(exc).__name__}
    return status


def graceful_stop_worker(ssh_host: str = AUX_HOST_DEFAULT, package_local: str = AUX_LOCAL_PACKAGE) -> dict:
    cur = query_aux_status(ssh_host=ssh_host, package_local=package_local)
    xen_procs = [p for p in cur.get("processes", []) if p.get("name") in ("Xen", "XenLauncher")]
    if not xen_procs and not cur.get("listening_ports"):
        return {"already_stopped": True, "status": cur}

    run_id = "stop-" + datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ") + "-" + uuid.uuid4().hex[:8]
    AUX_SMB_TEMP.mkdir(parents=True, exist_ok=True)
    smb_run_dir = AUX_SMB_TEMP / run_id
    smb_run_dir.mkdir(parents=True, exist_ok=False)
    local_run_dir = AUX_LOCAL_TEMP + "\\" + run_id

    expected_xen = package_local.rstrip("\\/") + r"\runtimes\nvidia\Xen.exe"
    close_payload = f"""
$ErrorActionPreference = 'Stop'
Add-Type @"
using System;
using System.Runtime.InteropServices;
public static class XenWin32Close {{
    [DllImport("user32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    public static extern IntPtr FindWindow(string lpClassName, string lpWindowName);
    [DllImport("user32.dll", SetLastError = true)]
    public static extern uint GetWindowThreadProcessId(IntPtr hWnd, out uint lpdwProcessId);
    [DllImport("user32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    public static extern bool PostMessage(IntPtr hWnd, uint Msg, IntPtr wParam, IntPtr lParam);
}}
"@
$expected = [IO.Path]::GetFullPath('{expected_xen}')
$workers = @(Get-Process -Name Xen -ErrorAction SilentlyContinue)
if ($workers.Count -gt 1) {{ throw "多个 Xen 进程并存，拒绝关闭: $($workers.Count)" }}
if ($workers.Count -eq 1) {{
    $w = $workers[0]
    if ([IO.Path]::GetFullPath($w.Path) -ine $expected) {{ throw "Xen 路径不匹配: $($w.Path)" }}
    $hwnd = [XenWin32Close]::FindWindow('XenCodexOverlay', 'Xen Precision Runtime')
    if ($hwnd -eq [IntPtr]::Zero) {{ throw '未找到 XenCodexOverlay / Xen Precision Runtime 窗口句柄' }}
    [uint32]$winPid = 0
    $null = [XenWin32Close]::GetWindowThreadProcessId($hwnd, [ref]$winPid)
    if ($winPid -ne [uint32]$w.Id) {{ throw "窗口 PID ($winPid) 与 Xen PID ($($w.Id)) 不一致" }}
    if (-not [XenWin32Close]::PostMessage($hwnd, 0x0010, [IntPtr]::Zero, [IntPtr]::Zero)) {{
        throw 'PostMessage(WM_CLOSE) 调用失败'
    }}
}}
$deadline = [DateTime]::UtcNow.AddSeconds(20)
while ([DateTime]::UtcNow -lt $deadline) {{
    $rem = @(Get-Process -Name Xen,XenLauncher -ErrorAction SilentlyContinue)
    $ports = @(Get-NetTCPConnection -LocalPort 5013,5015 -State Listen -ErrorAction SilentlyContinue)
    if ($rem.Count -eq 0 -and $ports.Count -eq 0) {{
        [IO.File]::WriteAllText((Join-Path $env:XEN_AUXILIARY_RUN_DIRECTORY 'closed.json'), '{{"closed":true}}')
        exit 0
    }}
    Start-Sleep -Milliseconds 200
}}
throw '等待 Xen / XenLauncher 退出或 5013/5015 端口释放超时'
"""
    with tempfile.NamedTemporaryFile("w", suffix=".ps1", encoding="utf-8-sig", delete=False) as tf:
        tf.write(close_payload)
        payload_file = Path(tf.name)

    try:
        subprocess.run(
            [
                "powershell.exe", "-NoProfile", "-ExecutionPolicy", "Bypass",
                "-File", str(INVOKE_AUX_PS1),
                "-SshHost", ssh_host,
                "-RequireAdministrator",
                "-Mode", "Start",
                "-RunDirectory", local_run_dir,
                "-ScriptPath", str(payload_file),
                "-TimeoutSeconds", "35",
            ],
            check=True, capture_output=True, text=True, encoding="utf-8", errors="replace",
        )
        deadline = time.monotonic() + 32.0
        final_task = None
        while time.monotonic() < deadline:
            r = subprocess.run(
                [
                    "powershell.exe", "-NoProfile", "-ExecutionPolicy", "Bypass",
                    "-File", str(INVOKE_AUX_PS1),
                    "-SshHost", ssh_host,
                    "-RequireAdministrator",
                    "-Mode", "Status",
                    "-RunDirectory", local_run_dir,
                ],
                check=True, capture_output=True, text=True, encoding="utf-8", errors="replace",
            )
            st = json.loads(r.stdout)
            if st.get("status") not in ("running", "not_started_or_failed"):
                final_task = st
                break
            time.sleep(0.5)
        subprocess.run(
            [
                "powershell.exe", "-NoProfile", "-ExecutionPolicy", "Bypass",
                "-File", str(INVOKE_AUX_PS1),
                "-SshHost", ssh_host,
                "-RequireAdministrator",
                "-Mode", "Recover",
                "-RunDirectory", local_run_dir,
            ],
            check=False, capture_output=True, text=True, encoding="utf-8", errors="replace",
        )
    finally:
        payload_file.unlink(missing_ok=True)
        shutil.rmtree(smb_run_dir, ignore_errors=True)

    after = query_aux_status(ssh_host=ssh_host, package_local=package_local)
    still = [p for p in after.get("processes", []) if p.get("name") in ("Xen", "XenLauncher")]
    if still or after.get("listening_ports"):
        raise RuntimeError(f"优雅关闭辅机 Worker 未完成: task={final_task}, status={after}")
    return {"already_stopped": False, "task": final_task, "status": after}


def start_worker(ssh_host: str = AUX_HOST_DEFAULT, package_local: str = AUX_LOCAL_PACKAGE,
                 wait_seconds: float = 25.0) -> dict:
    run_ssh_ps("Start-ScheduledTask -TaskName 'XenRestartNow'", ssh_host=ssh_host)
    deadline = time.monotonic() + wait_seconds
    last_st = {}
    while time.monotonic() < deadline:
        last_st = query_aux_status(ssh_host=ssh_host, package_local=package_local)
        xen_pids = {p["pid"] for p in last_st.get("processes", []) if p.get("name") == "Xen"}
        ports = {p["port"]: p["owning_pid"] for p in last_st.get("listening_ports", [])}
        if xen_pids and 5013 in ports and 5015 in ports and ports[5013] in xen_pids and ports[5015] in xen_pids:
            return last_st
        time.sleep(0.75)
    raise RuntimeError(f"启动 XenRestartNow 后在 {wait_seconds}s 内未观察到 5013/5015 就绪: {last_st}")


def git_head_info() -> tuple[str, bool]:
    head = subprocess.run(
        ["git", "-C", str(ROOT), "rev-parse", "HEAD"],
        capture_output=True, text=True, encoding="utf-8", errors="replace", check=True,
    ).stdout.strip()
    dirty = bool(
        subprocess.run(
            ["git", "-C", str(ROOT), "status", "--porcelain", "--untracked-files=no"],
            capture_output=True, text=True, encoding="utf-8", errors="replace", check=True,
        ).stdout.strip()
    )
    return head, dirty


def deploy_worker_delta(
    *,
    worker_binary: Path,
    task_id: str,
    ssh_host: str = AUX_HOST_DEFAULT,
    package_smb: Path = AUX_SMB_PACKAGE,
    package_local: str = AUX_LOCAL_PACKAGE,
    restart_after: bool = True,
) -> dict:
    worker_binary = worker_binary.resolve()
    if not worker_binary.exists():
        raise FileNotFoundError(f"未找到候选 Worker 二进制: {worker_binary}")
    identity_path = worker_binary.with_name(worker_binary.name + ".identity.json")
    if not identity_path.exists():
        raise FileNotFoundError(f"缺少构建身份文件: {identity_path}")

    new_xen_sha = sha256_file(worker_binary)
    new_xen_len = worker_binary.stat().st_size
    identity_sha = sha256_file(identity_path)
    head_commit, is_dirty = git_head_info()

    before = query_aux_status(ssh_host=ssh_host, package_local=package_local)
    cfg_sha = before["hashes"]["config_ini"]
    settings_sha = before["hashes"]["settings_json"]
    prev_xen_sha = before["hashes"]["xen_exe"]
    prev_manifest_sha = before["hashes"]["manifest_json"]
    prev_wu_sha = before["hashes"]["worker_update_json"] or ""
    if not cfg_sha or not settings_sha or not prev_xen_sha or not prev_manifest_sha:
        raise RuntimeError(f"辅机基包缺少必需文件哈希，拒绝差量部署: {before['hashes']}")

    stage_name = ".worker-delta-" + uuid.uuid4().hex
    stage_smb = package_smb / stage_name
    (stage_smb / "runtimes" / "nvidia").mkdir(parents=True, exist_ok=False)
    (stage_smb / "tools" / "acceptance").mkdir(parents=True, exist_ok=True)
    (stage_smb / "scripts").mkdir(parents=True, exist_ok=True)

    shutil.copy2(worker_binary, stage_smb / "runtimes" / "nvidia" / "Xen.exe")
    if sha256_file(stage_smb / "runtimes" / "nvidia" / "Xen.exe") != new_xen_sha:
        raise RuntimeError("SMB 传输 Xen.exe 哈希不一致")

    wu_src = package_smb / "tools" / "acceptance" / "WORKER-UPDATE.json"
    if wu_src.exists():
        worker_update_obj = json.loads(wu_src.read_text(encoding="utf-8-sig"))
    else:
        worker_update_obj = {
            "schema": 1,
            "base_package": {
                "path": str(package_smb),
                "git_commit": head_commit,
                "manifest_sha256": prev_manifest_sha,
            },
            "inherited_files_identity": "base_package.manifest_sha256",
            "overridden_files": ["runtimes/nvidia/Xen.exe"],
            "inherited_payload_hashes_verified": False,
        }
    worker_update_obj["updated_components"] = [
        {
            "runtime": "nvidia",
            "path": "runtimes/nvidia/Xen.exe",
            "git_commit": head_commit,
            "git_dirty": is_dirty,
            "sha256": new_xen_sha,
            "artifact_identity_sha256": identity_sha,
        }
    ]
    worker_update_obj["task"] = task_id
    staged_wu = stage_smb / "tools" / "acceptance" / "WORKER-UPDATE.json"
    staged_wu.write_text(
        json.dumps(worker_update_obj, ensure_ascii=False, indent=2) + "\n",
        encoding="utf-8",
        newline="\n",
    )
    new_wu_sha = sha256_file(staged_wu)
    new_wu_len = staged_wu.stat().st_size

    manifest_src = package_smb / "manifest.json"
    old_manifest = json.loads(manifest_src.read_text(encoding="utf-8-sig"))
    new_files = []
    matched_xen = False
    matched_wu = False
    for entry in old_manifest.get("files", []):
        rel = str(entry.get("path", ""))
        if rel.lower().startswith("tools/voice-switch/"):
            continue
        item = dict(entry)
        if rel == "runtimes/nvidia/Xen.exe":
            item["sha256"] = new_xen_sha
            item["size"] = new_xen_len
            matched_xen = True
        elif rel == "tools/acceptance/WORKER-UPDATE.json":
            item["sha256"] = new_wu_sha
            item["size"] = new_wu_len
            matched_wu = True
        new_files.append(item)
    if not matched_xen:
        raise RuntimeError("辅机 manifest.json 中未找到 runtimes/nvidia/Xen.exe 条目")
    if not matched_wu:
        new_files.append({"path": "tools/acceptance/WORKER-UPDATE.json", "sha256": new_wu_sha, "size": new_wu_len})

    manifest_obj = {
        "schema": old_manifest["schema"],
        "product": old_manifest["product"],
        "git_commit": head_commit,
        "runtimes": old_manifest["runtimes"],
        "files": new_files,
    }
    staged_manifest = stage_smb / "manifest.json"
    staged_manifest.write_text(
        json.dumps(manifest_obj, ensure_ascii=False, indent=2) + "\n",
        encoding="utf-8",
        newline="\n",
    )
    new_manifest_sha = sha256_file(staged_manifest)

    delta_obj = {
        "schema": 1,
        "runtime": "nvidia",
        "files": [
            {"path": "runtimes/nvidia/Xen.exe", "old_sha256": prev_xen_sha, "new_sha256": new_xen_sha},
            {"path": "tools/acceptance/WORKER-UPDATE.json", "old_sha256": prev_wu_sha, "new_sha256": new_wu_sha},
            {"path": "manifest.json", "old_sha256": prev_manifest_sha, "new_sha256": new_manifest_sha},
        ],
        "protected_files": [
            {"path": "config.ini", "sha256": cfg_sha},
            {"path": "cache/model-workspace/settings.json", "sha256": settings_sha},
        ],
    }
    (stage_smb / "delta.json").write_text(
        json.dumps(delta_obj, ensure_ascii=False, indent=2) + "\n",
        encoding="utf-8",
        newline="\n",
    )

    # Windows PowerShell 5.1 读取含中文脚本需要 UTF-8 BOM，同时附带同目录 path_safety.psm1
    for ps_file in (APPLY_DELTA_PS1, PATH_SAFETY_PSM1):
        txt = ps_file.read_text(encoding="utf-8-sig")
        (stage_smb / "scripts" / ps_file.name).write_text(txt, encoding="utf-8-sig", newline="\r\n")

    graceful_stop_worker(ssh_host=ssh_host, package_local=package_local)

    apply_script_local = f"{package_local}\\{stage_name}\\scripts\\apply_worker_delta.ps1"
    check_out = run_ssh_ps(
        f"& '{apply_script_local}' -PackageRoot '{package_local}' -StageName '{stage_name}' -CheckOnly",
        ssh_host=ssh_host,
    )
    apply_out = run_ssh_ps(
        f"& '{apply_script_local}' -PackageRoot '{package_local}' -StageName '{stage_name}'",
        ssh_host=ssh_host,
    )

    after = start_worker(ssh_host=ssh_host, package_local=package_local) if restart_after else query_aux_status(
        ssh_host=ssh_host, package_local=package_local
    )
    if after["hashes"]["xen_exe"] != new_xen_sha:
        raise RuntimeError(f"回读 Xen.exe SHA-256 不匹配: expected={new_xen_sha}, actual={after['hashes']['xen_exe']}")
    if after["hashes"]["config_ini"] != cfg_sha:
        raise RuntimeError("部署后 config.ini SHA-256 发生意外变化")
    if settings_sha and after["hashes"]["settings_json"] != settings_sha:
        raise RuntimeError("部署后 settings.json SHA-256 发生意外变化")

    return {
        "stage_name": stage_name,
        "previous_xen_sha256": prev_xen_sha,
        "deployed_xen_sha256": new_xen_sha,
        "check_only": check_out,
        "applied": apply_out,
        "post_status": after,
    }


def rollback_worker_delta(
    *,
    stage_name: str,
    ssh_host: str = AUX_HOST_DEFAULT,
    package_local: str = AUX_LOCAL_PACKAGE,
    restart_after: bool = True,
) -> dict:
    graceful_stop_worker(ssh_host=ssh_host, package_local=package_local)
    apply_script_local = f"{package_local}\\{stage_name}\\scripts\\apply_worker_delta.ps1"
    rb_out = run_ssh_ps(
        f"& '{apply_script_local}' -PackageRoot '{package_local}' -StageName '{stage_name}' -Rollback",
        ssh_host=ssh_host,
    )
    after = start_worker(ssh_host=ssh_host, package_local=package_local) if restart_after else query_aux_status(
        ssh_host=ssh_host, package_local=package_local
    )
    return {"stage_name": stage_name, "rollback": rb_out, "post_status": after}


def main() -> int:
    ap = argparse.ArgumentParser(description="辅机 Xen Worker 优雅启停、原子差量部署与回滚正式入口")
    ap.add_argument("--ssh-host", default=AUX_HOST_DEFAULT)
    ap.add_argument("--package-local", default=AUX_LOCAL_PACKAGE)
    sub = ap.add_subparsers(dest="subcmd", required=True)

    sub.add_parser("status", help="查询辅机进程、端口、关键文件 SHA-256 与 5015 context.json")
    sub.add_parser("stop", help="绑定窗口类+标题+PID 发送 WM_CLOSE 优雅停止辅机 Xen/XenLauncher")
    sub.add_parser("start", help="通过 XenRestartNow 启动辅机生产 Worker 并等待 5013/5015 就绪")
    sub.add_parser("restart", help="优雅停止后重新启动辅机生产 Worker")

    p_dep = sub.add_parser("deploy-delta", help="差量部署候选 Xen.exe 到辅机（含备份与回读核验）")
    p_dep.add_argument("--worker-binary", type=Path, default=ROOT / "build" / "nvidia" / "Release" / "Xen.exe")
    p_dep.add_argument("--task-id", required=True)
    p_dep.add_argument("--no-restart", action="store_true")

    p_rb = sub.add_parser("rollback", help="按指定 .worker-delta-<hex> 回滚辅机 Worker")
    p_rb.add_argument("--stage", required=True)
    p_rb.add_argument("--no-restart", action="store_true")

    args = ap.parse_args()

    if args.subcmd == "status":
        print(json.dumps(query_aux_status(args.ssh_host, args.package_local), ensure_ascii=False, indent=2))
        return 0
    if args.subcmd == "stop":
        print(json.dumps(graceful_stop_worker(args.ssh_host, args.package_local), ensure_ascii=False, indent=2))
        return 0
    if args.subcmd == "start":
        print(json.dumps(start_worker(args.ssh_host, args.package_local), ensure_ascii=False, indent=2))
        return 0
    if args.subcmd == "restart":
        graceful_stop_worker(args.ssh_host, args.package_local)
        print(json.dumps(start_worker(args.ssh_host, args.package_local), ensure_ascii=False, indent=2))
        return 0
    if args.subcmd == "deploy-delta":
        res = deploy_worker_delta(
            worker_binary=args.worker_binary,
            task_id=args.task_id,
            ssh_host=args.ssh_host,
            package_local=args.package_local,
            restart_after=not args.no_restart,
        )
        print(json.dumps(res, ensure_ascii=False, indent=2))
        return 0
    if args.subcmd == "rollback":
        res = rollback_worker_delta(
            stage_name=args.stage,
            ssh_host=args.ssh_host,
            package_local=args.package_local,
            restart_after=not args.no_restart,
        )
        print(json.dumps(res, ensure_ascii=False, indent=2))
        return 0
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
