#!/usr/bin/env python3
"""Kernel testing harness that drives the Archipelago test mode over QEMU serial."""

from __future__ import annotations

import argparse
import codecs
import io
import json
import os
import select
from concurrent.futures import ThreadPoolExecutor
from contextlib import suppress
import shutil
import subprocess
import sys
import time
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence

tools_dir = Path(__file__).resolve().parent
sys.path[:0] = [str(tools_dir), str(tools_dir.parent)]
from plume.qemu import machine_args
import harness_protocol  # noqa: E402 -- shared @@HARNESS result schema (one schema across both tiers)


# Outcome priority for resolving conflicts between exit-code and event outcomes.
_OUTCOME_PRIORITY = {"error": 5, "fail": 4, "timeout": 3, "infra": 2, "skipped": 1, "pass": 0}

@dataclass
class Crash:
    trigger: str = ""
    vec: Optional[int] = None
    err: Optional[int] = None
    test: Optional[str] = None
    message: Optional[str] = None
    file: Optional[str] = None
    line: Optional[int] = None
    ts: Optional[int] = None
    cpu: Optional[int] = None
    registers: Dict[str, str] = field(default_factory=dict)
    frames: List[Dict[str, Any]] = field(default_factory=list)
    stack: Optional[Dict[str, Any]] = None
    log: List[Dict[str, Any]] = field(default_factory=list)


@dataclass
class TestResult:
    name: str
    outcome: str
    reason: Optional[str] = None
    module: Optional[str] = None
    expects_crash: bool = False
    events: List[dict] = field(default_factory=list)
    lines: List[str] = field(default_factory=list)
    crash: Optional[Crash] = None
    duration_ns: Optional[int] = None
    attempts: list[dict] = field(default_factory=list)


def error_messages(events):
    for payload in events:
        if payload.get("event") == "error":
            message = payload.get("message") or payload.get("reason")
            if message:
                yield message


@dataclass
class TestDescriptor:
    name: str
    module: Optional[str] = None
    expects_crash: bool = False


def parse_event(line):
    tag, _, body = line.partition(" ")
    crash = tag.startswith("@@CRASH_")
    if not crash and tag not in ("@@HARNESS", "@@TEST"):
        return None
    try:
        payload = json.loads(body) if body else {}
    except json.JSONDecodeError:
        print(f"[harness] failed to parse JSON from line: {line}", file=sys.stderr)
        return None
    if not isinstance(payload, dict):
        return None
    if crash:
        payload["section"] = tag.removeprefix("@@CRASH_").lower()
    return payload


def ready(line, event):
    return line.startswith("@@HARNESS ") and event and event.get("event") in ("waiting", "ready")


class HarnessError(Exception):
    pass


