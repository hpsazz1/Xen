#!/usr/bin/env python3
"""Xen 文档与仓库防堆积卫生机检脚本。

检查范围：
1. 公开文档相对链接（覆盖根文档、assets/guide/、tests/README.md、tools/*/README.md）。
2. 本地活文档行数硬上限与双向引用（仅当本地忽略文件 AGENTS.md / docs/ 存在时检查；干净 CI 克隆自动跳过）。
3. docs/evidence/ 禁入大媒体与编译垃圾扩展名、__pycache__ 残留检查。
4. temp/ 未在 docs/todolist.md 登记的滞留条目检查。
5. cache/ 一级目录白名单检查。
"""

from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path
from urllib.parse import unquote

# 活文档硬上限（行数）
LIVE_DOC_LINE_LIMITS = {
    "AGENTS.md": 110,
    "docs/000_项目状态与路线图.md": 60,
    "docs/todolist.md": 120,
    "docs/README.md": 85,
}
MAX_AGENT_DOC_FILES = 6
MAX_AGENT_DOC_LINES = 100

FORBIDDEN_EVIDENCE_EXTS = {
    ".mkv", ".mp4", ".avi", ".mov", ".ts", ".flv", ".dem",
    ".obj", ".tlog", ".pdb", ".ilk", ".exe", ".dll", ".lib", ".pyd",
    ".zip", ".7z", ".pyc",
}

CACHE_WHITELIST_EXACT = {
    "models", "tensorrt", "recoil", "radar", "grenade", "datasets",
    "releases", "credentials", "xen-scheduler", "tools", "training-environments",
}
CACHE_WHITELIST_PREFIXES = ("model-training-",)

MD_LINK_RE = re.compile(r"!?\[[^\]]*\]\(([^)\s]+)(?:\s+\"[^\"]*\")?\)")
HTML_HREF_RE = re.compile(r"""(?:href|src)=["']([^"']+)["']""")


def strip_code_blocks(text: str) -> str:
    return re.sub(r"```.*?```", "", text, flags=re.DOTALL)


def check_md_links(md_path: Path, root: Path, failures: list[str]) -> int:
    text = strip_code_blocks(md_path.read_text(encoding="utf-8", errors="replace"))
    checked = 0
    for pattern in (MD_LINK_RE, HTML_HREF_RE):
        for m in pattern.finditer(text):
            raw = m.group(1).strip()
            if not raw or raw.startswith(("#", "http://", "https://", "mailto:", "file://", "conversation://")):
                continue
            target_part = unquote(raw.split("#", 1)[0].split("?", 1)[0])
            if not target_part:
                continue
            checked += 1
            resolved = (md_path.parent / target_part).resolve()
            if not resolved.exists():
                rel = md_path.relative_to(root).as_posix()
                failures.append(f"[断链] {rel} -> {raw}")
    return checked


