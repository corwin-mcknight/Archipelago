"""Self-checks for target qualifier, config overlay, and staleness logic.

Run with `python3 -m plume.selfcheck`. These cover the branchy parts that a
build alone would not exercise: base-config merging, the arch/board
qualifier, content-hash staleness, and compose conflict detection.
Everything else is covered by actually building a target.
"""

import os
import sys
import tempfile
from pathlib import Path

import yaml

from plume.config import Config
from plume.package import Package


def _write(root, name, body):
    path = root / "repo/config" / f"{name}.yaml"
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(body, encoding="utf-8")
    return path


def _expect_invalid_config(path, message):
    try:
        Config(path)
    except ValueError as e:
        assert message in str(e), e
    else:
        raise AssertionError(f"{path.name} should be rejected")


def project_config(root, arch="x86_64", **options):
    """Create a minimal on-disk build configuration for isolated package checks."""
    build = f"./build/{arch}"
    config = dict(arch=arch, build_dir=build, tmp_path=f"{build}/tmp", sysroot=f"{build}/sysroot",
                  tools_path="./build/tools", source_dir="./src", repo_path="./repo")
    config.update(options)
    return Config(_write(root, arch, yaml.safe_dump({"config": config})))


def check_overlay_merge(root):
    base = project_config(root, "riscv64", board="virt", triple="riscv64-unknown-none", cc="clang", memory=256)
    cfg = Config(_write(root, "riscv64^visionfive2", "config:\n  base: riscv64\n  board: visionfive2\n  memory: 8192\n"))
    assert cfg.get_arch() == "riscv64" and cfg.get_board() == "visionfive2"
    assert cfg.target_name() == "riscv64^visionfive2"
    assert cfg.get("triple") == "riscv64-unknown-none" and cfg.get("cc") == "clang"
    assert cfg.get("memory") == 8192 and cfg.get("base") is None
    assert os.path.isabs(cfg.get("build_dir"))
    assert base.build_hash == cfg.build_hash, "board and memory should not invalidate shared packages"
    other = _write(root, "riscv64^oddball", "config:\n  base: riscv64\n  board: oddball\n  triple: riscv32-unknown-none\n")
    assert base.build_hash != Config(other).build_hash


def check_bad_base(root):
    missing = _write(root, "x86_64^ghost", "config:\n  base: nonexistent\n  board: ghost\n")
    _expect_invalid_config(missing, "not found")

    _write(root, "a", "config:\n  base: b\n  arch: x86_64\n")
    loop = _write(root, "b", "config:\n  base: a\n  arch: x86_64\n")
    _expect_invalid_config(loop, "circular")


def check_qualifier(_root):
    for arch, board, varies, suffix in [
        ("riscv64", "virt", ["board"], "~riscv64^virt"),
        ("riscv64", "virt", [], "~riscv64"),
        ("riscv64", "", ["board"], "~riscv64"),
        ("", "", ["board"], ""),
    ]:
        pkg = Package.parse("sys/kernel", {"varies_by": varies}, arch=arch, board=board)
        assert pkg.qualified_name == "sys/kernel" + suffix, pkg.qualified_name
        assert pkg.variant_suffix == ("^virt" if "^" in suffix else "")
        if board:
            assert pkg.varies_by_board == bool(varies)


def check_arches_gating_ignores_board(_root):
    """`arches:` gates on the architecture; a board narrows a target, it never
    changes which arch that target is."""
    gated = {"description": "g", "arches": ["riscv64"], "varies_by": ["board"]}
    assert Package.parse("boot/edk2", gated, arch="riscv64", board="visionfive2").supported
    assert not Package.parse("boot/edk2", gated, arch="x86_64", board="pc").supported


def check_base_cannot_escape_config_dir(root):
    _write(root, "riscv64", "config:\n  arch: riscv64\n  board: virt\n")
    for bad in ("../../evil", "/etc/evil"):
        path = _write(root, "riscv64^escape", f"config:\n  base: {bad}\n  board: escape\n")
        _expect_invalid_config(path, "must name a config")


def check_shared_paths_for_non_varying_package(root):
    """The point of the cascade: two boards on one arch must produce IDENTICAL
    workdir and object dir paths for a package that does not vary."""
    from plume.env import get_build_env, package_obj_dir

    base = project_config(root, "riscv64", board="virt")
    other = Config(_write(root, "riscv64^board", "config:\n  base: riscv64\n  board: board\n  sysroot: ./board\n"))

    def paths(config, varies):
        board = config.get_board()
        pkg = Package.parse("sys/kernel", {"varies_by": varies}, arch="riscv64", board=board)
        env = get_build_env(config, pkg)
        assert env["ARCH"] == "riscv64"
        assert env.get("BOARD") == (board if varies else None)
        return env["WORKDIR"], package_obj_dir(config, pkg)

    assert paths(base, []) == paths(other, [])
    for a, b in zip(paths(base, ["board"]), paths(other, ["board"])):
        assert a != b, a


def check_content_hash_staleness(root):
    """Staleness is decided by content, not mtime: a touched-but-identical
    file (branch switch) stays fresh; edits, additions, and deletions are
    each reported as changes."""
    import time
    from plume.stamp import is_stale, update, _tree_hashes

    filesdir = root / "files"
    filesdir.mkdir()
    makefile = filesdir / "Makefile"
    makefile.write_text("all:\n")
    stamp = os.path.join(root, "work", ".plume-stamp")

    patch = filesdir / "patch.diff"
    for change, expected in [
        (lambda: os.utime(makefile, (time.time() + 60,) * 2), None),
        (lambda: makefile.write_text("all:\n\t@true\n"), "source changed: Makefile"),
        (patch.touch, "source added: patch.diff"),
        (patch.unlink, "source removed: patch.diff"),
    ]:
        _tree_hashes.cache_clear()
        update(stamp, "hash", [filesdir])
        assert is_stale(stamp, "hash", [filesdir]) is None
        assert is_stale(stamp, "other", [filesdir]) == "config changed"
        change()
        _tree_hashes.cache_clear()
        assert is_stale(stamp, "hash", [filesdir]) == expected, expected


def check_compose_conflict(root):
    from plume.builder import _commit

    sysroot = root / "sysroot"
    sysroot.mkdir()
    owners = {}
    for name, accepted in (("boot/aa", True), ("boot/bb", False)):
        staging = root / name / "install"
        (staging / "boot").mkdir(parents=True)
        (staging / "boot/shared.bin").touch()
        assert _commit(name, str(staging), str(sysroot), owners) is accepted
        assert (sysroot / "boot/shared.bin").is_file()


def run_checks(*modules):
    """Run each check_* function with an isolated project root."""
    checks = [check for module in modules for name, check in vars(module).items()
              if name.startswith("check_") and callable(check)]
    failed = 0
    for check in checks:
        try:
            with tempfile.TemporaryDirectory() as tmp:
                check(Path(tmp).resolve())
            print(f"  ok    {check.__name__}")
        except Exception as e:
            failed += 1
            print(f"  FAIL  {check.__name__}: {type(e).__name__}: {e}")
    print(f"\n{len(checks) - failed}/{len(checks)} checks passed")
    return 1 if failed else 0


def main():
    from plume import dependency_selfcheck, initrd_selfcheck, native_selfcheck
    return run_checks(sys.modules[__name__], initrd_selfcheck, native_selfcheck, dependency_selfcheck)


if __name__ == "__main__":
    sys.exit(main())