class KernelHarness:
    """One boot, one command. Read serial data in the worker that owns the VM."""

    def __init__(self, args):
        self.args = args
        self.boot_timeout = args.boot_timeout or (60 if args.arch == "riscv64" else 30)
        self.proc = None
        self.console_chunks = []

    def start(self):
        args = self.args
        memory = args.memory or (256 if args.arch == "riscv64" else 64)
        try:
            machine = machine_args(args.arch, args.iso, args.firmware, exit_device=True)
        except ValueError as exc:
            raise HarnessError(str(exc)) from exc
        cmd = [args.qemu or f"qemu-system-{args.arch}", "-serial", "stdio", "-display", "none",
               "-no-reboot", "-m", str(memory), *machine, *args.qemu_arg]
        if args.verbose:
            print(f"[harness] launching: {' '.join(cmd)}")
        self.console_chunks.clear()
        self.proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        self.decoder = io.IncrementalNewlineDecoder(codecs.getincrementaldecoder("utf-8")("replace"), True)
        self.pending = ""
        self.eof = False
        self._handshake(time.monotonic() + self.boot_timeout)

    def stop(self):
        if self.proc:
            with self.proc as proc:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
            self.proc = None

    def restart(self):
        self.stop()
        self.start()

    def _line(self, deadline):
        # Keep partial firmware prompts for diagnostics, even across split CRLF or UTF-8.
        while "\n" not in self.pending and not self.eof:
            remaining = deadline - time.monotonic()
            pipe = self.proc.stdout
            if remaining <= 0 or not select.select([pipe], [], [], remaining)[0]:
                raise TimeoutError("timed out waiting for serial output")
            data = os.read(pipe.fileno(), 16384)
            self.eof = not data
            text = self.decoder.decode(data, final=self.eof)
            self.console_chunks.append(text)
            self.pending += text
        if not self.pending:
            raise EOFError("kernel process exited unexpectedly")
        line, _, self.pending = self.pending.partition("\n")
        return line

    def _send(self, command):
        if self.args.verbose:
            print(f"[harness] -> {command}")
        try:
            self.proc.stdin.write((command + "\r").encode())
            self.proc.stdin.flush()
        except BrokenPipeError as exc:
            raise HarnessError("kernel is not running") from exc

    def _handshake(self, deadline):
        # EDK2 can consume an early enable. Resend until acknowledged within the boot budget.
        until = deadline
        sent = 0
        try:
            while True:
                try:
                    line = self._line(until)
                    event = parse_event(line)
                except TimeoutError:
                    if time.monotonic() >= deadline:
                        raise HarnessError("timed out waiting for harness ready")
                    self._send("harness enable")
                    sent += 1
                    until = min(deadline, time.monotonic() + 5)
                    continue
                if ready(line, event):
                    # Only retransmissions can leave duplicate acknowledgments.
                    if sent > 1:
                        with suppress(TimeoutError):
                            while True:
                                self._line(min(deadline, time.monotonic() + 1))
                    return
                if not sent:
                    until = min(deadline, time.monotonic() + 0.5)
        except EOFError as exc:
            raise HarnessError(str(exc)) from exc

    def _command(self, command, timeout, lines):
        self._send(command)
        deadline = time.monotonic() + timeout
        events = []
        while True:
            try:
                line = self._line(deadline)
            except TimeoutError as exc:
                raise HarnessError(str(exc)) from exc
            except EOFError:
                return events, False
            lines.append(line)
            event = parse_event(line)
            if event is None:
                continue
            if self.args.verbose:
                print(f"[harness] event: {line}")
            if ready(line, event):
                return events, True
            events.append(event)

    def list_tests(self, timeout):
        events, complete = self._command("test list", timeout, [])
        if not complete:
            raise HarnessError("kernel exited during test discovery")
        tests = []
        for event in events:
            kind = event.get("event")
            if kind == "error":
                raise HarnessError(event.get("message", "error during LIST"))
            if kind not in ("test", "list"):
                continue
            items = [event] if kind == "test" else event.get("tests", [])
            if not isinstance(items, list):
                raise HarnessError("invalid test list")
            for item in items:
                if isinstance(item, dict):
                    tests.append(TestDescriptor(item.get("name", ""), item.get("module"), bool(item.get("expects_crash"))))
                else:
                    tests.append(TestDescriptor(str(item)))
        return tests

    def run_test(self, name, timeout):
        lines = []
        events, complete = self._command(f"test run {name}", timeout, lines)
        outcome, reason = self._interpret_test_events(events)
        result = TestResult(name, outcome, reason, events=events, lines=lines,
                            crash=self._aggregate_crash(events), duration_ns=self._extract_duration(events))
        if not complete:
            outcome, reason = self._summarise_exit(self.proc.poll())
            if _OUTCOME_PRIORITY[outcome] > _OUTCOME_PRIORITY[result.outcome]:
                result.outcome, result.reason = outcome, reason
        return result

    def _summarise_exit(self, exit_code: Optional[int]) -> tuple[str, str]:
        if exit_code is None:
            return "error", "kernel exited without exit code"
        if exit_code < 0:
            return "error", f"kernel terminated by signal {-exit_code}"
        if self.args.arch == "riscv64":
            # sifive_test finisher: PASS exits 0, FAIL exits with the guest's
            # code verbatim. A QEMU-internal failure also exits 1, which is
            # indistinguishable from guest code 1 -- acceptable, both are fatal.
            if exit_code == 0:
                return "pass", "guest exited cleanly"
            return "error", f"guest requested abort via sifive_test finisher (code {exit_code})"
        if exit_code & 1:
            return "error", f"guest requested abort via isa-debug-exit (code {exit_code >> 1})"
        if exit_code == 0:
            return "pass", "guest exited cleanly"
        return "infra", f"unexpected kernel exit status {exit_code}"

    @staticmethod
    def _extract_duration(events: list[dict]) -> Optional[int]:
        """Per-test duration in ns from the kernel's test_start/test_end timestamps."""
        start_ts = end_ts = None
        for payload in events:
            etype = payload.get("event")
            if etype == "test_start" and isinstance(payload.get("timestamp"), int):
                start_ts = payload["timestamp"]
            elif etype in ("test_end", "test_crash") and isinstance(payload.get("timestamp"), int):
                end_ts = payload["timestamp"]
        if start_ts is not None and end_ts is not None and end_ts >= start_ts:
            return end_ts - start_ts
        return None

    @staticmethod
    def _interpret_test_events(events: list[dict]) -> tuple[str, Optional[str]]:
        outcome, reason = "infra", None
        started = ended = error_seen = crash_seen = False
        error_reason: Optional[str] = None

        for payload in events:
            if "section" in payload:
                continue
            etype = payload.get("event")
            if etype == "test_start":
                started = True
            elif etype == "test_end":
                ended = True
                outcome = payload.get("status", "pass")
                reason = payload.get("reason")
            elif etype == "test_crash":
                crash_seen = True
                ended = True
                outcome = "fail"
                trig = payload.get("trigger", "crash")
                reason = f"crash: {trig}"
            elif etype == "error":
                error_seen = True
                error_reason = payload.get("message") or payload.get("reason")
                if status := payload.get("status"):
                    outcome = status
                reason = error_reason or reason

        if not started and outcome == "infra":
            reason = "test did not start"
        if not ended and outcome in ("pass", "infra"):
            outcome = "timeout"
            reason = reason or "did not observe test_end"
        if error_seen and not crash_seen:
            if outcome in ("pass", "skipped"):
                outcome = "fail"
                reason = reason or error_reason or "error event emitted"
            elif outcome == "infra":
                outcome = "error"
                reason = reason or error_reason or "error event emitted"
        if outcome not in ("pass", "fail", "error", "skipped", "timeout"):
            outcome = "infra"
        return outcome, reason

    @staticmethod
    def _aggregate_crash(events: list[dict]) -> Optional[Crash]:
        crash: Optional[Crash] = None
        in_crash = False
        for payload in events:
            if "section" not in payload:
                continue
            section = payload.get("section", "")
            if section == "begin":
                keys = ("trigger", "vec", "err", "test", "message", "file", "line", "ts", "cpu")
                crash = Crash(**{k: payload[k] for k in keys if k in payload})
                in_crash = True
            elif not in_crash or crash is None:
                continue
            elif section == "reg":
                crash.registers = {k: v for k, v in payload.items() if k != "section"}
            elif section == "frame":
                crash.frames.append({"i": payload.get("i"), "addr": payload.get("addr")})
            elif section == "stack":
                crash.stack = {k: v for k, v in payload.items() if k != "section"}
            elif section == "log":
                crash.log.append({k: v for k, v in payload.items() if k != "section"})
            elif section == "end":
                in_crash = False
        return crash