def main() -> int:
    parser = argparse.ArgumentParser(description="Xen 文档与防堆积卫生机检")
    parser.add_argument("--root", default=str(Path(__file__).resolve().parent.parent), help="仓库根目录")
    parser.add_argument("--strict", action="store_true", help="将 WARN 也视为失败")
    parser.add_argument("--json", action="store_true", help="输出 JSON 汇总")
    args = parser.parse_args()

    root = Path(args.root).resolve()
    failures: list[str] = []
    warnings: list[str] = []
    stats: dict[str, int] = {"links_checked": 0, "docs_checked": 0}

    # 1. 公开文档链接（补充覆盖 tests/README.md 与 tools/*/README.md）
    public_targets: list[Path] = []
    for rel in ("README.md", "CONTRIBUTING.md", "SUPPORT.md", "SECURITY.md", "CODE_OF_CONDUCT.md", "tests/README.md"):
        p = root / rel
        if p.is_file():
            public_targets.append(p)
    for folder in ("assets/guide", "tests/fixtures", "tools"):
        base = root / folder
        if base.is_dir():
            for p in sorted(base.rglob("*.md")):
                public_targets.append(p)

    for p in public_targets:
        stats["docs_checked"] += 1
        stats["links_checked"] += check_md_links(p, root, failures)

    # 2. 本地活文档行数上限与链接（仅本地存在时校验）
    for rel, limit in LIVE_DOC_LINE_LIMITS.items():
        p = root / rel
        if not p.is_file():
            continue
        lines = p.read_text(encoding="utf-8", errors="replace").splitlines()
        if len(lines) > limit:
            failures.append(f"[超限] {rel}: {len(lines)} 行 > 上限 {limit} 行")
        stats["docs_checked"] += 1
        stats["links_checked"] += check_md_links(p, root, failures)

    # 3. AGENTS.md 与 docs/agents/*.md 双向 1:1 匹配及单文件上限
    agents_md = root / "AGENTS.md"
    agents_dir = root / "docs" / "agents"
    if agents_dir.is_dir():
        actual_agent_docs = sorted(p.name for p in agents_dir.glob("*.md"))
        if len(actual_agent_docs) > MAX_AGENT_DOC_FILES:
            failures.append(f"[超限] docs/agents/ 含 {len(actual_agent_docs)} 个文件 > 上限 {MAX_AGENT_DOC_FILES}")
        for name in actual_agent_docs:
            p = agents_dir / name
            line_cnt = len(p.read_text(encoding="utf-8", errors="replace").splitlines())
            if line_cnt > MAX_AGENT_DOC_LINES:
                failures.append(f"[超限] docs/agents/{name}: {line_cnt} 行 > 上限 {MAX_AGENT_DOC_LINES} 行")
        if agents_md.is_file():
            txt = agents_md.read_text(encoding="utf-8", errors="replace")
            refs = sorted(set(re.findall(r"docs/agents/([a-zA-Z0-9_.-]+\.md)", txt)))
            for missing in sorted(set(refs) - set(actual_agent_docs)):
                failures.append(f"[悬空规则引用] AGENTS.md 引用了不存在的 docs/agents/{missing}")
            for orphan in sorted(set(actual_agent_docs) - set(refs)):
                failures.append(f"[孤儿规则文件] docs/agents/{orphan} 未在 AGENTS.md 登记触发器")

    # 4. docs/evidence/ 防堆积检查
    ev_dir = root / "docs" / "evidence"
    if ev_dir.is_dir():
        bad_files: list[str] = []
        large_files: list[str] = []
        for p in ev_dir.rglob("*"):
            if p.is_dir() and p.name == "__pycache__":
                bad_files.append(p.relative_to(root).as_posix() + "/")
            elif p.is_file():
                if p.suffix.lower() in FORBIDDEN_EVIDENCE_EXTS:
                    bad_files.append(p.relative_to(root).as_posix())
                else:
                    try:
                        sz = p.stat().st_size
                        if sz > 20 * 1024 * 1024:
                            large_files.append(f"{p.relative_to(root).as_posix()} ({sz / 1048576:.1f} MB)")
                    except OSError:
                        pass
        if bad_files:
            sample = ", ".join(bad_files[:8])
            failures.append(f"[禁入证据产物] docs/evidence/ 发现 {len(bad_files)} 项禁入文件/缓存（示例: {sample}）")
        if large_files:
            sample = ", ".join(large_files[:5])
            warnings.append(f"[超大证据文件] docs/evidence/ 存在 {len(large_files)} 个 >20MB 文件（示例: {sample}）")

    # 5. temp/ 未登记残留检查
    temp_dir = root / "temp"
    todo_path = root / "docs" / "todolist.md"
    if temp_dir.is_dir():
        todo_text = todo_path.read_text(encoding="utf-8", errors="replace") if todo_path.is_file() else ""
        for entry in sorted(temp_dir.iterdir()):
            if entry.name not in todo_text:
                failures.append(f"[未登记临时产物] temp/{entry.name} 未在 docs/todolist.md 登记，请清理或补录")

    # 6. cache/ 一级目录白名单检查
    cache_dir = root / "cache"
    if cache_dir.is_dir():
        for entry in sorted(cache_dir.iterdir()):
            name = entry.name
            if name in CACHE_WHITELIST_EXACT or any(name.startswith(pref) for pref in CACHE_WHITELIST_PREFIXES):
                continue
            failures.append(f"[缓存白名单外项] cache/{name} 不在允许的一级目录白名单内")

    ok = len(failures) == 0 and (not args.strict or len(warnings) == 0)
    if args.json:
        print(json.dumps({
            "ok": ok,
            "stats": stats,
            "failures": failures,
            "warnings": warnings,
        }, ensure_ascii=False, indent=2))
    else:
        print(f"文档与防堆积卫生检查: 扫描 {stats['docs_checked']} 份文档, {stats['links_checked']} 个链接")
        for w in warnings:
            print(f"  WARN  {w}")
        for f in failures:
            print(f"  FAIL  {f}")
        if ok:
            print(f"RESULT: PASS (0 FAIL, {len(warnings)} WARN)")
        else:
            print(f"RESULT: FAIL ({len(failures)} FAIL, {len(warnings)} WARN)")
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
