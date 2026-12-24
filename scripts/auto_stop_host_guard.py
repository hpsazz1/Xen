"""外层主机监护原因拆分工具。

将 End 急停、CS2 失焦、换图/断线和截止超时拆分为独立原因与布尔字段，
替代早期临时脚本中合并的 `HOST_END_OR_FOCUS`，供后续实机外层监护复用。
"""

from __future__ import annotations

from dataclasses import asdict, dataclass
import re
import time
from typing import Sequence

SCENE_CHANGE_PATTERN = re.compile(
    rb"(?i)Loading map|Disconnecting|Changelevel|Client connected"
)


@dataclass(frozen=True)
class HostGuardSnapshot:
    """单次主机监护采样结果。"""

    should_stop: bool
    primary_reason: str
    reasons: list[str]
    end_down: bool
    focused: bool
    foreground_hwnd: int
    cs2_hwnd: int
    scene_changed: bool
    deadline_exceeded: bool
    observed_monotonic_ns: int

    def to_dict(self) -> dict[str, object]:
        return asdict(self)


def evaluate_host_guard(
    *,
    elapsed_s: float,
    deadline_s: float,
    foreground_hwnd: int,
    cs2_hwnd: int,
    end_down: bool,
    log_tail: bytes = b"",
    observed_monotonic_ns: int | None = None,
) -> HostGuardSnapshot:
    """独立判定四类主机监护停止原因并保留完整触发集合。"""

    deadline_exceeded = elapsed_s > deadline_s
    focused = cs2_hwnd != 0 and foreground_hwnd == cs2_hwnd
    scene_changed = bool(log_tail and SCENE_CHANGE_PATTERN.search(log_tail))

    reasons: list[str] = []
    if end_down:
        reasons.append("HOST_END")
    if not focused:
        reasons.append("HOST_FOCUS_LOST")
    if scene_changed:
        reasons.append("SCENE_CHANGED")
    if deadline_exceeded:
        reasons.append("HOST_DEADLINE")

    primary_reason = reasons[0] if reasons else ""
    if observed_monotonic_ns is None:
        observed_monotonic_ns = time.monotonic_ns()

    return HostGuardSnapshot(
        should_stop=bool(reasons),
        primary_reason=primary_reason,
        reasons=reasons,
        end_down=bool(end_down),
        focused=focused,
        foreground_hwnd=int(foreground_hwnd),
        cs2_hwnd=int(cs2_hwnd),
        scene_changed=scene_changed,
        deadline_exceeded=deadline_exceeded,
        observed_monotonic_ns=int(observed_monotonic_ns),
    )


def format_stop_payload(snapshot: HostGuardSnapshot) -> str:
    """格式化写入 STOP 文件的单行诊断内容（不含任何敏感凭据）。"""

    joined = ",".join(snapshot.reasons) if snapshot.reasons else "NONE"
    return (
        f"primary={snapshot.primary_reason or 'NONE'};"
        f"reasons={joined};"
        f"end={int(snapshot.end_down)};"
        f"focused={int(snapshot.focused)};"
        f"fg={snapshot.foreground_hwnd};"
        f"cs2={snapshot.cs2_hwnd};"
        f"scene={int(snapshot.scene_changed)};"
        f"deadline={int(snapshot.deadline_exceeded)};"
        f"ts_ns={snapshot.observed_monotonic_ns}"
    )


def summarize_stop_events(events: Sequence[HostGuardSnapshot]) -> dict[str, object]:
    """汇总监护停止历史，便于写入外层运行回执 JSON。"""

    triggered = [event for event in events if event.should_stop]
    return {
        "stop_count": len(triggered),
        "primary_reason": triggered[0].primary_reason if triggered else "",
        "events": [event.to_dict() for event in triggered],
    }
