#!/usr/bin/env python3
"""Small actual TLC shard run, then adversarial aggregate controls."""
import copy
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

sys.dont_write_bytecode = True
import check_tla_shards as shards


class ShardTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory(prefix="keel-tla-shards-test-")
        cls.base = Path(cls.temp.name)
        cls.models = shards.ROOT / "tools/tla_shard_fixtures"
        cls.weights = shards.ROOT / "verification/tla/timing-weights.json"
        cls.plan = shards.make_plan(cls.models, "full", 2, cls.weights)
        cls.results = cls.base / "good"
        cls.results.mkdir()
        for i in range(2):
            shards.run_shard(cls.plan, i, cls.results / ("shard-" + str(i)), cls.models, 1)

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def mutation(self):
        out = self.base / self.id().split(".")[-1]
        shutil.copytree(self.results, out)
        return out

    def reject(self, path, outcome="success", reason=None):
        with self.assertRaises((shards.CheckError, ValueError, OSError)) as caught:
            shards.aggregate(self.plan, path, outcome)
        if reason:
            self.assertIn(reason, str(caught.exception))

    def refresh_log_hash(self, path):
        report_path = path.parent.parent / "result.json"
        report = json.loads(report_path.read_text())
        report["records"][int(path.stem) - 1]["log_sha256"] = shards.digest(path.read_bytes())
        shards.write_json(report_path, report)

    def test_actual_complete_tlc(self):
        result = shards.aggregate(self.plan, self.results)
        self.assertEqual("COMPLETE-PASS", result["status"])
        self.assertEqual(3, len(result["completed_ids"]))
        self.assertEqual(3, len(set(result["completed_ids"])))

    def test_deterministic_balanced_plan(self):
        again = shards.make_plan(self.models, "full", 2, self.weights)
        self.assertEqual(self.plan, again)
        self.assertEqual([6000, 12000], sorted(x["weight_deciseconds"] for x in again["shards"]))
        self.assertTrue(all(x["weight_source"] == "explicit timeout allowance fallback" for x in again["inventory"]))

    def test_missing_shard(self):
        out = self.mutation(); shutil.rmtree(out / "shard-1"); self.reject(out)

    def test_duplicate_shard(self):
        out = self.mutation(); shutil.copytree(out / "shard-0", out / "duplicate"); self.reject(out)

    def test_mixed_source(self):
        out = self.mutation(); path = out / "shard-0/result.json"
        report = json.loads(path.read_text()); report["source"]["tracked_sha256"] = "wrong"
        shards.write_json(path, report); self.reject(out)

    def test_altered_manifest(self):
        out = self.mutation(); path = out / "shard-0/result.json"
        report = json.loads(path.read_text()); report["plan_sha256"] = "wrong"
        shards.write_json(path, report); self.reject(out)

    def test_mixed_model_manifest(self):
        out = self.mutation(); path = out / "shard-0/result.json"
        report = json.loads(path.read_text()); report["models_sha256"] = "wrong"
        shards.write_json(path, report); self.reject(out)

    def test_subset_cannot_qualify_full(self):
        plan = copy.deepcopy(self.plan); plan["tier"] = "subset"
        del plan["plan_sha256"]
        plan["plan_sha256"] = shards.digest(shards.encoded(plan))
        out = self.mutation()
        for path in out.glob("*/result.json"):
            report = json.loads(path.read_text()); report["plan_sha256"] = plan["plan_sha256"]
            shards.write_json(path, report)
            marker = path.parent / "complete"
            marker.write_text(marker.read_text().replace("full-partial", "subset-partial"))
        self.assertEqual("COMPLETE-PASS", shards.aggregate(plan, out, required_tier="subset")["status"])
        with self.assertRaisesRegex(shards.CheckError, "required full"):
            shards.aggregate(plan, out, required_tier="full")

    def test_invalid_worker_count(self):
        for jobs in (0, -1):
            with self.assertRaises(shards.CheckError):
                shards.run_shard(self.plan, 0, self.base / ("invalid-" + str(jobs)), self.models, jobs)

    def test_incomplete_and_failed_reports(self):
        for state in ("INCOMPLETE", "FAILED"):
            out = self.base / ("state-" + state); shutil.copytree(self.results, out)
            path = out / "shard-0/result.json"; report = json.loads(path.read_text()); report["status"] = state
            shards.write_json(path, report); self.reject(out)

    def test_workflow_failure_and_cancellation(self):
        for state in ("failure", "cancelled", "skipped", ""):
            self.reject(self.results, state)

    def test_missing_config(self):
        out = self.mutation(); next(out.glob("*/records/*.tsv")).unlink(); self.reject(out)

    def test_duplicate_config(self):
        out = self.mutation(); path = next(out.glob("*/records/*.tsv"))
        text = path.read_text().split("\t"); text[0] = "small/UNKNOWN"
        path.write_text("\t".join(text)); self.reject(out)

    def test_wrong_named_outcome(self):
        out = self.mutation()
        path = next(p for p in out.glob("*/records/*.log") if "NoAdvance is violated" in p.read_text())
        path.write_text(path.read_text().replace("NoAdvance is violated", "TypeOK is violated"))
        self.refresh_log_hash(path)
        self.reject(out, reason="wrong named invariant")

    def test_missing_trace_step(self):
        out = self.mutation()
        path = next(p for p in out.glob("*/records/*.log") if "NoAdvance is violated" in p.read_text())
        path.write_text(path.read_text().replace("<Advance ", "<Other "))
        self.refresh_log_hash(path)
        self.reject(out, reason="missing named trace step")

    def test_missing_completion_marker(self):
        out = self.mutation(); (out / "shard-0/complete").unlink(); self.reject(out)

    def test_partial_marker_cannot_qualify_full(self):
        result = subprocess.run(["sh", str(shards.ROOT / "tools/check_tla.sh"), "--verdict",
                                 str(self.results / "shard-0/complete"), "full", "success"], capture_output=True)
        self.assertNotEqual(0, result.returncode)
        self.assertIn(b"not full", result.stdout)

    def test_stale_output_refused(self):
        with self.assertRaises(shards.CheckError):
            shards.run_shard(self.plan, 0, self.results / "shard-0", self.models, 1)

    def test_unknown_duplicate_and_empty_config_selection(self):
        for name, text in (("unknown", "small/UNKNOWN\n"),
                           ("duplicate", "small/MC_Main\nsmall/MC_Main\n"), ("empty", "")):
            path = self.base / (name + ".ids"); path.write_text(text)
            result = subprocess.run(["sh", str(shards.ROOT / "tools/check_tla.sh"),
                                     "--tier", "full", "--config-list", str(path)],
                                    env=dict(os.environ, KEEL_TLA_MODELS=str(self.models)), capture_output=True)
            self.assertNotEqual(0, result.returncode)
            self.assertIn(b"config-list", result.stdout)

    def test_stale_plan_refused(self):
        plan = copy.deepcopy(self.plan); plan["models_sha256"] = "wrong"
        path = self.base / "stale-plan.json"; shards.write_json(path, plan)
        with self.assertRaises(shards.CheckError):
            shards.checked_plan(path, self.models, self.weights)


if __name__ == "__main__":
    unittest.main(verbosity=2)
