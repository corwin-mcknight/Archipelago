"""Dependency resolution via topological sort."""

from graphlib import TopologicalSorter
from pathlib import Path

from plume.package import Package
from plume.repository import find_up


def _closure(selected, edges):
    reached = {}
    pending = list(selected)
    while pending:
        pkg = pending.pop()
        if pkg not in reached:
            reached[pkg] = pkg
            pending.extend(edges.get(pkg, ()))
    return list(reached.values())


def dependency_graph(packages: list[Package], *, strict=True) -> dict[Package, list[Package]]:
    """Resolve package names once. Validation reports missing edges separately."""
    by_name = {p.full_name: p for p in packages}
    graph = {}
    for pkg in packages:
        if strict:
            for name in pkg.dependencies:
                if name not in by_name:
                    raise ValueError(f"Unknown dependency '{name}' required by {pkg}")
        graph[pkg] = [by_name[n] for n in pkg.dependencies if n in by_name]
    return graph


def reverse_deps(targets: list[Package], all_packages: list[Package]) -> list[Package]:
    reverse = {pkg: [] for pkg in all_packages}
    for pkg, deps in dependency_graph(all_packages, strict=False).items():
        for dep in deps:
            reverse[dep].append(pkg)
    return _closure(targets, reverse)


def expand_with_deps(selected: list[Package], all_packages: list[Package]) -> list[Package]:
    return _closure(selected, dependency_graph(all_packages, strict=False))


def resolve_build_order(packages: list[Package]) -> list[Package]:
    return list(TopologicalSorter(dependency_graph(packages)).static_order())


def create_build_sorter(packages: list[Package]) -> TopologicalSorter:
    sorter = TopologicalSorter(dependency_graph(packages))
    sorter.prepare()
    return sorter


def _lookup_package(name: str, by_name: dict, context: str = "") -> Package:
    """Resolve a package name, raising ValueError if not found."""
    if name in by_name:
        return by_name[name]
    msg = f"Unknown package '{name}'" + (f" in set @{context}" if context else "")
    raise ValueError(msg)


def filter_packages(all_packages: list[Package], requested: list[str]) -> list[Package]:
    """Filter packages by name or @set reference. If requested is empty, return all.

    Packages gated to other architectures are dropped from sets and the
    all-packages default; naming one explicitly is an error.
    """
    if not requested:
        return [p for p in all_packages if p.supported]

    by_name = {p.full_name: p for p in all_packages}
    result = []
    for name in requested:
        if name.startswith("@"):
            result.extend(p for p in load_set(name[1:], by_name) if p.supported)
        else:
            pkg = _lookup_package(name, by_name)
            if not pkg.supported:
                raise ValueError(f"{pkg.full_name} is not available for {pkg.arch} (arches: {', '.join(pkg.arches)})")
            result.append(pkg)

    return list(dict.fromkeys(result))


def load_set(set_name: str, by_name: dict) -> list[Package]:
    path = find_up(Path("repo/sets") / set_name)
    if path is None:
        raise ValueError(f"Set file not found: @{set_name}")
    with open(path, encoding="utf-8") as entries:
        return [_lookup_package(line.strip(), by_name, set_name) for line in entries if line.strip()]