# ----------------------------------------------------------------------
# Symbolication
# ----------------------------------------------------------------------
def _addr2line(kernel_elf: Optional[Path], addrs: List[str]) -> Dict[str, str]:
    """Resolve hex addresses to 'function at file:line' via llvm-addr2line.

    Returns a mapping addr -> resolved string. Missing/failed addresses map to "??".
    kernel_elf may be None (no build found, or several ambiguous board builds);
    symbolication is skipped and every address stays "??".
    """
    result: Dict[str, str] = {a: "??" for a in addrs if a}
    addrs = [a for a in addrs if a]
    if not addrs or kernel_elf is None or not kernel_elf.exists():
        return result
    binary = shutil.which("llvm-addr2line") or shutil.which("addr2line")
    if not binary:
        return result
    try:
        proc = subprocess.run(
            [binary, "-e", str(kernel_elf), "-f", "-p", "-C", *addrs],
            capture_output=True, text=True, check=False, timeout=30,
        )
    except (OSError, subprocess.TimeoutExpired) as exc:
        sys.stderr.write(f"[harness] addr2line failed: {exc}\n")
        return result
    lines = [ln for ln in proc.stdout.splitlines() if ln]
    for addr, line in zip(addrs, lines):
        result[addr] = line.strip()
    return result


