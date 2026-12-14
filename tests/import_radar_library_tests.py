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
            slots = json.loads((output / "spawn_slots.json").read_text(encoding="utf-8"))
            self.assertEqual(slots["maps"]["mirage"]["teams"]["t"]["1"], 1)
            self.assertNotIn("x", json.dumps(slots["maps"]))


if __name__ == "__main__":
    suite = unittest.defaultTestLoader.loadTestsFromModule(sys.modules[__name__])
    outcome = unittest.TextTestRunner(verbosity=2).run(suite)
    if outcome.wasSuccessful():
        print("雷达库导入器测试通过：自测夹具、朝向回退与 CLI 只读导入符合契约。")
        sys.exit(0)
    print("雷达库导入器测试失败。")
    sys.exit(1)
