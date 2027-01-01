#!/usr/bin/env python3
"""Deterministic complete-tier TLC shards. Scheduling weights never define coverage."""
import argparse
import csv
import hashlib
import json
import math
import os
from pathlib import Path
import re
import signal
import subprocess
import sys
import time

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parent.parent
ID = re.compile(r"[A-Za-z0-9_-]+/[A-Za-z0-9_-]+\Z")
SCHEMA = 1


class CheckError(Exception):
    pass


def require(condition, reason):
    if not condition:
        raise CheckError(reason)


def digest(data):
    return hashlib.sha256(data).hexdigest()


def encoded(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":")).encode()


def write_json(path, value):
    path = Path(path)
    temp = path.with_suffix(path.suffix + ".tmp")
    temp.write_text(json.dumps(value, sort_keys=True, indent=2) + "\n")
    temp.replace(path)


def git(*args):
    return subprocess.check_output(["git", "-C", str(ROOT), *args])


def source_identity():
    h = hashlib.sha256()
    for raw in sorted(git("ls-files", "-z").split(b"\0")):
        if not raw:
            continue
        path = ROOT / os.fsdecode(raw)
        if path.is_symlink():
            value = b"link:" + os.fsencode(os.readlink(path))
        elif path.is_file():
            value = b"file:" + str(int(bool(path.stat().st_mode & 0o100))).encode() + b":" + path.read_bytes()
        else:
            value = b"missing"
        h.update(raw + b"\0" + hashlib.sha256(value).digest())
    return {"commit": git("rev-parse", "HEAD").decode().strip(),
            "head_tree": git("rev-parse", "HEAD^{tree}").decode().strip(),
            "index_tree": git("write-tree").decode().strip(),
            "tracked_sha256": h.hexdigest()}


def file_set_hash(paths, base):
    h = hashlib.sha256()
    for path in sorted(paths):
        h.update(path.relative_to(base).as_posix().encode() + b"\0" + hashlib.sha256(path.read_bytes()).digest())
    return h.hexdigest()


