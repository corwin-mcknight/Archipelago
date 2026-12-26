#!/usr/bin/env python3
"""Append CI evidence to GITHUB_STEP_SUMMARY without replacing any test command.

Run after artifact uploads with CI_STEPS=${{ toJSON(steps) }} and
CI_JOB_STATUS=${{ job.status }}. Missing reports are normal after a setup/build
failure: report the missing evidence while retaining the original step outcomes.
"""

import argparse
import html
import json
import os
from pathlib import Path
import sys


SCOPES = {
    "host": "Hosted kernel tests with ASan and UBSan.",
    "coverage": "Hosted kernel line coverage; the test runner and coverage gate must both pass.",
    "qemu": "Freestanding kernel tests under QEMU emulation.",
    "board": "Build-only: JH7110 kernel and SD image generation.",
    "sanitizers": "ThreadSanitizer stress tests and bounded parser/data-structure fuzzing.",
}


def text(value):
    """Keep report content on one Markdown line, without interpreting its markup."""
    value = html.escape(str(value)).replace("\n", " ").replace("\r", " ")
    for character in "\\`*_[]|":
        value = value.replace(character, "\\" + character)
    return value


def summarize(path, label, render):
    try:
        report = json.loads(path.read_text(encoding="utf-8"))
        if not isinstance(report, dict):
            raise ValueError("expected a JSON object")
        return render(report)
    except (OSError, ValueError, KeyError, TypeError) as error:
        return [f"**{label} unavailable:** {text(path)} ({text(error)}).", ""]


def test_summary(report):
    results = report["results"]
    if not isinstance(results, list):
        raise ValueError("invalid results array")
    for result in results:
        if not (isinstance(result, dict) and isinstance(result.get("id"), str)
                and result.get("outcome") in ("pass", "fail", "incomplete")
                and isinstance(result.get("diagnostics", {}), dict)
                and isinstance(result.get("failures", []), list)):
            raise ValueError("invalid results array")

    # QEMU's shared schema counts skips as passes. Preserve the richer outcome.
    skipped = sum(result.get("diagnostics", {}).get("detailed_outcome") == "skipped"
                  for result in results)
    failed = [result for result in results if result["outcome"] != "pass"]
    passed = len(results) - skipped - len(failed)
    lines = ["| Total | Passed | Failed / incomplete | Skipped |",
             "| ---: | ---: | ---: | ---: |",
             f"| {len(results)} | {passed} | {len(failed)} | {skipped} |", ""]
    if "runner_returncode" in report:
        lines.extend([f"Runner exit status: {text(report['runner_returncode'])}.", ""])
    if failed:
        lines.extend(["**Failures** (up to 20; full diagnostics are in the artifacts):", ""])
        for result in failed[:20]:
            reason = "; ".join(str(value) for value in result.get("failures", []))
            lines.append(f"- **{text(result['id'])}**: {text((reason or result['outcome'])[:1000])}")
        lines.append("")
    return lines


def coverage_summary(report):
    coverage = report["lines"]
    percent = float(coverage["percent"])
    covered, total = int(coverage["covered"]), int(coverage["count"])
    minimum = report.get("min_required")
    lines = [f"**Line coverage: {percent:.2f}% ({covered}/{total} lines).**", ""]
    if minimum is not None:
        minimum = float(minimum)
        outcome = "met" if percent >= minimum else "not met"
        lines.extend([f"Line coverage gate: {minimum:.2f}% — {outcome}.", ""])
    return lines


def step_summary(steps):
    if not steps:
        return []
    lines = ["| Step | Outcome |", "| --- | --- |"]
    artifacts = []
    for name, step in steps.items():
        label = text(name.replace("_", " "))
        lines.append(f"| {label} | {text(step.get('outcome', 'unknown'))} |")
        if name.endswith("_artifact"):
            url = step.get("outputs", {}).get("artifact-url")
            artifacts.append(f"- [{label}]({url})" if url else f"- {label}: not uploaded; inspect the upload step and logs.")
    lines.append("")
    if artifacts:
        lines.extend(["**Artifacts** (retained for 14 days):", "", *artifacts, ""])
    return lines


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--title", required=True)
    parser.add_argument("--kind", choices=SCOPES, required=True)
    parser.add_argument("--results", type=Path)
    parser.add_argument("--coverage", type=Path)
    args = parser.parse_args()

    lines = [f"## {text(args.title)}", "",
             f"**Job status: {text(os.environ.get('CI_JOB_STATUS', 'unknown'))}**", "",
             SCOPES[args.kind], "", "**Hardware validation: not run in this job.**", ""]
    if args.results:
        lines.extend(summarize(args.results, "Test counts", test_summary))
    if args.coverage:
        lines.extend(summarize(args.coverage, "Coverage", coverage_summary))
    steps = json.loads(os.environ.get("CI_STEPS", "{}"))
    lines.extend(step_summary(steps))
    server = os.environ.get("GITHUB_SERVER_URL", "https://github.com")
    repo, run = os.environ.get("GITHUB_REPOSITORY"), os.environ.get("GITHUB_RUN_ID")
    if repo and run:
        lines.extend([f"[Workflow run and full logs]({server}/{repo}/actions/runs/{run})", ""])
    summary = "\n".join(lines) + "\n"
    destination = os.environ.get("GITHUB_STEP_SUMMARY")
    if destination:
        with open(destination, "a", encoding="utf-8") as output:
            output.write(summary)
    else:
        sys.stdout.write(summary)


if __name__ == "__main__":
    main()
