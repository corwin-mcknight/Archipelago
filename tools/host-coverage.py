#!/usr/bin/env python3
"""Run hosted tests with LLVM instrumentation and optionally enforce --min or COV_MIN."""

import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
IGNORE_REGEX = r"(/tests/|/usr/|/include/c\+\+/|/musl/)"


def find_tool(name):
    if path := shutil.which(name):
        return path
    if versions := sorted(Path("/usr/lib").glob(f"llvm*/bin/{name}")):
        return versions[-1]
    sys.exit(f"host-coverage: {name} not found (install LLVM and add its bin directory to PATH)")


def run(*cmd, **kwargs):
    print("  $", " ".join(map(str, cmd)))
    return subprocess.run(cmd, check=True, **kwargs)


def collect(runner, directory, names=(), minimum=None):
    profdata, cov = find_tool("llvm-profdata"), find_tool("llvm-cov")
    raw = directory / "raw"
    raw.mkdir(parents=True)
    print("[host-coverage] running host tier under instrumentation")
    # Forked children merge into the same profile. Export it even if a test failed.
    env = dict(os.environ, LLVM_PROFILE_FILE=str(raw / "%m.profraw"), ASAN_OPTIONS="abort_on_error=1:detect_leaks=0")
    status = subprocess.run([runner, *names], cwd=ROOT, env=env).returncode
    profiles = list(raw.glob("*.profraw"))
    if not profiles:
        sys.exit("host-coverage: no .profraw produced -- was the runner built with COVERAGE=1?")

    merged = directory / "cov.profdata"
    run(profdata, "merge", "-sparse", *profiles, "-o", merged)
    output = run(cov, "export", "-summary-only", f"-instr-profile={merged}",
                 f"-ignore-filename-regex={IGNORE_REGEX}", runner, stdout=subprocess.PIPE)
    totals = json.loads(output.stdout)["data"][0]["totals"]
    lines = totals["lines"]
    summary = dict(tier="host", lines=lines, functions=totals.get("functions"),
                   regions=totals.get("regions"), min_required=minimum)
    (directory / "coverage.json").write_text(json.dumps(summary, indent=2))

    pct = lines["percent"]
    print(f"\nhost line coverage: {pct:.2f}% ({lines['covered']}/{lines['count']} lines)")
    print(f"artifacts: {directory}/ (coverage.json, cov.profdata)")
    if minimum is not None:
        if pct < minimum:
            print(f"FAIL: below gate of {minimum:.2f}%")
            return 1
        print(f"OK: meets gate of {minimum:.2f}%")
    if status:
        print(f"FAIL: host runner exited with status {status}")
    return int(status != 0)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--min", type=float, default=os.getenv("COV_MIN") or None)
    parser.add_argument("names", nargs="*")
    args = parser.parse_args()
    directory = ROOT / "build/host-cov"
    shutil.rmtree(directory, ignore_errors=True)
    # Plume tracks COVERAGE in the installed tool's identity, including across architectures.
    print("[host-coverage] building instrumented runner")
    run(sys.executable, "-m", "plume", "build", "test/kernel-testrunner", cwd=ROOT, env=dict(os.environ, COVERAGE="1"))
    sys.path.insert(0, str(ROOT))
    from plume.cli import _find_config
    from plume.config import Config

    config = _find_config()
    tools = Path(Config(ROOT / config).get("tools_path"))
    sys.exit(collect(tools / "kernel-testrunner/host-test-runner", directory, args.names, args.min))
