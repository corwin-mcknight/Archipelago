"""Check the executable contract independently of the target linker."""

import json
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest

from repo.packages.shared import mantool


def executable(machine=62):
    header = mantool.ELF.pack(b"\x7fELF\x02\x01\x01", 2, machine, 1, 0x400000,
                              64, 0, 0, 64, 56, 1, 0, 0, 0)
    load = mantool.PH.pack(1, 5, 4096, 0x400000, 0, 5, 5, 4096)
    return (header + load).ljust(4096, b"\0") + b"image"


class ManifestChecks(unittest.TestCase):
    example = {
        "application": {"id": "org.demo.reader", "name": "Reader"},
        "requires": {"files": "org.files.v2"},
        "optional": {"audio": "org.audio"},
        "provides": ["org.convert"],
        "activation": "on-demand",
        "entitlements": {"required": {"files.read": {"arguments": "all"}, "info": True},
                         "optional": {"network": ["host", "localhost"], "write": []}},
    }

    def test_roundtrip_and_replacement(self):
        for machine in (62, 243):
            original = executable(machine)
            self.assertIsNone(mantool.inspect(original))
            image = mantool.attach(original, self.example)
            self.assertEqual(mantool.inspect(image), self.example)
            self.assertEqual(image[4096:4101], b"image")
            self.assertEqual(mantool.attach(image, dict(reversed(list(self.example.items())))), image)
            updated = mantool.attach(image, {"requires": {"files": "org.files.v1"}})
            self.assertEqual(mantool.inspect(updated), {"requires": {"files": "org.files.v1"}})
            self.assertEqual(mantool.strip(updated), original)
            self.assertIsNone(mantool.inspect(mantool.strip(image)))

    def test_structural_errors(self):
        image = mantool.attach(executable(), self.example)
        for n in (0, 63, 65, 4097, len(image) - 1):
            with self.assertRaises(ValueError):
                mantool.inspect(image[:n])
        for k, v in ((32, 2**63), (64 + 8, 2**63)):
            broken = bytearray(image)
            struct.pack_into("<Q", broken, k, v)
            with self.assertRaises(ValueError):
                mantool.inspect(broken)
        broken = image.replace(b"AMNF", b"amNF")
        with self.assertRaises(ValueError):
            mantool.inspect(broken)
        with self.assertRaises(ValueError):
            mantool.attach(image, {"requires": {"x": "one"}, "optional": {"x": "two"}})
        for value in (False, {}, ["x", "x"], {"arguments": -1}, {"arguments": True}, [""]):
            with self.assertRaises(ValueError):
                mantool.compile_manifest({"entitlements": {"required": {"read": value}}})

    def test_command_line_and_atomic_failure(self):
        with tempfile.TemporaryDirectory() as tmp:
            image = Path(tmp) / "cat"
            source = Path(tmp) / "cat.json"
            image.write_bytes(executable())
            image.chmod(0o755)
            source.write_text(json.dumps(self.example))
            tool = Path(__file__).resolve().parents[1] / "tools/mantool"

            def run(*args, ok=True):
                result = subprocess.run([tool, *args], capture_output=True, text=True)
                self.assertEqual(result.returncode == 0, ok, result.stderr)
                return result.stdout

            run("attach", image, source)
            self.assertEqual(image.stat().st_mode & 0o777, 0o755)
            self.assertEqual(json.loads(run("inspect", image)), self.example)
            run("validate", image)
            run("extract", image, source)
            self.assertEqual(json.loads(source.read_text()), self.example)
            before = image.read_bytes()
            source.write_text('{"optional": {}, "optional": {}}')
            run("attach", image, source, ok=False)
            self.assertEqual(image.read_bytes(), before)
            run("strip", image)
            self.assertEqual(image.read_bytes(), executable())
