"""Shared JSON and JUnit result schema for native and QEMU runs."""

from dataclasses import dataclass, field
import json
from pathlib import Path
import xml.etree.ElementTree as ET


@dataclass
class TestResult:
    name: str
    tier: str
    outcome: str = "incomplete"
    duration_ns: int | None = None
    failures: list[str] = field(default_factory=list)
    diagnostics: dict = field(default_factory=dict)

    def to_dict(self):
        return dict(id=self.name, tier=self.tier, outcome=self.outcome, duration_ns=self.duration_ns,
                    failures=self.failures, diagnostics=self.diagnostics)


def write_summary(path, tier, results, **metadata):
    """Emit the same JSON and JUnit result set for either transport."""
    path = Path(path)
    passed = sum(r.outcome == "pass" for r in results)
    failed = len(results) - passed
    summary = dict(tier=tier, total=len(results), passed=passed, failed=failed,
                   **metadata, results=[r.to_dict() for r in results])
    path.write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")

    seconds = sum(r.duration_ns or 0 for r in results) / 1e9
    totals = dict(tests=str(len(results)), failures=str(failed), time=f"{seconds:.6f}")
    root = ET.Element("testsuites", totals)
    suite = ET.SubElement(root, "testsuite", name=tier, **totals)
    for result in results:
        seconds = (result.duration_ns or 0) / 1e9
        case = ET.SubElement(suite, "testcase", name=result.name, classname=tier, time=f"{seconds:.6f}")
        if result.outcome != "pass":
            message = "; ".join(result.failures) or "test failed"
            ET.SubElement(case, "failure", message=message[:200]).text = message
    ET.indent(root)
    ET.ElementTree(root).write(path.with_name("junit.xml"), encoding="UTF-8", xml_declaration=True)
    return passed, failed
