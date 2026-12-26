#!/usr/bin/env python3
"""Exercise the CI summary command with real Actions-style files."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


class SummaryChecks(unittest.TestCase):
    def check_summary(self, kind, *expected, report=None, steps=None, absent=(), status="failure"):
        with tempfile.TemporaryDirectory() as tmp:
            output = Path(tmp) / "summary.md"
            output.write_text("Existing summary\n", encoding="utf-8")
            args = [sys.executable, Path(__file__).with_name("ci-summary.py"), "--title", "Fixture job", "--kind", kind]
            if report is not None:
                path = Path(tmp) / "report.json"
                if report != "missing":
                    path.write_text(report if isinstance(report, str) else json.dumps(report), encoding="utf-8")
                args.extend(["--coverage" if kind == "coverage" else "--results", path])
            env = dict(os.environ, GITHUB_STEP_SUMMARY=str(output), CI_JOB_STATUS=status,
                       CI_STEPS=json.dumps(steps or {}), GITHUB_SERVER_URL="https://github.com",
                       GITHUB_REPOSITORY="example/project", GITHUB_RUN_ID="42")
            subprocess.run(args, env=env, check=True)
            summary = output.read_text(encoding="utf-8")
            self.assertTrue(summary.startswith("Existing summary\n"))
            for text in ("Fixture job", f"**Job status: {status}**", *expected):
                self.assertIn(text, summary)
            for text in absent:
                self.assertNotIn(text, summary)

    def test_host_failure_and_runner_exit_are_visible(self):
        self.check_summary("host", "| 2 | 1 | 1 | 0 |", "Runner exit status: 1", r"broken\|test", "expected &lt;value&gt;",
                           report={"runner_returncode": 1, "results": [
                               {"id": "ok", "outcome": "pass"},
                               {"id": "broken|test", "outcome": "fail", "failures": ["expected <value>\nnext line"]},
                           ]})

    def test_qemu_skips_are_not_reported_as_passes(self):
        self.check_summary("qemu", "| 3 | 1 | 1 | 1 |", "boot timed out", "Hardware validation: not run",
                           report={"total": 3, "passed": 2, "failed": 1, "results": [
                               {"id": "ok", "outcome": "pass"},
                               {"id": "unsupported", "outcome": "pass", "diagnostics": {"detailed_outcome": "skipped"}},
                               {"id": "hung", "outcome": "fail", "failures": ["boot timed out"],
                                "diagnostics": {"detailed_outcome": "timeout", "attempts": 2}},
                           ]})

    def test_coverage_gate_does_not_hide_failed_test_step(self):
        self.check_summary("coverage", "90.00% (90/100 lines)", "85.00%", "| coverage | failure |",
                           report={"lines": {"covered": 90, "count": 100, "percent": 90.0}, "min_required": 85.0},
                           steps={"coverage": {"outcome": "failure"}})

    def test_missing_and_malformed_results_are_explicit(self):
        for report in ("missing", "{truncated", {"results": "bad schema"}, {"results": [{}]}):
            with self.subTest(report=report):
                self.check_summary("host", "Test counts unavailable", report=report, absent=("| 0 | 0 | 0 | 0 |",))

    def test_missing_coverage_is_explicit(self):
        self.check_summary("coverage", "Coverage unavailable", report="missing")

    def test_artifact_links_and_skipped_steps(self):
        url = "https://github.com/example/project/actions/runs/42/artifacts/99"
        self.check_summary("sanitizers", url, "| fuzz | skipped |", "image artifact: not uploaded", steps={
            "tsan": {"outcome": "failure"}, "fuzz": {"outcome": "skipped"},
            "results_artifact": {"outcome": "success", "outputs": {"artifact-url": url}},
            "image_artifact": {"outcome": "success", "outputs": {}},
        })

    def test_board_success_is_build_only(self):
        self.check_summary("board", "Build-only", "Hardware validation: not run", absent=("Tests passed",), status="success")


if __name__ == "__main__":
    unittest.main()
