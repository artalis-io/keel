"""Run isolated OpenSSL component profiles and write one JSON evidence record."""
import argparse
import collections
import hashlib
import json
import pathlib
import platform
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent
PROBE = HERE / "pq"
CLASSIC = "X25519"
HYBRID = "X25519MLKEM768"
EC = "P-256"
ML = "ML-DSA-65"
FRAGMENTS = [0, 257, 1, 7, 31, 127, 512, 1024, 4096, 16384, 0, 257]


def output(*args):
    return subprocess.check_output(args, cwd=HERE, text=True, timeout=15).strip()


def run(group, auth, chain, required):
    profile = dict(group=group, auth=auth, intermediate=chain, required=required)
    cmd = [PROBE, group, auth] + (["chain"] if chain else [])
    try:
        proc = subprocess.run(cmd, capture_output=True, text=True, timeout=70)
        rows = [json.loads(line) for line in proc.stdout.splitlines()]
        if proc.returncode == 77 and len(rows) == 1 and rows[0]["status"] == "skip":
            return dict(profile, status="skip", reason=rows[0]["reason"])
        if proc.returncode or [r["fragment"] for r in rows[:-2]] != FRAGMENTS:
            return dict(profile, status="fail", code=proc.returncode, error=proc.stderr[-2048:])
        rows, batches = rows[:-2], rows[-2:]
        if [b["batch"] for b in batches] != [1, 4] or any(b["status"] != "pass" for b in batches):
            return dict(profile, status="fail", error="missing concurrent handshakes")
        for i, row in enumerate(rows):
            expected = dict(group=group, mtls=auth, tls="1.3", status="pass",
                            resumed=int(i == len(rows) - 1), chain_depth=2 + int(chain),
                            bio="memory" if FRAGMENTS[i] else "socket")
            if any(row[k] != v for k, v in expected.items()):
                return dict(profile, status="fail", error="unexpected profile or fallback")
        return dict(profile, status="pass", trials=rows, batches=batches)
    except (subprocess.TimeoutExpired, ValueError, KeyError, TypeError, OSError) as exc:
        return dict(profile, status="fail", error=str(exc))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--require", choices=["control", "hybrid", "combined"], default="control")
    parser.add_argument("--repeat", type=int, choices=range(1, 21), default=1)
    args = parser.parse_args()
    version, flags, compiler = output(PROBE, "--version").splitlines()
    report = dict(commit=output("git", "rev-parse", "HEAD"),
                  dirty=bool(output("git", "status", "--porcelain")),
                  probe_sha256=hashlib.sha256(PROBE.read_bytes()).hexdigest(),
                  backend="component: AF_UNIX socketpair and memory BIO, no event loop",
                  os=platform.platform(), arch=platform.machine(), compiler=compiler,
                  provider=version, provider_flags=flags, profiles=[])
    for _ in range(args.repeat):
        for group in (CLASSIC, HYBRID, "SecP256r1MLKEM768", "SecP384r1MLKEM1024"):
            for auth in (EC, ML):
                required = ((group == CLASSIC and auth == EC) or
                            (group == HYBRID and auth == EC and args.require != "control") or
                            (group in (CLASSIC, HYBRID) and args.require == "combined"))
                report["profiles"].append(run(group, auth, False, required))
        report["profiles"].append(run(HYBRID, ML, True, args.require == "combined"))
        for group in ("MLKEM768", "MLKEM1024"):
            report["profiles"].append(run(group, EC, False, False))
    profiles = report["profiles"]
    counts = collections.Counter(p["status"] for p in profiles)
    report["counts"] = {k: counts[k] for k in ("pass", "fail", "skip")}
    report["completed_trials"] = sum(len(p.get("trials", [])) for p in profiles)
    report["batch_handshakes"] = sum(b["batch"] for p in profiles for b in p.get("batches", []))
    failed = any(p["status"] == "fail" or (p["required"] and p["status"] != "pass")
                 for p in profiles)
    report["qualified"] = not failed
    json.dump(report, sys.stdout, indent=2)
    print()
    return int(failed)


if __name__ == "__main__":
    sys.exit(main())
