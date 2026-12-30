"""Exercise incremental builds and packaging in a disposable two-package project."""

from contextlib import redirect_stdout
import io
import os
from pathlib import Path
import tarfile
import tempfile
import unittest
from unittest.mock import patch

from plume.builder import build_needed, orchestrate
from plume.config import Config
from plume.env import get_build_env
from plume.initrd import INITRD_PATH, assemble_initrd
from plume.repository import load_packages
from plume.stamp import _tree_hashes


class BuildChecks(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        repo = self.root / "repo"
        config = repo / "config/x86_64.yaml"
        config.parent.mkdir(parents=True)
        config.write_text("""config:
  arch: x86_64
  repo_path: ./repo
  source_dir: ./src
  build_dir: ./build
  tmp_path: ./build/tmp
  sysroot: ./build/sysroot
  tools_path: ./build/tools
""")
        self.config = Config(config)
        manifest = repo / "packages.yml"
        manifest.write_text("lib/input: {}\nsys/runtime:\n  dependencies: [lib/input]\n")
        self.packages = load_packages(manifest, arch="x86_64")
        self.sysroot = Path(self.config.get("sysroot"))
        self.runtime = self.packages[1]
        source = repo / "packages/lib/input"
        source.mkdir(parents=True)
        self.input = source / "value"
        self.input.write_text("first")
        (source / "Makefile").write_text("""pkg_get_source pkg_configure pkg_build:
	@true
pkg_install:
	cp -p $(FILESDIR)/value $(D)/value
""")
        self.recipe = repo / "packages/sys/runtime/Makefile"
        self.recipe.parent.mkdir(parents=True)
        self.recipe.write_text("""pkg_get_source pkg_configure:
	@true
pkg_build: $(OBJ_DIR)/loader
$(OBJ_DIR)/loader: $(SYSROOT)/value
	mkdir -p $(OBJ_DIR)
	cp $< $@
pkg_install:
	mkdir -p $(D)/boot $(D)/usr/share/initrd/bootstrap $(D)/usr/share/initrd/etc
	echo "phase elf_loader" > $(D)/usr/share/initrd/etc/bootstrap.conf
	echo init > $(D)/boot/init.bin
	cp $(OBJ_DIR)/loader $(D)/usr/share/initrd/bootstrap/elf_loader.elf
	echo old > $(D)/usr/share/initrd/old
""")
        self.build()

    def build(self, expected=0):
        _tree_hashes.cache_clear()  # Each build represents a new Plume invocation.
        with redirect_stdout(io.StringIO()) as log:
            status = orchestrate(self.config, self.packages, self.packages, jobs=2)
        self.assertEqual(status, expected, log.getvalue())

    def test_changed_dependency_with_old_timestamp(self):
        self.input.write_text("second")
        os.utime(self.input, (1, 1))
        self.build()
        assemble_initrd(self.sysroot)
        with tarfile.open(self.sysroot / INITRD_PATH) as archive:
            self.assertEqual(archive.extractfile("bootstrap/elf_loader.elf").read(), b"second")
        self.assertIsNone(build_needed(self.config, self.runtime))

    def test_flag_change_invalidates_objects(self):
        marker = Path(get_build_env(self.config, self.runtime)["OBJ_DIR"]) / "stale.o"
        marker.touch()
        with patch.dict(os.environ, CFLAGS="-DCHANGED_BUILD_MODE"):
            self.build()
        self.assertFalse(marker.exists())

    def test_failed_install_and_removed_files(self):
        recipe = self.recipe.read_text()
        self.recipe.write_text(recipe.replace("/old", "/partial") + "\tfalse\n")
        self.build(expected=1)
        self.recipe.write_text(recipe)
        _tree_hashes.cache_clear()
        self.assertIsNotNone(build_needed(self.config, self.runtime), "failed install left a valid stamp")
        self.build()
        assemble_initrd(self.sysroot)
        image = self.sysroot / INITRD_PATH
        with tarfile.open(image) as archive:
            self.assertIn("old", archive.getnames())
            self.assertNotIn("partial", archive.getnames())
        previous = image.read_bytes()
        os.utime(self.sysroot / "usr/share/initrd/old", (1, 1))
        assemble_initrd(self.sysroot)
        self.assertEqual(image.read_bytes(), previous)
        self.recipe.write_text(recipe.replace("/old", "/new"))
        self.build()
        assemble_initrd(self.sysroot)
        with tarfile.open(image) as archive:
            self.assertIn("new", archive.getnames())
            self.assertNotIn("old", archive.getnames())


if __name__ == "__main__":
    unittest.main()
