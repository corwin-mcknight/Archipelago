"""Repository file discovery and package loading."""

from pathlib import Path
import yaml

from plume.package import Package


def find_up(relpath):
    """Find an existing file or directory in the current directory or an ancestor."""
    cwd = Path.cwd()
    for root in (cwd, *cwd.parents):
        candidate = root / relpath
        if candidate.exists():
            return str(candidate)
    return None


def load_packages(packages_yml_path: str, arch: str = "", board: str = "", *, warnings=None) -> list[Package]:
    with open(packages_yml_path, encoding="utf-8") as f:
        data = yaml.safe_load(f)
    if warnings is not None:
        from plume.validate import validate_package_yaml
        warnings.extend(validate_package_yaml(data or {}))
    return [Package.parse(name, entry or {}, arch, board) for name, entry in data.items()]
