"""隔离合成全弹匣回归。可通过 --store-test 交叉验证生产 Loader。"""
import copy
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
import recoil_capture_schema3 as tool


STORE_TEST = None
if "--store-test" in sys.argv:
    arg = sys.argv.index("--store-test")
    STORE_TEST = Path(sys.argv[arg + 1]).resolve()
    del sys.argv[arg:arg + 2]


def fixture(weapon="weapon_ak47", measured_cycle_ms=None):
    canonical, gsi = tool.identity(weapon)
    ms, _ = tool.cycle_for(tool.INTERVALS, canonical, gsi, measured_cycle_ms)
    # 模拟带有跨轴响应的墙面，X/Y 每发累计 0.4、2.4 counts，验证量化不漂移。
    def project(x, y):
        return [-2 * x + y, -x - 2 * y]
    calibration = [{"counts": list(pair), "pixel_delta": project(*pair),
                    "acknowledged": True, "evidence_id": str(i)}
                   for i, pair in enumerate(((10, 0), (-10, 0), (0, 10), (0, -10)))]
    points = [[200 + i * ms, *(v + 500 for v in project(0.4 * i, 2.4 * i))]
              for i in range(tool.CAPACITY[canonical])]
    doc = {"weapon_id": weapon, "sensitivity": 1.25, "calibration": calibration,
           "environment_fingerprint": "synthetic-fixed-camera",
           "runs": [{"video_sha256": "a" * 64, "impacts": points}]}
    if measured_cycle_ms is not None:
        doc["measured_cycle_ms"] = measured_cycle_ms
    return doc


def write(path, obj):
    path.write_bytes(tool.encoded(obj))


class RecoilCaptureTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.store = self.root / "profiles"
        self.store.mkdir()
        self.input = self.root / "measure.json"
        self.output = self.root / "output"
        self.index = self.store / "active.json"
        self.old = self.store / "legacy.json"
        write(self.input, fixture())
        write(self.old, {"id": "legacy", "schema_version": 2, "weapon_id": "ak47", "verified": True,
                         "points": [[0, 0, 0], [90, 1, 1]], "revision": 7, "sensitivity": 1.25})
        write(self.index, {"schema_version": 1, "active": {"ak47": {"file": "legacy.json"}}})

    def prepare(self):
        return tool.generate(self.input, self.output, profiles=self.store)["confirmation_sha256"]

    def test_cli_round_trip(self):
        def run(mode, *args):
            proc = subprocess.run([sys.executable, "-X", "utf8", "-B", tool.__file__, mode,
                                   "--output", self.output, "--profiles-directory", self.store, *args],
                                  capture_output=True, timeout=25)
            self.assertEqual(proc.returncode, 0, proc.stderr.decode("utf-8", errors="replace"))
            return json.loads(proc.stdout)
        planned = run("generate", "--input", self.input)
        self.assertEqual(run("adopt", "--confirm-sha256", planned["confirmation_sha256"])["file"],
                         "weapon_ak47-r8.json")
        self.assertEqual(run("rollback")["file"], "legacy.json")

    def test_median_and_sign(self):
        doc = fixture()
        for key, weight in (("b", 100), ("c", 1)):
            extra = copy.deepcopy(doc["runs"][0])
            extra["video_sha256"] = key * 64
            for row in extra["impacts"]:
                row[1] = 7 + weight * row[1]
                row[2] = 3 + weight * row[2]
            doc["runs"].append(extra)
        predicted, report = tool.build(doc, tool.INTERVALS, 1)
        self.assertEqual(report["rounded_cumulative_counts"][-1], [12, 70])
        self.assertEqual(predicted["events"], tool.build(fixture(), tool.INTERVALS, 1)[0]["events"])

    def test_backup_conflict_fails_closed(self):
        token = self.prepare()
        before = self.index.read_bytes()
        tool.backup_folder(self.store, token).mkdir(parents=True)
        with self.assertRaises(FileExistsError):
            tool.adopt(self.output, self.store, token)
        self.assertEqual(before, self.index.read_bytes())

    def test_full_magazines_and_loader(self):
        for name, count, gap in (("weapon_ak47", 30, 100), ("weapon_m4a1", 30, 90),
                                 ("weapon_m4a1_silencer", 20, 100)):
            with self.subTest(weapon=name):
                output = self.root / name
                write(self.input, fixture(name))
                previous = self.index.read_bytes()
                report = tool.generate(self.input, output, profiles=self.store, lead_ms=4)
                _, candidate = tool.read(output / "candidate.json")
                _, probe = tool.read(output / "probe.json")
                self.assertEqual(self.index.read_bytes(), previous)
                self.assertFalse(candidate["verified"])
                self.assertNotIn("confirmation_sha256", candidate)
                self.assertEqual(len(candidate["events"]), count - 1)
                x = y = 0
                for k, (t, dx, dy) in enumerate(candidate["events"], 1):
                    x += dx
                    y += dy
                    self.assertEqual(t, k * gap - 4)
                    self.assertEqual([x, y], [round(k * 0.4), round(k * 2.4)])
                    self.assertEqual(probe["events"][k - 1], {"at_ms": t, "dx": dx, "dy": dy})
                receipt = tool.adopt(output, self.store, report["confirmation_sha256"])
                saved = self.store / receipt["file"]
                _, adopted = tool.read(saved)
                self.assertTrue(adopted["verified"])
                self.assertEqual(adopted["confirmation_sha256"], report["confirmation_sha256"])
                self.assertEqual(adopted["events"], candidate["events"])
                if STORE_TEST:
                    result = subprocess.run([str(STORE_TEST), "--validate-confirmed-file", str(saved)],
                                            capture_output=True, timeout=15)
                    self.assertEqual(result.returncode, 0, result.stderr.decode("utf-8", errors="replace"))
                tool.rollback(output, self.store)
                active = tool.read(self.index)[1]["active"]
                if name == "weapon_ak47":
                    self.assertEqual(active[name], {"file": "legacy.json", "previous": receipt["file"]})
                    self.assertEqual(adopted["revision"], 8)
                else:
                    self.assertNotIn(name, active)
                    self.assertEqual(active["weapon_ak47"]["file"], "legacy.json")
                self.assertTrue(saved.is_file())

    def test_index_preserves_other_changes(self):
        old, prior = self.old.read_bytes(), self.index.read_bytes()
        token = self.prepare()
        result = tool.adopt(self.output, self.store, token)
        self.assertEqual((tool.backup_folder(self.store, token) / "active-before.json").read_bytes(), prior)
        self.assertEqual(result["previous"], self.old.name)
        _, index = tool.read(self.index)
        index["active"]["other"] = {"file": "other.json"}
        write(self.index, index)
        tool.rollback(self.output, self.store)
        self.assertEqual(tool.read(self.index)[1]["active"]["other"], {"file": "other.json"})
        self.assertEqual(self.old.read_bytes(), old)
        with self.assertRaises(ValueError):
            tool.rollback(self.output, self.store)

    def test_bad_inputs(self):
        for mutate in [
            lambda d: d["runs"][0]["impacts"].pop(),
            lambda d: d["runs"][0]["impacts"][2].__setitem__(0, 300),
            lambda d: d["runs"][0]["impacts"][2].__setitem__(1, float("nan")),
            lambda d: d["runs"].append(copy.deepcopy(d["runs"][0])),
            lambda d: d.update(weapon_id="m4a1"),
            lambda d: d.update(sensitivity=True),
            lambda d: d.update(calibration=d["calibration"][:2]),
            lambda d: d["calibration"][1].update(acknowledged=False),
            lambda d: d["calibration"][1].update(evidence_id="0"),
            lambda d: d["calibration"][0].update(pixel_delta=[30, 30]),
            lambda d: [s.update(pixel_delta=[s["counts"][0], 0]) for s in d["calibration"]],
        ]:
            doc = fixture()
            mutate(doc)
            with self.assertRaises(ValueError):
                tool.build(doc, tool.INTERVALS, 1)
        for lead in (-1, 100, 1.25):
            with self.assertRaises(ValueError):
                tool.build(fixture(), tool.INTERVALS, 1, lead)

    def test_requires_retest(self):
        _, catalog = tool.read(tool.INTERVALS)
        catalog["weapons"]["weapon_ak47"]["retest_steps"] = []
        path = self.root / "intervals.json"
        write(path, catalog)
        with self.assertRaises(ValueError):
            tool.generate(self.input, self.output, path)
        self.assertFalse(self.output.exists())

    def test_unbound_generation_cannot_be_adopted(self):
        token = tool.generate(self.input, self.output)["confirmation_sha256"]
        with self.assertRaises(ValueError):
            tool.adopt(self.output, self.store, token)
        with self.assertRaises(ValueError):
            tool.generate(self.input, self.output)

    def test_adoption_guards(self):
        old, prior = self.old.read_bytes(), self.index.read_bytes()
        token = self.prepare()
        with self.assertRaises(ValueError):
            tool.adopt(self.output, self.store, "0" * 64)
        self.index.write_bytes(prior + b"\n")
        with self.assertRaises(ValueError):
            tool.adopt(self.output, self.store, token)
        self.index.write_bytes(prior)
        self.old.write_bytes(old + b"\n")
        with self.assertRaises(ValueError):
            tool.adopt(self.output, self.store, token)
        self.old.write_bytes(old)
        candidate_path = self.output / "candidate.json"
        _, profile = tool.read(candidate_path)
        profile["events"][1][1] += 1
        write(candidate_path, profile)
        with self.assertRaises(ValueError):
            tool.adopt(self.output, self.store, token)
        self.assertEqual(self.index.read_bytes(), prior)
        self.assertEqual(self.old.read_bytes(), old)

    def test_rejects_changed_previous(self):
        token = self.prepare()
        tool.adopt(self.output, self.store, token)
        before = self.index.read_bytes()
        self.old.write_bytes(self.old.read_bytes() + b"\n")
        with self.assertRaises(ValueError):
            tool.rollback(self.output, self.store)
        self.assertEqual(before, self.index.read_bytes())

    def test_failed_index_write_keeps_active(self):
        token = self.prepare()
        before = self.index.read_bytes()
        with patch.object(tool.os, "replace", side_effect=OSError("synthetic")):
            with self.assertRaises(OSError):
                tool.adopt(self.output, self.store, token)
        self.assertEqual(before, self.index.read_bytes())
        self.assertEqual(list(self.store.glob("*.tmp")), [])

    def test_independent_comparison(self):
        token = self.prepare()
        before = self.index.read_bytes()
        doc = fixture()
        doc.update(candidate_sha256=tool.read(self.output / "report.json")[1]["candidate_sha256"])
        write(self.input, doc)
        with self.assertRaises(ValueError):
            tool.compare(self.input, self.output)
        doc["runs"][0]["video_sha256"] = "b" * 64
        for row in doc["runs"][0]["impacts"]:
            row[1] /= 2
            row[2] /= 2
        doc["environment_fingerprint"] = "other"
        write(self.input, doc)
        with self.assertRaises(ValueError):
            tool.compare(self.input, self.output)
        doc["environment_fingerprint"] = "synthetic-fixed-camera"
        write(self.input, doc)
        self.assertAlmostEqual(tool.compare(self.input, self.output)["relative_reduction"], 0.5)
        self.assertEqual(self.index.read_bytes(), before)
        self.assertEqual(token, tool.read(self.output / "report.json")[1]["confirmation_sha256"])

    def test_pchip_resample_conservation_and_cpp_loader(self):
        doc = fixture("weapon_ak47")
        write(self.input, doc)
        out_pchip = self.root / "candidate-pchip"
        rep = tool.generate(self.input, out_pchip, profiles=self.store, lead_ms=10, substep_ms=10)
        cand = tool.read(out_pchip / "candidate.json")[1]
        self.assertEqual(rep["resample_mode"], "pchip")
        self.assertEqual(rep["substep_ms"], 10)
        self.assertGreater(len(cand["events"]), 100)
        # 严格检验每发与全匣累计位移精确守恒
        ev_sum = [sum(e[1] for e in cand["events"]), sum(e[2] for e in cand["events"])]
        target_end = rep["rounded_cumulative_counts"][-1]
        self.assertAlmostEqual(ev_sum[0], target_end[0], places=3)
        self.assertAlmostEqual(ev_sum[1], target_end[1], places=3)
        adopted = tool.adopt(out_pchip, self.store, rep["confirmation_sha256"])
        if STORE_TEST:
            proc = subprocess.run([STORE_TEST, "--validate-confirmed-file", str(self.store / adopted["file"])],
                                  capture_output=True, text=True, check=False)
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        tool.rollback(out_pchip, self.store)

    def test_ilc_update_damped_and_deadzone(self):
        doc = fixture("weapon_ak47")
        write(self.input, doc)
        r0_dir = self.root / "ilc-r0"
        rep0 = tool.generate(self.input, r0_dir, profiles=self.store, substep_ms=10)
        # 构造挂压枪后残差：前 5 发都在死区内 (<=4.5px)，第 12 发系统偏移 +20px
        res_doc = fixture("weapon_ak47")
        res_doc["runs"][0]["video_sha256"] = "c" * 64
        for idx, row in enumerate(res_doc["runs"][0]["impacts"]):
            row[1] = 100.0 + (2.0 if 1 <= idx <= 5 else (20.0 if idx == 11 else 0.0))
            row[2] = 200.0 + (1.0 if 1 <= idx <= 5 else (-18.0 if idx == 11 else 0.0))
        res_doc["candidate_sha256"] = rep0["candidate_sha256"]
        res_path = self.root / "ilc-residual.json"
        write(res_path, res_doc)
        r1_dir = self.root / "ilc-r1"
        rep1 = tool.ilc_update(r0_dir, res_path, r1_dir, gamma=0.6, core_deadzone_px=4.5, tail_deadzone_px=7.5)
        self.assertEqual(rep1["ilc"]["round"], 1)
        self.assertEqual(rep1["ilc"]["updated_shot_count"], 1)
        self.assertEqual(rep1["ilc"]["updated_shots"][0]["shot"], 12)
        # 死区内的前 5 发未被动过
        self.assertEqual(rep1["cumulative_counts"][2], rep0["cumulative_counts"][2])
        self.assertNotEqual(rep1["cumulative_counts"][11], rep0["cumulative_counts"][11])
        adopted = tool.adopt(r1_dir, self.store, rep1["confirmation_sha256"])
        self.assertEqual(adopted["weapon_id"], "weapon_ak47")
        tool.rollback(r1_dir, self.store)

    def test_smg_measured_cycle_mp9_and_mac10(self):
        for gsi, ms in (("weapon_mp9", 70), ("weapon_mac10", 75)):
            doc = fixture(gsi, measured_cycle_ms=ms)
            in_path = self.root / f"{gsi}.json"
            write(in_path, doc)
            out_dir = self.root / f"cand-{gsi}"
            rep = tool.generate(in_path, out_dir, profiles=self.store, substep_ms=10)
            self.assertEqual(rep["min_cycle_ms"], ms)
            self.assertEqual(rep["intervals_sha256"], f"measured:{ms}")
            adopted = tool.adopt(out_dir, self.store, rep["confirmation_sha256"])
            if STORE_TEST:
                proc = subprocess.run([STORE_TEST, "--validate-confirmed-file", str(self.store / adopted["file"])],
                                      capture_output=True, text=True, check=False)
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            tool.rollback(out_dir, self.store)


if __name__ == "__main__":
    unittest.main()