def inventory(models, tier):
    env = dict(os.environ, KEEL_TLA_MODELS=str(models))
    result = subprocess.run(["sh", str(ROOT / "tools/check_tla.sh"), "--tier", tier, "--list"],
                            env=env, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    require(result.returncode == 0, "tier manifest validation failed:\n" + result.stdout[-4000:])
    ids = [line for line in result.stdout.splitlines() if ID.fullmatch(line)]
    summary = re.findall(r"^check-tla: ([0-9]+) configs in the ", result.stdout, re.M)
    require(ids and len(ids) == len(set(ids)) and len(summary) == 1 and int(summary[0]) == len(ids),
            "empty, duplicate or unrecognized canonical config inventory")
    with (models / "coverage.tsv").open() as stream:
        coverage = {row["model"] + "/" + row["config"]: row for row in
                    csv.DictReader((line for line in stream if not line.startswith("#")), delimiter="\t")}
    canonical = {key for key, row in coverage.items() if
                 (row["tier"] != "dropped" if tier == "full" else row["tier"] == "subset")}
    require(set(ids) == canonical, "canonical tier inventory differs from coverage record")
    items = []
    for config_id in ids:
        model, name = config_id.split("/")
        cfg = models / model / (name + ".cfg")
        text = cfg.read_text()
        facts = coverage[config_id]
        expected = re.findall(r"^\\\* expect: *(.*)$", text, re.M)
        trace = re.findall(r"^\\\* trace: *(.*)$", text, re.M)
        require(len(expected) == 1 and expected[0] == facts["expect"], "expected outcome drift: " + config_id)
        require((trace[0] if trace else "-") == facts["trace"], "expected trace drift: " + config_id)
        allowance = re.findall(r"^\\\* timeout: *(\d+)\s*$", text, re.M)
        items.append({"id": config_id, "expect": expected[0], "trace": trace[0] if trace else "",
                      "config_sha256": digest(cfg.read_bytes()),
                      "modules_sha256": file_set_hash((models / model).glob("*.tla"), models / model),
                      "properties": re.findall(r"^PROPERT(?:Y|IES) +(.+?)\s*$", text, re.M),
                      "invariants": re.findall(r"^INVARIANTS?\b.*$", text, re.M),
                      "timeout_weight_seconds": max(600, int(allowance[0]) if allowance else 600)})
    return items


def make_plan(models, tier, count, weights_path):
    require(tier in ("subset", "full"), "invalid tier")
    items = inventory(models, tier)
    require(type(count) is int and 1 <= count <= len(items), "shard count must be between one and the inventory size")
    weights = json.loads(weights_path.read_text())
    require(weights.get("schema") == SCHEMA, "unknown timing weight schema")
    lookup = {}
    for row in weights["entries"]:
        key = (row["id"], row["config_sha256"], row["modules_sha256"])
        require(key not in lookup, "duplicate timing identity: " + row["id"])
        require(type(row["deciseconds"]) is int and row["deciseconds"] > 0, "invalid timing weight")
        lookup[key] = row
    for item in items:
        row = lookup.get((item["id"], item["config_sha256"], item["modules_sha256"]))
        item["weight_deciseconds"] = row["deciseconds"] if row else item["timeout_weight_seconds"] * 10
        item["weight_source"] = row["source"] if row else "explicit timeout allowance fallback"
    shards = [{"index": i, "ids": [], "weight_deciseconds": 0} for i in range(count)]
    for item in sorted(items, key=lambda x: (-x["weight_deciseconds"], x["id"])):
        shard = min(shards, key=lambda x: (x["weight_deciseconds"], x["index"]))
        shard["ids"].append(item["id"])
        shard["weight_deciseconds"] += item["weight_deciseconds"]
    files = [p for p in models.rglob("*") if p.is_file() and
             (p.suffix in (".tla", ".cfg") or p.name in
              ("tiers.txt", "coverage.tsv", "coverage-waivers.txt", "model-sync.txt"))]
    plan = {"schema": SCHEMA, "tier": tier, "shard_count": count, "source": source_identity(),
            "models_sha256": file_set_hash(files, models), "manifest_sha256": digest(encoded(items)),
            "weights_sha256": digest(weights_path.read_bytes()), "inventory": items, "shards": shards}
    plan["plan_sha256"] = digest(encoded(plan))
    return plan


def checked_plan(path, models, weights):
    plan = json.loads(Path(path).read_text())
    require(plan.get("schema") == SCHEMA, "unknown plan schema")
    current = make_plan(models, plan["tier"], plan["shard_count"], weights)
    require(plan == current, "plan is stale or altered: source, model/manifest identities or assignment differ")
    return plan


def check_log(item, rc, log):
    expected = item["expect"]
    require("temporal properties for the current state space" not in log, "partial temporal check: " + item["id"])
    if expected == "ok":
        require(rc == 0 and "Model checking completed. No error has been found." in log and
                not re.search(r"^Error", log, re.M), "wrong successful outcome: " + item["id"])
    else:
        kind, prop = expected.split(" ", 1)
        if kind == "invariant":
            violations = re.findall(r"^Error: Invariant (.+?) is violated", log, re.M)
            require(rc == 12 and violations == [prop], "wrong named invariant: " + item["id"])
        else:
            # TLC reports action-refinement expressions by source position and temporal
            # violations generically. Exactly one named PROPERTY and no invariant identifies it.
            require(item["properties"] == [prop] and not item["invariants"], "ambiguous named property: " + item["id"])
            pattern = r"^Error: Temporal properties were violated" if kind == "temporal" else r"^Error: Action property .* is violated"
            require(kind in ("temporal", "action") and rc == 13 and re.search(pattern, log, re.M),
                    "wrong named property outcome: " + item["id"])
        require(item["trace"], "missing expected trace: " + item["id"])
        for token in item["trace"].split():
            alternatives = "|".join(re.escape(x) for x in token.strip("()").split("|"))
            require(re.search(r"^(?:State|Back to state) [0-9]+: <(?:" + alternatives + r")[ (]", log, re.M),
                    "missing named trace step " + token + ": " + item["id"])


def read_records(plan, index, directory):
    expected = plan["shards"][index]["ids"]
    items = {x["id"]: x for x in plan["inventory"]}
    files = sorted((directory / "records").glob("*.tsv"), key=lambda x: x.name)
    require({x.name for x in files} == {str(i) + ".tsv" for i in range(1, len(expected) + 1)},
            "missing, extra or incomplete config verdicts")
    records = []
    for i, config_id in enumerate(expected, 1):
        fields = (directory / "records" / (str(i) + ".tsv")).read_text().rstrip("\n").split("\t")
        require(len(fields) == 7 and "\n" not in "".join(fields), "malformed config verdict")
        name, verdict, rc, seconds, outcome, trace, states = fields
        require(name == config_id and verdict == "ok", "failed or duplicate/unexpected config: " + name)
        require(outcome == items[name]["expect"] and trace == items[name]["trace"], "config outcome identity mismatch: " + name)
        elapsed = float(seconds)
        require(math.isfinite(elapsed) and elapsed >= 0, "invalid config runtime")
        log = (directory / "records" / (str(i) + ".log")).read_bytes()
        check_log(items[name], int(rc), log.decode(errors="replace"))
        records.append({"id": name, "expect": outcome, "trace": trace, "seconds": elapsed,
                        "distinct_states": states, "tlc_exit": int(rc), "log_sha256": digest(log)})
    return records


def check_marker(path, tier, count):
    lines = Path(path).read_text().splitlines()
    pairs = [line.split(" ", 1) for line in lines]
    require(all(len(x) == 2 for x in pairs), "malformed completion marker")
    marker = dict(pairs)
    require(len(marker) == len(pairs) and set(marker) == {"tier", "configs", "verdicts", "failed", "result", "elapsed"},
            "malformed or duplicate marker fields")
    require(marker["tier"] == tier + "-partial" and marker["configs"] == str(count) and
            marker["verdicts"] == str(count) and marker["failed"] == "0" and marker["result"] == "OK",
            "incomplete or failed shard marker")
    require(math.isfinite(float(marker["elapsed"])) and float(marker["elapsed"]) >= 0, "invalid marker runtime")


def run_shard(plan, index, output, models, jobs):
    require(type(index) is int and 0 <= index < plan["shard_count"], "invalid shard index")
    require(jobs is None or (type(jobs) is int and jobs > 0), "invalid TLC worker count")
    require(not output.exists(), "shard output already exists: refuse stale evidence")
    output.mkdir(parents=True)
    expected = plan["shards"][index]["ids"]
    write_json(output / "expected.json", {"plan_sha256": plan["plan_sha256"], "source": plan["source"],
                                        "index": index, "ids": expected})
    (output / "configs.txt").write_text("\n".join(expected) + "\n")
    (output / "tmp").mkdir()
    env = dict(os.environ, KEEL_TLA_MODELS=str(models), KEEL_TLA_DONE=str(output / "complete"),
               KEEL_TLA_EVIDENCE=str(output / "records"), KEEL_TLA_LOGS=str(output / "failed"), TMPDIR=str(output / "tmp"))
    command = ["sh", str(ROOT / "tools/check_tla.sh"), "--tier", plan["tier"], "--config-list", str(output / "configs.txt")]
    if jobs:
        command += ["--jobs", str(jobs)]
    interrupted = False
    started = time.monotonic()
    with (output / "tlc.out").open("w") as stream:
        process = subprocess.Popen(command, env=env, stdout=stream, stderr=subprocess.STDOUT, start_new_session=True)
        def stop(signum, _frame):
            nonlocal interrupted
            interrupted = True
            try:
                os.killpg(process.pid, signum)
            except ProcessLookupError:
                pass
        previous = {sig: signal.signal(sig, stop) for sig in (signal.SIGTERM, signal.SIGINT)}
        try:
            code = process.wait()
        finally:
            for sig, handler in previous.items():
                signal.signal(sig, handler)
    report = {"schema": SCHEMA, "plan_sha256": plan["plan_sha256"], "source": plan["source"],
              "models_sha256": plan["models_sha256"], "manifest_sha256": plan["manifest_sha256"],
              "index": index, "expected_ids": expected, "completed_ids": [], "runner_exit": code,
              "seconds": round(time.monotonic() - started, 3), "interrupted": interrupted,
              "status": "INCOMPLETE", "records": []}
    # Preserve actual finished IDs even for an interrupted or failed attempt.
    for path in sorted((output / "records").glob("*.tsv")):
        report["completed_ids"].append(path.read_text().split("\t", 1)[0])
    try:
        require(not interrupted, "shard interrupted")
        report["records"] = read_records(plan, index, output)
        check_marker(output / "complete", plan["tier"], len(expected))
        require(code == 0, "runner process failed")
        require(source_identity() == plan["source"], "source changed while TLC ran")
        report["status"] = "COMPLETE-PASS"
    except (CheckError, OSError, ValueError) as error:
        report["reason"] = str(error)
        if code and not interrupted:
            report["status"] = "FAILED"
    write_json(output / "result.json", report)
    require(report["status"] == "COMPLETE-PASS", report.get("reason", "incomplete shard"))
    return report


def aggregate(plan, results, jobs_result="success", required_tier="full"):
    require(plan["tier"] == required_tier, "a different tier cannot qualify the required " + required_tier + " tier")
    require(jobs_result == "success", "required shard job failed, was cancelled or skipped: " + jobs_result)
    paths = sorted(Path(results).glob("*/result.json"))
    require(len(paths) == plan["shard_count"], "missing or duplicate shard reports")
    seen = set()
    completed = []
    reports = []
    for path in paths:
        report = json.loads(path.read_text())
        index = report.get("index")
        require(type(index) is int and 0 <= index < plan["shard_count"] and index not in seen,
                "duplicate or invalid shard index")
        seen.add(index)
        require(report.get("schema") == SCHEMA and report.get("plan_sha256") == plan["plan_sha256"] and
                report.get("source") == plan["source"] and
                report.get("models_sha256") == plan["models_sha256"] and
                report.get("manifest_sha256") == plan["manifest_sha256"], "mixed source/model manifest or plan")
        require(report.get("status") == "COMPLETE-PASS" and report.get("runner_exit") == 0 and
                report.get("interrupted") is False, "failed or incomplete shard")
        require(report.get("expected_ids") == plan["shards"][index]["ids"], "altered expected config IDs")
        require(type(report.get("seconds")) in (int, float) and math.isfinite(report["seconds"]) and
                report["seconds"] >= 0, "invalid shard runtime")
        records = read_records(plan, index, path.parent)
        require(sorted(report.get("completed_ids", [])) == sorted(x["id"] for x in records), "altered completed IDs")
        require(records == report.get("records"), "altered completed config records")
        check_marker(path.parent / "complete", plan["tier"], len(records))
        completed += [x["id"] for x in records]
        reports.append({"index": index, "seconds": report["seconds"], "configs": len(records)})
    wanted = [x["id"] for x in plan["inventory"]]
    require(len(completed) == len(set(completed)) and sorted(completed) == sorted(wanted),
            "tier config omission or duplication")
    return {"schema": SCHEMA, "status": "COMPLETE-PASS", "tier": plan["tier"],
            "source": plan["source"], "plan_sha256": plan["plan_sha256"],
            "expected_ids": wanted, "completed_ids": sorted(completed), "shards": reports}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--models", type=Path, default=ROOT / "verification/tla")
    parser.add_argument("--weights", type=Path, default=ROOT / "verification/tla/timing-weights.json")
    sub = parser.add_subparsers(dest="operation", required=True)
    p = sub.add_parser("plan"); p.add_argument("--tier", choices=("full", "subset"), default="full")
    p.add_argument("--shards", type=int, default=3); p.add_argument("--output", type=Path, required=True)
    p = sub.add_parser("run"); p.add_argument("--plan", type=Path, required=True)
    p.add_argument("--index", type=int, required=True); p.add_argument("--output", type=Path, required=True)
    p.add_argument("--jobs", type=int)
    p = sub.add_parser("aggregate"); p.add_argument("--plan", type=Path, required=True)
    p.add_argument("--results", type=Path, required=True); p.add_argument("--output", type=Path, required=True)
    p.add_argument("--jobs-result", default="success")
    p.add_argument("--tier", choices=("full", "subset"), default="full")
    sub.add_parser("selftest")
    args = parser.parse_args()
    try:
        if args.operation == "plan":
            plan = make_plan(args.models.resolve(), args.tier, args.shards, args.weights.resolve())
            write_json(args.output, plan)
            print("check-tla-shards: planned", len(plan["inventory"]), "configs; shard weights (deciseconds)",
                  [x["weight_deciseconds"] for x in plan["shards"]])
        elif args.operation == "selftest":
            return subprocess.call([sys.executable, str(ROOT / "tools/check_tla_shards_test.py")])
        else:
            plan = checked_plan(args.plan, args.models.resolve(), args.weights.resolve())
            if args.operation == "run":
                report = run_shard(plan, args.index, args.output.resolve(), args.models.resolve(), args.jobs)
            else:
                report = aggregate(plan, args.results, args.jobs_result, args.tier)
                write_json(args.output, report)
            print("check-tla-shards:", report["status"], args.operation)
        return 0
    except (CheckError, OSError, ValueError, KeyError) as error:
        print("check-tla-shards: FAILED/INCOMPLETE:", error, file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
