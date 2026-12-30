"""Only schema tests: all probe records below are manufactured in memory."""

from copy import deepcopy
import json
from pathlib import Path
import subprocess
import sys
import unittest

root = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(root / "scripts"))
from compute_coverage import KINDS, TIERS, summarize


def fixture(kind, tier, reference=False):
    target = ("sim-" if reference else "") + kind
    mode = "reference" if reference else "builtin" if kind in ("cpu", "gpu") else "provider-declared-hardware"
    info = dict(target=target, tier=tier, vendor="fixture", model=f"test-{kind}-{tier}", mode=mode)
    if reference:
        info.update(model="CPU reference: test", resource_id=target + "-0")
    elif kind == "cpu":
        info.update(resource_id="cpu-0")
    else:
        uid = ("GPU-" if kind == "gpu" else "") + kind + "-" + tier
        info.update(uid=uid, resource_id=target + ":" + uid)
    sample = dict(timer="cuda-event" if kind == "gpu" else "host", compute_ns=1, batches=2)
    return dict(schema="drex.compute.provider-check.v1", device=info, sessions=1, released=True,
                transforms=[dict(sample, task="a", slices=2, input_bytes=9316)],
                search=dict(sample, task="b", slices=4, input_bytes=51300))


class CoverageTests(unittest.TestCase):
    def test_references_separate(self):
        data = [fixture(kind, "medium") for kind in KINDS[:2]]
        data.extend(fixture(kind, tier, True) for kind in KINDS[2:] for tier in TIERS)
        result = summarize(data)
        self.assertEqual(result["missing_native"], list(KINDS[2:]))
        self.assertFalse(result["candidate_complete"])
        self.assertFalse(result["three_tier_kinds"])
        self.assertEqual(result["kinds"][-1]["reference_tiers"], list(TIERS))
        report = subprocess.run([sys.executable, "-B", root / "scripts/compute_coverage.py",
                                 "--json", "--require-complete"],
                                input=json.dumps(data), capture_output=True, text=True, timeout=5)
        self.assertEqual(report.returncode, 3)
        self.assertEqual(json.loads(report.stdout), result)

    def test_distinct_models_and_devices(self):
        data = [fixture(kind, tier) for kind in KINDS[:3] for tier in TIERS]
        data.extend(fixture(kind, "medium") for kind in KINDS[3:])
        self.assertTrue(summarize(data + data)["candidate_complete"])
        data[2]["device"]["model"] = data[1]["device"]["model"].upper()
        self.assertFalse(summarize(data)["candidate_complete"])
        mistaken = deepcopy(data[3])
        mistaken["device"]["tier"] = "high"
        with self.assertRaises(ValueError):
            summarize(data + [mistaken])

    def test_board_identity_scope(self):
        first = fixture("npu", "low")
        second = fixture("npu", "high")
        for key in ("uid", "resource_id"):
            second["device"][key] = first["device"][key]
        with self.assertRaises(ValueError):
            summarize([first, second])
        second["device"]["vendor"] = "other"
        result = summarize([first, second])
        npu = next(row for row in result["kinds"] if row["kind"] == "npu")
        self.assertEqual(npu["candidate_tiers"], ["low", "high"])
        # GPU UUIDs are global, independent of optional vendor spelling.
        gpu = fixture("gpu", "low")
        duplicate = deepcopy(gpu)
        duplicate["device"].update(vendor="other", tier="high")
        with self.assertRaises(ValueError):
            summarize([gpu, duplicate])

    def test_invalid(self):
        probe = fixture("npu", "medium", True)
        for patch in (dict(released=False), dict(schema="other"), dict(transforms=[]), dict(sessions=True),
                      dict(search=dict(probe["search"], task="a")),
                      dict(search=dict(probe["search"], slices=4.0)),
                      dict(search=dict(probe["search"], input_bytes=0)),
                      dict(search=dict(probe["search"], macs=2 * 23 * 512)),
                      dict(search=dict(probe["search"], macs=23598.0)),
                      dict(transforms=[dict(probe["transforms"][0], macs=1)]),
                      dict(device=dict(probe["device"], mode="provider-declared-hardware"))):
            with self.assertRaises(ValueError):
                summarize([dict(probe, **patch)])


if __name__ == "__main__":
    unittest.main()