def _pc_key(crash: Crash) -> str:
    # x86_64 emits rip, riscv64 emits pc.
    return "rip" if "rip" in crash.registers else "pc"


def symbolicate_crash(crash: Crash, kernel_elf: Optional[Path]) -> None:
    addrs: List[str] = []
    pc_key = _pc_key(crash)
    pc = crash.registers.get(pc_key)
    if pc:
        addrs.append(pc)
    for frame in crash.frames:
        addr = frame.get("addr")
        if addr:
            addrs.append(addr)
    resolved = _addr2line(kernel_elf, addrs)
    if pc and pc in resolved:
        crash.registers[pc_key + "_symbol"] = resolved[pc]
    for frame in crash.frames:
        addr = frame.get("addr")
        if addr and addr in resolved:
            frame["symbol"] = resolved[addr]


# ----------------------------------------------------------------------
# Artifact helpers
# ----------------------------------------------------------------------
def write_artifacts(base_dir: Optional[Path], result: TestResult) -> None:
    if base_dir is None:
        return
    artifact_root = base_dir
    if result.module:
        for part in result.module.split("/"):
            if part not in ("", ".", ".."):
                artifact_root = artifact_root / part
    case_dir = artifact_root / result.name
    case_dir.mkdir(parents=True, exist_ok=True)

    (case_dir / "console.log").write_text("\n".join(result.lines) + "\n" if result.lines else "", encoding="utf-8")
    (case_dir / "events.jsonl").write_text(
        "".join(json.dumps(e) + "\n" for e in result.events),
        encoding="utf-8",
    )
    meta = {
        "test": result.name, "outcome": result.outcome, "module": result.module,
        "attempts": result.attempts,
        "crash": _crash_summary(result.crash) if result.crash else None,
    }
    (case_dir / "harness.json").write_text(json.dumps(meta, indent=2) + "\n", encoding="utf-8")
    if result.crash is not None:
        _write_crash_artifacts(case_dir, result.crash)


def _crash_summary(crash: Crash) -> Dict[str, Any]:
    return {
        "trigger": crash.trigger, "vec": crash.vec, "err": crash.err, "test": crash.test,
        "message": crash.message, "file": crash.file, "line": crash.line,
        "pc": crash.registers.get(_pc_key(crash)), "pc_symbol": crash.registers.get(_pc_key(crash) + "_symbol"),
        "frame_count": len(crash.frames), "log_count": len(crash.log),
    }


