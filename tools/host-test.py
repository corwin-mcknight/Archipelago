#!/usr/bin/env python3
"""Stream the fork-per-test runner to the console log and hosted reports."""

import json
import os
from pathlib import Path
import subprocess
import sys

from harness_protocol import TestResult, write_summary

RUNNER = Path("build/tools/kernel-testrunner/host-test-runner")
ARTIFACTS = Path("build/host-test-artifacts")
PREFIX = "@@HARNESS "


def capture(stream):
    with (ARTIFACTS / "console.log").open("w") as console, (ARTIFACTS / "events.jsonl").open("w") as events:
        for line in stream:
            console.write(line)
            stripped = line.strip()
            if stripped.startswith(PREFIX):
                try:
                    event = json.loads(stripped[len(PREFIX):])
                except json.JSONDecodeError:
                    pass
                else:
                    print(json.dumps(event), file=events)
                    yield event
                    continue
            sys.stdout.write(line)


def aggregate(events):
    results = {}
    current = None
    for event in events:
        kind = event.get("event")
        if kind == "error" and current:
            current.failures.append(event.get("message", ""))
        if kind not in ("test_start", "test_end", "test_meta"):
            continue
        name = event.get("name", "?")
        result = results.setdefault(name, TestResult(name, "host"))
        if kind == "test_start":
            current = result
            result.outcome = "incomplete"
        elif kind == "test_meta":
            result.diagnostics.update({k: v for k, v in event.items() if k not in ("event", "name")})
        else:
            current = None
            result.outcome = "pass" if event.get("status") == "pass" else "fail"
            result.duration_ns = event.get("duration_ns")
            reason = event.get("reason")
            if reason and result.outcome == "fail" and reason not in result.failures:
                result.failures.append(reason)
    for result in results.values():
        if result.outcome == "incomplete":
            result.outcome = "fail"
            result.failures.append("no test_end (test crashed or hung)")
    return list(results.values())


def main(argv):
    if not RUNNER.exists():
        print(f"host-test: runner not found at {RUNNER}", file=sys.stderr)
        print("  build it first: python3 -m plume build test/kernel-testrunner", file=sys.stderr)
        return 2

    ARTIFACTS.mkdir(parents=True, exist_ok=True)
    env = os.environ.copy()
    env.setdefault("ASAN_OPTIONS", "abort_on_error=1:detect_leaks=0")
    env.setdefault("UBSAN_OPTIONS", "abort_on_error=1:print_stacktrace=1")
    with subprocess.Popen([RUNNER.resolve(), *argv], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          text=True, env=env) as proc:
        results = aggregate(capture(proc.stdout))

    passed, failed = write_summary(ARTIFACTS / "harness.json", "host", results, runner_returncode=proc.returncode)
    for result in results:
        if result.outcome != "pass":
            print(f"  FAIL {result.name}")
            for msg in result.failures:
                print(f"        {msg}")
    print(f"\nhost tier: {passed}/{len(results)} passed, {failed} failed")
    print(f"artifacts: {ARTIFACTS}/")
    return int(bool(failed or proc.returncode))


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
