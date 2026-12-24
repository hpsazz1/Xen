"""主机监护原因拆分工具单元测试。"""

import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "scripts"))

from auto_stop_host_guard import (
    evaluate_host_guard,
    format_stop_payload,
    summarize_stop_events,
)


class AutoStopHostGuardTests(unittest.TestCase):
    def test_healthy_snapshot_does_not_stop(self) -> None:
        snap = evaluate_host_guard(
            elapsed_s=1.0,
            deadline_s=32.0,
            foreground_hwnd=100,
            cs2_hwnd=100,
            end_down=False,
            log_tail=b"normal console output",
            observed_monotonic_ns=12345,
        )
        self.assertFalse(snap.should_stop)
        self.assertEqual(snap.primary_reason, "")
        self.assertEqual(snap.reasons, [])
        self.assertTrue(snap.focused)
        self.assertFalse(snap.end_down)
        self.assertFalse(snap.scene_changed)
        self.assertFalse(snap.deadline_exceeded)

    def test_end_only_is_split(self) -> None:
        snap = evaluate_host_guard(
            elapsed_s=2.0,
            deadline_s=32.0,
            foreground_hwnd=100,
            cs2_hwnd=100,
            end_down=True,
            observed_monotonic_ns=200,
        )
        self.assertTrue(snap.should_stop)
        self.assertEqual(snap.primary_reason, "HOST_END")
        self.assertEqual(snap.reasons, ["HOST_END"])
        self.assertTrue(snap.end_down)
        self.assertTrue(snap.focused)

    def test_focus_lost_only_is_split(self) -> None:
        snap = evaluate_host_guard(
            elapsed_s=2.0,
            deadline_s=32.0,
            foreground_hwnd=200,
            cs2_hwnd=100,
            end_down=False,
            observed_monotonic_ns=300,
        )
        self.assertTrue(snap.should_stop)
        self.assertEqual(snap.primary_reason, "HOST_FOCUS_LOST")
        self.assertEqual(snap.reasons, ["HOST_FOCUS_LOST"])
        self.assertFalse(snap.focused)
        self.assertFalse(snap.end_down)

    def test_missing_cs2_hwnd_counts_as_focus_lost(self) -> None:
        snap = evaluate_host_guard(
            elapsed_s=2.0,
            deadline_s=32.0,
            foreground_hwnd=0,
            cs2_hwnd=0,
            end_down=False,
            observed_monotonic_ns=301,
        )
        self.assertTrue(snap.should_stop)
        self.assertEqual(snap.primary_reason, "HOST_FOCUS_LOST")
        self.assertFalse(snap.focused)

    def test_scene_changed_and_deadline_are_independent(self) -> None:
        snap_scene = evaluate_host_guard(
            elapsed_s=2.0,
            deadline_s=32.0,
            foreground_hwnd=100,
            cs2_hwnd=100,
            end_down=False,
            log_tail=b"[HostStateManager] Changelevel to de_mirage",
            observed_monotonic_ns=400,
        )
        self.assertEqual(snap_scene.primary_reason, "SCENE_CHANGED")
        self.assertEqual(snap_scene.reasons, ["SCENE_CHANGED"])

        snap_deadline = evaluate_host_guard(
            elapsed_s=32.1,
            deadline_s=32.0,
            foreground_hwnd=100,
            cs2_hwnd=100,
            end_down=False,
            observed_monotonic_ns=500,
        )
        self.assertEqual(snap_deadline.primary_reason, "HOST_DEADLINE")
        self.assertEqual(snap_deadline.reasons, ["HOST_DEADLINE"])

    def test_simultaneous_reasons_preserve_all_flags_and_priority(self) -> None:
        snap = evaluate_host_guard(
            elapsed_s=40.0,
            deadline_s=32.0,
            foreground_hwnd=999,
            cs2_hwnd=100,
            end_down=True,
            log_tail=b"Disconnecting from loopback",
            observed_monotonic_ns=600,
        )
        self.assertEqual(snap.primary_reason, "HOST_END")
        self.assertEqual(
            snap.reasons,
            ["HOST_END", "HOST_FOCUS_LOST", "SCENE_CHANGED", "HOST_DEADLINE"],
        )
        self.assertNotIn("HOST_END_OR_FOCUS", snap.reasons)
        payload = format_stop_payload(snap)
        self.assertIn("primary=HOST_END", payload)
        self.assertIn("end=1;focused=0;fg=999;cs2=100;scene=1;deadline=1", payload)

        summary = summarize_stop_events([snap])
        self.assertEqual(summary["stop_count"], 1)
        self.assertEqual(summary["primary_reason"], "HOST_END")


if __name__ == "__main__":
    unittest.main()