def _write_crash_artifacts(case_dir: Path, crash: Crash) -> None:
    payload = vars(crash)
    (case_dir / "crash.json").write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")

    text_lines = ["*** KERNEL CRASH ***"]
    text_lines.append(f"Trigger: {crash.trigger}" + (f" (vec={crash.vec}, err={crash.err})" if crash.vec is not None else ""))
    if crash.message:
        text_lines.append(f"Message: {crash.message}")
    if crash.file:
        text_lines.append(f"At:      {crash.file}:{crash.line}")
    if crash.test:
        text_lines.append(f"Test:    {crash.test}")
    text_lines.append("")
    if crash.registers:
        text_lines.append("Registers:")
        pc_key = _pc_key(crash)
        if pc_sym := crash.registers.get(pc_key + "_symbol"):
            text_lines.append(f"  {pc_key} = {crash.registers.get(pc_key)}  ({pc_sym})")
        else:
            text_lines.append(f"  {pc_key} = {crash.registers.get(pc_key)}")
        # Whatever the kernel emitted, in its own order -- no per-arch list here.
        rest = [n for n in crash.registers if n not in (pc_key, pc_key + "_symbol")]
        for i in range(0, len(rest), 4):
            text_lines.append("  " + "  ".join(f"{n}={crash.registers[n]}" for n in rest[i:i + 4]))
        text_lines.append("")
    if crash.frames:
        text_lines.append(f"Backtrace ({len(crash.frames)} frames):")
        for frame in crash.frames:
            sym = frame.get("symbol", "??")
            text_lines.append(f"  [{frame.get('i')}] {frame.get('addr')}  {sym}")
        text_lines.append("")
    if crash.stack:
        text_lines.append(f"Stack ({crash.stack.get('len')} bytes from {crash.stack.get('rsp')}):")
        text_lines.append(f"  {crash.stack.get('hex', '')}")
        text_lines.append("")
    if crash.log:
        text_lines.append(f"Recent log ({len(crash.log)} entries):")
        for entry in crash.log:
            ns = entry.get("ns", 0)
            sec = ns // 1_000_000_000
            ms  = (ns // 1_000_000) % 1000
            text_lines.append(f"  [{sec:03d}.{ms:03d} {entry.get('lvl', '?')}] {entry.get('text', '')}")
    (case_dir / "crash.txt").write_text("\n".join(text_lines) + "\n", encoding="utf-8")


# ----------------------------------------------------------------------
# Shared-schema bridge -- one result schema across the host and QEMU tiers
# ----------------------------------------------------------------------
def _to_protocol_result(result: TestResult) -> harness_protocol.TestResult:
    """Project the rich QEMU TestResult onto the shared {id, tier, outcome, duration_ns, failures,
    diagnostics} schema, so both tiers report through the same structure."""
    pr = harness_protocol.TestResult(result.name, "qemu")
    pr.outcome = "pass" if result.outcome in ("pass", "skipped") else "fail"
    pr.duration_ns = result.duration_ns
    pr.failures = list(error_messages(result.events))
    if not pr.failures and pr.outcome == "fail" and result.reason:
        pr.failures.append(result.reason)
    # The QEMU tier carries a richer outcome and crash data than the common schema; keep them as diagnostics.
    pr.diagnostics = {
        "detailed_outcome": result.outcome,
        "module": result.module,
        "attempts": len(result.attempts),
        "expects_crash": result.expects_crash,
    }
    if result.crash is not None:
        pr.diagnostics["crash"] = _crash_summary(result.crash)
    return pr


# ----------------------------------------------------------------------
# Sharded, reboot-per-test execution (brute isolation)
# ----------------------------------------------------------------------
def _run_one_isolated(
    harness: KernelHarness, name: str, desc: Optional[TestDescriptor],
    args: argparse.Namespace, artifact_dir: Optional[Path],
) -> TestResult:
    """Retry infrastructure failures with a fresh boot. Only retain the final console and crash."""
    desc = desc or TestDescriptor(name)
    attempts = []
    for attempt in range(1, max(0, args.retries) + 2):
        try:
            harness.restart()
        except HarnessError as exc:
            result = TestResult(name, "infra", f"boot failed: {exc}")
            time.sleep(0.5)
        else:
            try:
                result = harness.run_test(name, timeout=args.test_timeout)
            except HarnessError as exc:
                result = TestResult(name, "infra", str(exc))
            if desc.expects_crash:
                if result.crash is not None:
                    result.outcome, result.reason = "pass", f"expected crash captured ({result.crash.trigger})"
                elif result.outcome == "pass":
                    result.outcome, result.reason = "fail", "expected crash, but test completed normally"
        attempts.append(dict(attempt=attempt, outcome=result.outcome, reason=result.reason))
        if result.outcome not in ("infra", "timeout"):
            break
    result.module = desc.module
    result.expects_crash = desc.expects_crash
    result.attempts = attempts
    if result.crash is not None:
        symbolicate_crash(result.crash, args.kernel_elf)
    write_artifacts(artifact_dir, result)
    return result


def run_sharded(
    tests: List[str], descriptor_map: Dict[str, TestDescriptor],
    args: argparse.Namespace, artifact_dir: Optional[Path], jobs: int,
) -> List[TestResult]:
    """Each test runs in its own freshly booted kernel; `jobs` workers run independent QEMU
    processes in parallel. A boot or serial hiccup is isolated to one test, not a cascade."""
    def worker(index_name):
        index, name = index_name
        if index < jobs:
            time.sleep(0.15 * index)  # stagger the first wave of boots
        harness = KernelHarness(args)
        try:
            return _run_one_isolated(harness, name, descriptor_map.get(name), args, artifact_dir)
        finally:
            harness.stop()

    with ThreadPoolExecutor(max_workers=jobs) as pool:
        return list(pool.map(worker, enumerate(tests)))


# ----------------------------------------------------------------------
# CLI
# ----------------------------------------------------------------------
def parse_args(argv: Sequence[str]) -> argparse.Namespace:
    p = argparse.ArgumentParser(description="Run Archipelago kernel tests under QEMU")
    p.add_argument("tests", nargs="*", help="Specific tests to run (defaults to all)")
    p.add_argument("--iso", default=None, type=Path, help="Path to the Archipelago ISO (default: build/<arch>/image.iso)")
    p.add_argument("--qemu", default=None, help="QEMU binary to use (default: qemu-system-<arch>)")
    p.add_argument("--arch", default="x86_64", choices=["x86_64", "riscv64"],
                   help="Guest architecture (selects machine model and exit-device handling)")
    p.add_argument("--firmware", type=Path, default=None,
                   help="UEFI firmware code image (required for riscv64; loaded as pflash)")
    p.add_argument("--memory", type=int, default=None,
                   help="Guest memory size in MiB (default: 64, or 256 on riscv64 where EDK2 needs the headroom)")
    p.add_argument("--boot-timeout", type=float, default=None,
                   help="Timeout for kernel boot (default: 30, or 60 on riscv64 to cover the EDK2 phase)")
    p.add_argument("--command-timeout", type=float, default=5.0, help="Timeout for list commands")
    p.add_argument("--test-timeout", type=float, default=5.0, help="Timeout for a test to finish")
    p.add_argument("--retries", type=int, default=3, help="Retries for infrastructure failures")
    p.add_argument("--jobs", "-j", type=int, default=0, help="Parallel QEMU workers (0 = auto: min(cpus, 8))")
    p.add_argument("--list", action="store_true", help="List tests and exit")
    p.add_argument("--artifacts", type=Path, default=None,
                   help="Artifact directory (default: build/<arch>/test-artifacts)")
    p.add_argument("--qemu-arg", action="append", default=[], help="Extra QEMU argument (repeatable)")
    p.add_argument("--no-artifacts", action="store_true", help="Disable artifact generation")
    p.add_argument("--kernel-elf", type=Path, default=None,
                   help="Unstripped kernel ELF for crash symbolication (default: build/<arch>/obj/sys/kernel/kernel.elf)")
    p.add_argument("--verbose", action="store_true", help="Verbose harness logging")
    args = p.parse_args(argv)
    # Build output lives in a per-arch tree; derive the defaults once --arch is known.
    if args.iso is None:
        args.iso = Path(f"build/{args.arch}/image.iso")
    if args.kernel_elf is None:
        # The kernel's object tree carries a board suffix (obj/sys/kernel^virt),
        # so match any board when the caller did not name one. plume test always
        # passes --kernel-elf explicitly; this is the manual-invocation fallback.
        # Guessing between boards would symbolicate crashes against the wrong
        # binary, which is worse than not symbolicating at all -- so ambiguity
        # leaves it unset rather than picking one.
        found = sorted(Path(".").glob(f"build/{args.arch}/obj/sys/kernel^*/kernel.elf"))
        found += sorted(Path(".").glob(f"build/{args.arch}/obj/sys/kernel/kernel.elf"))
        if len(found) == 1:
            args.kernel_elf = found[0]
        elif len(found) > 1:
            boards = ", ".join(p.parent.name for p in found)
            print(f"harness: several kernel builds ({boards}); pass --kernel-elf to choose", file=sys.stderr)
    if args.artifacts is None:
        args.artifacts = Path(f"build/{args.arch}/test-artifacts")
    return args


def _discover(args: argparse.Namespace) -> List[TestDescriptor]:
    """Boot once to enumerate the registered tests, then shut that kernel down."""
    harness = KernelHarness(args)
    try:
        harness.start()
        return harness.list_tests(args.command_timeout)
    except HarnessError:
        if not args.no_artifacts:
            discovery = args.artifacts / "discovery"
            discovery.mkdir(parents=True, exist_ok=True)
            (discovery / "console.log").write_text("".join(harness.console_chunks), encoding="utf-8")
        raise
    finally:
        harness.stop()


def main(argv: Sequence[str]) -> int:
    args = parse_args(argv)

    if not args.iso.exists():
        print(f"[harness] error: ISO image not found: {args.iso}", file=sys.stderr)
        return 1

    artifact_dir: Optional[Path] = None if args.no_artifacts else args.artifacts
    if artifact_dir:
        if artifact_dir.exists():
            for item in artifact_dir.iterdir():
                shutil.rmtree(item) if item.is_dir() else item.unlink()
        artifact_dir.mkdir(parents=True, exist_ok=True)

    try:
        descriptors = _discover(args)
    except HarnessError as exc:
        print(f"[harness] error during discovery: {exc}", file=sys.stderr)
        return 1
    descriptor_map = {d.name: d for d in descriptors}

    if args.list and not args.tests:
        for d in descriptors:
            module = f" [{d.module}]" if d.module else ""
            print(f"{d.name}{module}")
        return 0

    if args.tests:
        tests_to_run = list(dict.fromkeys(args.tests))
        for name in tests_to_run:
            if name not in descriptor_map:
                print(f"[harness] warning: test '{name}' not discovered via LIST", file=sys.stderr)
    else:
        tests_to_run = [d.name for d in descriptors]
        if not tests_to_run:
            print("[harness] no tests discovered", file=sys.stderr)
            return 1

    jobs = args.jobs if args.jobs > 0 else min(os.cpu_count() or 1, 8)
    jobs = max(1, min(jobs, len(tests_to_run)))
    print(f"[harness] {len(tests_to_run)} test(s), reboot-per-test isolation, {jobs} parallel worker(s)\n")

    try:
        results = run_sharded(tests_to_run, descriptor_map, args, artifact_dir, jobs)
    except KeyboardInterrupt:
        print("[harness] interrupted", file=sys.stderr)
        return 130

    reports = [_to_protocol_result(r) for r in results]
    if artifact_dir:
        harness_protocol.write_summary(artifact_dir / "summary.json", "qemu", reports)
    failed = 0
    for r in reports:
        if r.outcome == "pass":
            continue
        failed += 1
        print(f"{r.diagnostics['detailed_outcome'].upper()}: {r.name} (attempts: {r.diagnostics['attempts']})")
        for message in r.failures:
            print(f"    - {message}")
    if not failed:
        print("No test failures.")
    print(f"Summary: {len(results) - failed} passed, {failed} failed")
    return int(bool(failed))


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
