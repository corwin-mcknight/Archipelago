"""Build stamps: one content hash decides staleness.

After a successful build, plume records the config's build hash and a
per-file content hash of every input tree -- the package's own files under
repo/packages/ for every package, plus the live source tree and shared recipes for live-source
packages, plus the installed content of its declared dependencies. A package
is stale when that record differs from the present: a build-affecting config
change, changed source content, or changed dependency outputs. Mtimes are
never consulted, so branch switches that restore identical content do not
rebuild, and deleting a source file is a change like any other. Make handles file-level
incrementality via .d deps.
"""

import functools
import hashlib
import json
import os
import stat


STAMP_NAME = ".plume-stamp"
DependencyIdentities = dict[str, dict[str, str] | None]


def file_digest(path):
    digest = hashlib.sha256()
    with open(path, "rb") as stream:
        for chunk in iter(lambda: stream.read(65536), b""):
            digest.update(chunk)
    return digest.hexdigest()


def output_identity(path: str) -> dict[str, str] | None:
    """Hash installed content without caching outputs that can change during this build."""
    if not os.path.isdir(path):
        return None
    entries = {}
    for root, dirs, files in os.walk(path):
        for name in sorted(dirs + files):
            member = os.path.join(root, name)
            rel = os.path.relpath(member, path)
            if rel == STAMP_NAME:
                continue
            mode = os.lstat(member).st_mode
            if stat.S_ISLNK(mode):
                content = os.readlink(member)
            elif stat.S_ISREG(mode):
                content = file_digest(member)
            elif stat.S_ISDIR(mode):
                content = "directory"
            else:
                raise ValueError(f"unsupported dependency output: {member}")
            entry = (stat.S_IFMT(mode), stat.S_IMODE(mode), content)
            entries[rel] = hashlib.sha256(json.dumps(entry).encode()).hexdigest()[:16]
    return entries or None


def read_stamp(path):
    try:
        with open(path, encoding="utf-8") as stream:
            data = json.load(stream)
        return data if isinstance(data, dict) else None
    except (OSError, ValueError):
        return None


@functools.cache
def _tree_hashes(source_path: str) -> dict[str, str]:
    """Content hash of every file under *source_path*, keyed by relative path.

    Cached for the life of the invocation: staleness is checked several times
    per package per command, and several packages share the kernel tree. A
    file edited after the first walk is seen by the next invocation.
    """
    hashes = {}
    for root, _dirs, files in os.walk(source_path):
        for name in files:
            path = os.path.join(root, name)
            try:
                hashes[os.path.relpath(path, source_path)] = file_digest(path)[:16]
            except OSError:
                continue  # vanished between walk and read (editor temp files)
    return hashes


def _current_files(source_paths) -> dict[str, str]:
    """Merged input hashes across all trees, keyed by absolute path."""
    return {os.path.join(root, rel): digest
            for root in source_paths for rel, digest in _tree_hashes(root).items()}


def is_stale(stamp_path: str, build_hash: str, source_paths: list[str] = (),
             dependencies: DependencyIdentities | None = None) -> str | None:
    """Return why the package recorded at *stamp_path* needs a rebuild, or None if fresh."""
    if not os.path.exists(stamp_path):
        return "never built"

    recorded = read_stamp(stamp_path)
    if recorded is None:
        return "stamp unreadable"

    if recorded.get("config") != build_hash:
        return "config changed"

    old = recorded.get("files", {})
    new = _current_files(source_paths)
    for path in old.keys() | new.keys():
        if old.get(path) == new.get(path):
            continue
        rel = min((os.path.relpath(path, sp) for sp in source_paths), key=len) if source_paths else path
        if path not in new:
            return f"source removed: {rel}"
        if path not in old:
            return f"source added: {rel}"
        return f"source changed: {rel}"

    current = dependencies or {}
    previous = recorded.get("dependencies", {})
    if not isinstance(previous, dict):
        return "stamp unreadable"
    for name in sorted(previous.keys() | current.keys()):
        if name in current and current[name] is None:
            return f"dependency unavailable: {name}"
        if previous.get(name) != current.get(name):
            return f"dependency changed: {name}"
    return None


def update(stamp_path: str, build_hash: str, source_paths: list[str] = (),
           dependencies: DependencyIdentities | None = None):
    """Record a successful build, creating parent directories if needed.

    Input hashes come from the pre-build walk (the invocation cache), so a
    file edited mid-build reads as changed on the next run -- conservative,
    never stale-fresh.
    """
    os.makedirs(os.path.dirname(stamp_path), exist_ok=True)
    with open(stamp_path, "w", encoding="utf-8") as f:
        json.dump({"config": build_hash, "files": _current_files(source_paths),
                   "dependencies": dependencies or {}}, f)
        f.write("\n")
