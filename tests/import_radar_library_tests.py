"""CTest 入口：验证 by-map 雷达库导入器的自测夹具与只读导入契约。"""

import importlib.util
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
SCRIPT = REPO_ROOT / "scripts/import_radar_library.py"


def load_module():
    spec = importlib.util.spec_from_file_location("import_radar_library", SCRIPT)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def run_script(*arguments):
    return subprocess.run(
        [sys.executable, "-B", "-X", "utf8", str(SCRIPT), *arguments],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=300,
    )


class RadarLibraryImportTests(unittest.TestCase):
    def test_self_test_passes(self):
        """官方自测在临时目录内完成，成功输出中文通过信息。"""
        result = run_script("--self-test")
        self.assertEqual(result.returncode, 0, msg=f"stdout={result.stdout}\nstderr={result.stderr}")
        self.assertIn("自测通过", result.stdout)

    def test_orientation_and_median_helpers(self):
        """command setang 优先、angles 回退、中位数逐轴计算。"""
        module = load_module()
        command = "setpos 1 2 3; setang -25.26 -150.28 0"
        self.assertEqual(module.parse_setpos(command), (1.0, 2.0, 3.0))
        self.assertEqual(module.parse_setang(command), (-25.26, -150.28))
        self.assertEqual(module.resolve_orientation(command, [1.0, 2.0, 0.0]), (-25.26, -150.28))
        self.assertEqual(module.resolve_orientation("setpos 1 2 3", [7.0, 8.0, 0.0]), (7.0, 8.0))
        self.assertIsNone(module.resolve_orientation("setpos 1 2 3", None))
        self.assertIsNone(module.parse_setpos("say 无命令"))
        self.assertEqual(module.parse_spawn_slot(None), None)
        self.assertIs(module.parse_spawn_priority(None), None)
        self.assertIs(module.parse_spawn_priority(False), False)
        self.assertEqual(
            module.median_coordinates([(1.0, 2.0, 3.0), (3.0, 2.0, 3.0)]),
            (2.0, 2.0, 3.0),
        )

    def test_cli_imports_synthetic_source(self):
        """正式 CLI 路径：只读合成源，生成四个文件并保留 calibrations。"""
        entry = {
            "map": "mirage",
            "id": "lineup:self-test",
            "utility_type": "smoke",
            "position": [831.39, -1255.19, -108.97],
            "angles": [-25.26, -150.28, 0],
            "command": "setpos 831.39 -1255.19 -108.97; setang -25.26 -150.28 0",
            "side": "t",
            "spawn_priority": True,
            "spawn_number_source": 1,
            "destination_name": "A Default",
            "source_url": "https://example.invalid/mirage/smoke/self-test",
            "instructions": ["传送到投掷位置并面向瞄点，原地按 LMB 投掷。"],
            "keys_text": "LMB",
            "movement": "原地投",
            "verification": "source_read_not_game_tested",
        }
        with tempfile.TemporaryDirectory(prefix="xen_radar_cli_") as root:
            source = Path(root) / "source"
            output = Path(root) / "cache/radar"
            source.mkdir()
            (source / "mirage.json").write_text(
                json.dumps([entry], ensure_ascii=False), encoding="utf-8", newline="\n"
            )
            (source / "_manifest.json").write_text(
                json.dumps({"total_items": 1}), encoding="utf-8", newline="\n"
            )
            result = run_script("--source", str(source), "--output", str(output))
            self.assertEqual(result.returncode, 0, msg=f"stdout={result.stdout}\nstderr={result.stderr}")
            self.assertIn("共 1 条", result.stdout)
            self.assertIn("缺失地图", result.stdout)
            for name in ("library.json", "anchors.json", "spawn_slots.json", "coverage.json",
                         "calibrations.json"):
                self.assertTrue((output / name).is_file(), msg=f"缺少 {name}")
            library = json.loads((output / "library.json").read_text(encoding="utf-8"))
            self.assertEqual(library["totals"]["entries"], 1)
            self.assertEqual(library["maps"], {"mirage": 1})
            entry_out = library["entries"][0]
            self.assertEqual((entry_out["yaw"], entry_out["pitch"]), (-25.26, -150.28))
            self.assertTrue(entry_out["valid"])
            self.assertEqual(entry_out["name_en"], "T1 A Default Smoke")
            self.assertEqual(entry_out["side_en"], "T")
            self.assertEqual(entry_out["utility_type_en"], "Smoke")
            self.assertEqual(entry_out["keys_text_en"], "LMB")
            self.assertEqual(entry_out["movement_en"], "Standing Throw")
            self.assertEqual(
                entry_out["instructions_en"],
                ["Teleport to the throw position, face the aim point, then press "
                 "LMB to throw from standstill."],
            )
            self.assertEqual(entry_out["source_file"], "mirage.json")
            self.assertEqual(entry_out["source_index"], 0)
            self.assertIsNone(entry_out["input_timeline"])
            coverage_out = json.loads((output / "coverage.json").read_text(encoding="utf-8"))
            self.assertEqual(coverage_out["duplicates"]["by_id"]["extra_rows"], 0)
            self.assertEqual(coverage_out["fields"]["input_timeline"]["missing"], 1)
            self.assertEqual(coverage_out["verification"]["not_game_tested"], 1)
            self.assertEqual(coverage_out["naming"]["unique_names"], 1)
            self.assertEqual(coverage_out["source_files"][0]["entries"], 1)
            self.assertTrue(coverage_out["source_files"][0]["sha256"])
            slots = json.loads((output / "spawn_slots.json").read_text(encoding="utf-8"))
            self.assertEqual(slots["maps"]["mirage"]["teams"]["t"]["1"], 1)
            self.assertNotIn("x", json.dumps(slots["maps"]))

    def test_active_reference_and_english_naming(self):
        """现役匹配只作命名参考，使用现役英文 location 与实际号位，不转移验证。"""
        entries = [
            {
                "map": "mirage",
                "id": "lineup:active",
                "utility_type": "smoke",
                "position": [1.0, 2.0, 3.0],
                "angles": [10.0, 20.0, 0.0],
                "command": "setpos 1 2 3; setang 10 20 0",
                "side": "t",
                "spawn_priority": True,
                "spawn_number_source": 1,
                "destination_name": "Top Mid",
                "source_url": "https://example.invalid/mirage/smoke/top-mid-from-t-spawn-1",
                "keys_text": "跳跃 + LMB",
                "movement": "跳投",
                "instructions": ["传送到投掷位置并面向瞄点，执行 跳跃 + LMB。"],
                "verification": "source_read_not_game_tested",
            },
            {
                "map": "mirage",
                "id": "lineup:other",
                "utility_type": "smoke",
                "position": [100.0, 200.0, 300.0],
                "angles": [30.0, 40.0, 0.0],
                "command": "setpos 100 200 300; setang 30 40 0",
                "side": "t",
                "spawn_priority": True,
                "spawn_number_source": 2,
                "destination_name": "Window",
                "source_url": "https://example.invalid/mirage/smoke/window-from-t-spawn-2",
                "keys_text": "LMB",
                "movement": "原地投",
                "verification": "source_read_not_game_tested",
            },
        ]
        active_anchors = {
            "schema_version": 1,
            "anchors": [
                {
                    "id": "plan:p1", "source": "plan", "plan_id": "p1.json",
                    "map": "de_mirage", "team": "T",
                    "x": 1.0, "y": 2.0, "z": 3.0, "yaw": 10.0, "pitch": 20.0,
                    "spawn_slot": 4, "destination_name": "T4 VIP烟",
                    "verified": True,
                },
                {
                    "id": "plan:p2", "source": "plan", "plan_id": "p2.json",
                    "map": "de_mirage", "team": "T",
                    "x": 50.0, "y": 50.0, "z": 50.0, "yaw": 0.0, "pitch": 0.0,
                    "spawn_slot": 9, "destination_name": "T9 无匹配烟",
                    "verified": True,
                },
            ],
        }
        with tempfile.TemporaryDirectory(prefix="xen_radar_active_") as root:
            root_path = Path(root)
            source = root_path / "source"
            output = root_path / "cache/radar"
            plans = root_path / "plans"
            source.mkdir()
            plans.mkdir()
            (source / "mirage.json").write_text(
                json.dumps(entries, ensure_ascii=False), encoding="utf-8", newline="\n"
            )
            (root_path / "anchors.json").write_text(
                json.dumps(active_anchors, ensure_ascii=False), encoding="utf-8", newline="\n"
            )
            (plans / "p1.json").write_text(
                json.dumps({
                    "name": "T4 VIP烟", "map": "de_mirage",
                    "team": "T", "location": "Window",
                }, ensure_ascii=False),
                encoding="utf-8", newline="\n",
            )
            result = run_script(
                "--source", str(source), "--output", str(output),
                "--active-anchors", str(root_path / "anchors.json"),
                "--plans-root", str(plans),
            )
            self.assertEqual(result.returncode, 0, msg=result.stdout + result.stderr)
            library = json.loads((output / "library.json").read_text(encoding="utf-8"))
            by_id = {entry["id"]: entry for entry in library["entries"]}
            active = by_id["lineup:active"]
            self.assertEqual(active["name_en"], "T4 Window Smoke")
            self.assertEqual(active["name_basis"], "active_plan_reference")
            self.assertEqual(active["active_reference"][0]["name"], "T4 VIP烟")
            self.assertEqual(active["active_reference"][0]["location"], "Window")
            self.assertEqual(active["active_reference"][0]["spawn_slot"], 4)
            self.assertEqual(active["verification"], "source_read_not_game_tested")
            self.assertEqual(active["keys_text_en"], "Jump + LMB")
            self.assertEqual(active["movement_en"], "Jump Throw")
            other = by_id["lineup:other"]
            self.assertEqual(other["name_en"], "T2 Window Smoke")
            self.assertEqual(other["active_reference"], [])
            coverage = json.loads((output / "coverage.json").read_text(encoding="utf-8"))
            self.assertEqual(coverage["active_reference"]["matched_entries"], 1)
            self.assertEqual(coverage["active_reference"]["matched_plan_count"], 1)
            self.assertEqual(
                coverage["active_reference"]["unmatched_plans"],
                ["mirage/T/T9 无匹配烟"],
            )
            self.assertEqual(coverage["naming"]["name_basis"]["active_plan_reference"], 1)


if __name__ == "__main__":
    suite = unittest.defaultTestLoader.loadTestsFromModule(sys.modules[__name__])
    outcome = unittest.TextTestRunner(verbosity=2).run(suite)
    if outcome.wasSuccessful():
        print("雷达库导入器测试通过：自测夹具、朝向回退与 CLI 只读导入符合契约。")
        sys.exit(0)
    print("雷达库导入器测试失败。")
    sys.exit(1)
