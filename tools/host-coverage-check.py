#!/usr/bin/env python3
"""Check coverage exports survive a real failing, instrumented runner."""

import json
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import tempfile


def main():
    collect = runpy.run_path(str(Path(__file__).with_name("host-coverage.py")))["collect"]
    compiler = os.environ.get("CXX", shutil.which("clang++"))
    if not compiler:
        raise SystemExit("clang++ not found")
    with tempfile.TemporaryDirectory(prefix="archipelago-host-coverage-") as tmp:
        directory = Path(tmp)
        source = directory / "failure.cpp"
        source.write_text("int main(int argc, char**) { return argc > 0 ? 1 : 0; }\n")
        runner = directory / "runner"
        subprocess.run([compiler, "-fprofile-instr-generate", "-fcoverage-mapping", str(source),
                        "-o", str(runner)], check=True)
        result = collect(runner, directory / "coverage")
        summary = json.loads((directory / "coverage/coverage.json").read_text())
        assert summary["lines"]["count"] > 0, summary
        assert (directory / "coverage/cov.profdata").is_file()
        assert result != 0, "coverage command hid the instrumented runner's failure"
        print("host coverage: failed runner returned failure and preserved coverage artifacts")


if __name__ == "__main__":
    main()
