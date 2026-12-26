#!/usr/bin/env python3
"""Regression checks for native environment selection (no installed tools required)."""

from contextlib import redirect_stdout
import io
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
from unittest.mock import patch

import doctor


def executable(path, body):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text("#!/bin/sh\n" + body + "\n")
    path.chmod(0o755)


class EnvironmentChecks(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix="archipelago environment ")
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name).resolve()

    def wrapper(self, system, commands, brew):
        checkout = self.root / "checkout with spaces"
        (checkout / "tools").mkdir(parents=True)
        wrapper = shutil.copy(doctor.ROOT / "tools/dev", checkout / "tools/dev")
        fake = self.root / "commands"
        executable(fake / "uname", f"echo {system}")
        executable(fake / "brew", brew)
        paths = [checkout / ".venv/bin/python3", *(checkout / name for name in commands)]
        for path in paths:
            executable(path, "exit 0")
        env = dict(os.environ, PATH=f"{fake}:/usr/bin:/bin", FIXTURE_ROOT=str(checkout))
        script = 'pwd; for tool do command -v "$tool" || exit 1; done; python3'
        result = subprocess.run([wrapper, "/bin/sh", "-c", script, "sh", *(p.name for p in paths)],
                                cwd=self.root, env=env, text=True, capture_output=True, check=True)
        self.assertEqual(result.stderr, "")
        self.assertEqual(result.stdout.splitlines(), [str(self.root), *map(str, paths)])

    def test_darwin_selects_brew_tools_and_checkout_python_from_other_cwd(self):
        self.wrapper("Darwin", ["llvm/bin/clang", "lld/bin/ld.lld", "make/libexec/gnubin/make",
                                "coreutils/libexec/gnubin/sha256sum", "curl/bin/curl"],
                     'test "$1" = --prefix || exit 1\nprintf "%s/%s\\n" "$FIXTURE_ROOT" "$2"')

    def test_linux_uses_local_python_without_brew(self):
        self.wrapper("Linux", [], 'echo "brew should not run" >&2; exit 99')

    def test_doctor_tool_diagnostics(self):
        with patch.dict(os.environ, PATH=str(self.root)), redirect_stdout(io.StringIO()) as output:
            self.assertFalse(doctor.check_tool("ld.lld"))
            self.assertEqual(list(self.root.iterdir()), [])
            executable(self.root / "clang", 'echo "clang version 16.0.0"')
            self.assertFalse(doctor.check_tool("clang", minimum=17))
        self.assertIn("MISSING ld.lld", output.getvalue())
        self.assertIn("LLVM 17+ required", output.getvalue())

    def run_doctor(self, system, arch, expected):
        real_check = doctor.check_tool
        required = next(line.split("==", 1)[1] for line in (doctor.ROOT / "requirements.txt").read_text().splitlines()
                        if line.startswith("PyYAML=="))

        def check(name, minimum=None):
            return real_check(name, minimum) if system == "Linux" and name in ("ar", "tar") else True

        before = set(self.root.rglob("*"))
        with patch.dict(os.environ, PATH=str(self.root)), patch.object(doctor.platform, "system", return_value=system), \
                patch.object(doctor, "check_tool", check), patch.object(doctor.sys, "prefix", str(doctor.ROOT / ".venv")), \
                patch.object(doctor.importlib.metadata, "version", return_value=required), redirect_stdout(io.StringIO()) as out:
            self.assertEqual(doctor.main(["--arch", arch]), expected, out.getvalue())
        self.assertEqual(set(self.root.rglob("*")), before)
        return out.getvalue()

    def test_doctor_macos_sdk(self):
        self.assertIn("xcrun", self.run_doctor("Darwin", "x86_64", 1))
        for kind, status, expected in (("missing", 0, 1), ("file", 0, 1), ("directory", 1, 1), ("directory", 0, 0)):
            with self.subTest(kind=kind, status=status):
                sdk = self.root / f"{kind}-{status}.sdk"
                if kind == "file":
                    sdk.touch()
                elif kind == "directory":
                    sdk.mkdir()
                executable(self.root / "xcrun", 'test "$*" = "--sdk macosx --show-sdk-path" || exit 99\n'
                           f'printf "%s\\n" "{sdk}"\nexit {status}')
                self.assertIn("SDK", self.run_doctor("Darwin", "x86_64", expected))

    def test_doctor_checks_archive_tools_on_linux(self):
        output = self.run_doctor("Linux", "riscv64", 1)
        self.assertIn("MISSING ar", output)
        self.assertIn("MISSING tar", output)


if __name__ == "__main__":
    unittest.main()
