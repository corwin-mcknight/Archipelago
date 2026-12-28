#!/usr/bin/env python3
"""Check how Actions reports skipped, failed and missing tests."""

import json
from pathlib import Path
import subprocess
import sys
import tempfile


with tempfile.TemporaryDirectory() as tmp:
    report = Path(tmp) / "report.json"
    command = [sys.executable, Path(__file__).with_name("ci-summary.py"),
               "--title", "Checks", "--kind", "host", "--results", report]
    env = {"CI_JOB_STATUS": "failure"}
    missing = subprocess.check_output(command, env=env, text=True)
    assert "Test counts unavailable" in missing, missing

    report.write_text(json.dumps({"runner_returncode": 1, "results": [
        {"id": "unsupported", "outcome": "pass", "diagnostics": {"detailed_outcome": "skipped"}},
        {"id": "broken", "outcome": "fail", "failures": ["test crashed"]},
    ]}))
    summary = subprocess.check_output(command, env=env, text=True)
    for expected in ("Job status: failure", "| 2 | 0 | 1 | 1 |", "Runner exit status: 1", "test crashed"):
        assert expected in summary, summary
