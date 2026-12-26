#!/usr/bin/env python3
"""Kernel testing harness that drives the Archipelago test mode over QEMU serial."""

from __future__ import annotations

import argparse
import codecs
import io
import json
import os
import queue
import shutil
import subprocess
import sys
import threading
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

# Prefixes recognised on the serial line, mapped to event kind.
_EVENT_PREFIXES = (("@@HARNESS ", "harness"), ("@@TEST ", "test"))

# @@CRASH_<SECTION> {json} -- multi-line crash dump. Sections: BEGIN, REG, FRAME, STACK, LOG, END.
_CRASH_PREFIX = "@@CRASH_"


@dataclass
class Event:
    kind: str  # 'harness', 'test', or 'log'
    payload: Optional[Dict[str, Any]]
    raw: str

    @property
    def ready(self):
        return self.kind == "harness" and (self.payload or {}).get("event") in ("waiting", "ready")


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
    events: List[Event] = field(default_factory=list)
    lines: List[str] = field(default_factory=list)
    crash: Optional[Crash] = None
    duration_ns: Optional[int] = None
    attempts: list[dict] = field(default_factory=list)


def error_messages(events):
    for event in events:
        payload = event.payload or {}
        if payload.get("event") == "error":
            message = payload.get("message") or payload.get("reason")
            if message:
                yield message


@dataclass
class TestDescriptor:
    name: str
    module: Optional[str] = None
    expects_crash: bool = False


class HarnessError(Exception):
    pass


class HarnessProcessExit(HarnessError):
    def __init__(self, message: str, exit_code: Optional[int] = None) -> None:
        super().__init__(message)
        self.exit_code = exit_code


class KernelHarness:
    def __init__(self, args: argparse.Namespace) -> None:
        self.arch = args.arch
        self.qemu = args.qemu or f"qemu-system-{args.arch}"
        self.iso = args.iso
        self.memory = args.memory or (256 if args.arch == "riscv64" else 64)
        self.boot_timeout = args.boot_timeout or (60.0 if args.arch == "riscv64" else 30.0)
        self.extra_args = args.qemu_arg
        self.verbose = args.verbose
        self.firmware = args.firmware

        self.proc: Optional[subprocess.Popen[str]] = None
        self._lines: Optional[queue.Queue[Optional[str]]] = None
        self._ready = False
        self._protocol_enabled = False
        self._exit_code: Optional[int] = None
        self.console_chunks: List[str] = []

    # ------------------------------------------------------------------
    # Process lifecycle
    # ------------------------------------------------------------------
    def start(self) -> None:
        if self.proc and self.proc.poll() is None:
            return
        args = [
            self.qemu,
            "-serial", "stdio", "-display", "none", "-no-reboot",
            "-m", str(self.memory),
        ]
        try:
            args.extend(machine_args(self.arch, self.iso, self.firmware, exit_device=True))
        except ValueError as exc:
            raise HarnessError(str(exc)) from exc
        args.extend(self.extra_args)
        if self.verbose:
            print(f"[harness] launching: {' '.join(args)}")
        self._lines = queue.Queue()
        self.proc = subprocess.Popen(
            args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT, text=True, bufsize=1, universal_newlines=True,
        )
        self._ready = False
        self._protocol_enabled = False
        self._exit_code = None
        self.console_chunks = []
        threading.Thread(target=self._reader_loop, daemon=True).start()
        self.wait_for_prompt(self.boot_timeout)

    def stop(self) -> None:
        if not self.proc:
            return
        if self.proc.poll() is None:
            try:
                self.proc.terminate()
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
        self.proc = None
        self._ready = False
        self._lines = None

    def restart(self) -> None:
        self.stop()
        self.start()

    # ------------------------------------------------------------------
    # Serial handling
    # ------------------------------------------------------------------
    def _reader_loop(self) -> None:
        assert self.proc is not None and self.proc.stdout is not None and self._lines is not None
        lines = self._lines  # capture: stop() may null self._lines during teardown
        proc = self.proc
        console = self.console_chunks
        decoder = io.IncrementalNewlineDecoder(
            codecs.getincrementaldecoder(proc.stdout.encoding)(errors="replace"), translate=True,
        )
        pending = ""
        # Firmware prompts need not end in a newline. Capture pipe chunks as
        # they arrive, while keeping complete lines for the harness protocol.
        while True:
            raw = proc.stdout.buffer.read1(4096)
            chunk = decoder.decode(raw, final=not raw)
            console.append(chunk)
            pending += chunk
            parts = pending.split("\n")
            for line in parts[:-1]:
                lines.put(line)
            pending = parts[-1]
            if not raw:
                if pending:
                    lines.put(pending)
                break
        self._exit_code = proc.poll()
        lines.put(None)

    def _next_line(self, deadline: Optional[float]) -> str:
        assert self._lines is not None
        remaining = None if deadline is None else max(0.0, deadline - time.monotonic())
        if remaining is not None and remaining <= 0.0:
            raise HarnessError("timed out waiting for serial output")
        try:
            item = self._lines.get(timeout=remaining)
        except queue.Empty:
            raise HarnessError("timed out waiting for serial output")
        if item is None:
            raise HarnessProcessExit("kernel process exited unexpectedly", self._exit_code)
        return item.rstrip("\r")

    def _parse_line(self, line: str) -> Event:
        for prefix, kind in _EVENT_PREFIXES:
            if line.startswith(prefix):
                try:
                    return Event(kind=kind, payload=json.loads(line[len(prefix):]), raw=line)
                except json.JSONDecodeError:
                    sys.stderr.write(f"[harness] failed to parse JSON from line: {line}\n")
                    break
        if line.startswith(_CRASH_PREFIX):
            space = line.find(" ", len(_CRASH_PREFIX))
            section = line[len(_CRASH_PREFIX):space if space > 0 else len(line)].lower()
            payload: Dict[str, Any] = {"section": section}
            if space > 0:
                try:
                    payload.update(json.loads(line[space + 1:]))
                except json.JSONDecodeError:
                    sys.stderr.write(f"[harness] failed to parse crash JSON: {line}\n")
            return Event(kind="crash", payload=payload, raw=line)
        return Event(kind="log", payload=None, raw=line)

    def _next_event(self, deadline: Optional[float]) -> Event:
        event = self._parse_line(self._next_line(deadline))
        if self.verbose and event.kind != "log":
            sys.stdout.write(f"[harness] event: {event.raw}\n")
        return event

    # ------------------------------------------------------------------
    # Protocol helpers
    # ------------------------------------------------------------------
    def wait_for_prompt(self, timeout: float) -> None:
        if self._ready:
            return
        deadline = time.monotonic() + timeout
        if not self._protocol_enabled:
            self._enable_protocol(deadline)
        else:
            self._wait_for_ready(deadline)

    def _enable_protocol(self, deadline: float) -> None:
        settle_timeout = 0.5
        seen_output = False
        while True:
            inner_deadline = min(deadline, time.monotonic() + settle_timeout) if seen_output else deadline
            try:
                line = self._next_line(inner_deadline)
                seen_output = True
            except HarnessProcessExit:
                raise
            except HarnessError:
                if seen_output:
                    break
                raise HarnessError("timed out waiting for shell prompt")
            event = self._parse_line(line)
            if event.ready:
                self._ready = True
                self._protocol_enabled = True
                return

        assert self.proc is not None and self.proc.stdin is not None
        # The settle heuristic can fire during a firmware pause (EDK2's 5-second
        # ESC window on riscv64), in which case the firmware eats the command
        # before the kernel shell exists. Resend on a generous interval until
        # the kernel acknowledges or the boot deadline passes; QEMU applies
        # serial backpressure, so an early command queues rather than drops.
        self._protocol_enabled = True
        while True:
            if self.verbose:
                print("[harness] -> harness enable")
            self.proc.stdin.write("harness enable\r")
            self.proc.stdin.flush()
            inner_deadline = min(deadline, time.monotonic() + 5.0)
            try:
                self._wait_for_ready(inner_deadline)
                self._drain_stale_ready()
                return
            except HarnessProcessExit:
                raise
            except HarnessError:
                if time.monotonic() >= deadline:
                    raise HarnessError("timed out waiting for harness ready")

    def _drain_stale_ready(self) -> None:
        # Every resent enable that reached the shell produces its own ready;
        # consume the stragglers until the line goes quiet so a later
        # gather_until_waiting doesn't mistake one for command completion.
        while True:
            try:
                self._next_event(time.monotonic() + 1.0)
            except HarnessError:
                return

    def _wait_for_ready(self, deadline: float) -> None:
        while True:
            event = self._next_event(deadline)
            if event.ready:
                self._ready = True
                return

    def send_command(self, command: str) -> None:
        if not self.proc or self.proc.poll() is not None:
            raise HarnessProcessExit("kernel is not running")
        if not self._ready:
            raise HarnessError("attempted to send command while kernel busy")
        assert self.proc.stdin is not None
        if self.verbose:
            print(f"[harness] -> {command}")
        self.proc.stdin.write(command + "\r")
        self.proc.stdin.flush()
        self._ready = False

    def gather_until_waiting(self, timeout: float) -> tuple[List[Event], List[str]]:
        deadline = time.monotonic() + timeout
        events: List[Event] = []
        raw_lines: List[str] = []
        while True:
            try:
                event = self._next_event(deadline)
            except HarnessProcessExit:
                # Return what we have; caller interprets the exit.
                return events, raw_lines
            raw_lines.append(event.raw)
            if event.kind == "log":
                continue
            if event.ready:
                self._ready = True
                return events, raw_lines
            events.append(event)

    # ------------------------------------------------------------------
    # High-level operations
    # ------------------------------------------------------------------
    def list_tests(self, timeout: float) -> List[TestDescriptor]:
        self.wait_for_prompt(timeout)
        self.send_command("test list")
        events, _ = self.gather_until_waiting(timeout)
        descriptors: List[TestDescriptor] = []

        def _build(payload: Dict[str, Any]) -> TestDescriptor:
            return TestDescriptor(
                name=payload.get("name", ""),
                module=payload.get("module"),
                expects_crash=bool(payload.get("expects_crash")),
            )

        for event in events:
            if event.kind != "harness" or not event.payload:
                continue
            etype = event.payload.get("event")
            if etype == "test":
                descriptors.append(_build(event.payload))
            elif etype == "list":
                tests = event.payload.get("tests", [])
                for item in (tests if isinstance(tests, list) else []):
                    descriptors.append(_build(item) if isinstance(item, dict) else TestDescriptor(name=str(item)))
            elif etype == "error":
                raise HarnessError(event.payload.get("message", "error during LIST"))
        return descriptors

    def run_test(self, name: str, timeout: float) -> TestResult:
        self.send_command(f"test run {name}")
        events, lines = self.gather_until_waiting(timeout)
        outcome, reason = self._interpret_test_events(events)
        if not self._ready:
            exit_outcome, exit_reason = self._summarise_exit(self._exit_code)
            if _OUTCOME_PRIORITY[exit_outcome] > _OUTCOME_PRIORITY[outcome]:
                outcome, reason = exit_outcome, exit_reason
            if outcome in ("pass", "infra") and (message := next(error_messages(events), None)):
                outcome, reason = "fail", message
        return TestResult(name, outcome, reason, events=events, lines=lines,
                          crash=self._aggregate_crash(events), duration_ns=self._extract_duration(events))

    def _summarise_exit(self, exit_code: Optional[int]) -> tuple[str, str]:
        if exit_code is None:
            return "error", "kernel exited without exit code"
        if exit_code < 0:
            return "error", f"kernel terminated by signal {-exit_code}"
        if self.arch == "riscv64":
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
    def _extract_duration(events: list[Event]) -> Optional[int]:
        """Per-test duration in ns from the kernel's test_start/test_end timestamps."""
        start_ts = end_ts = None
        for event in events:
            payload = event.payload or {}
            etype = payload.get("event")
            if etype == "test_start" and isinstance(payload.get("timestamp"), int):
                start_ts = payload["timestamp"]
            elif etype in ("test_end", "test_crash") and isinstance(payload.get("timestamp"), int):
                end_ts = payload["timestamp"]
        if start_ts is not None and end_ts is not None and end_ts >= start_ts:
            return end_ts - start_ts
        return None

    @staticmethod
    def _interpret_test_events(events: list[Event]) -> tuple[str, Optional[str]]:
        outcome, reason = "infra", None
        started = ended = error_seen = crash_seen = False
        error_reason: Optional[str] = None

        for event in events:
            payload = event.payload or {}
            if event.kind not in ("harness", "test"):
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
    def _aggregate_crash(events: list[Event]) -> Optional[Crash]:
        crash: Optional[Crash] = None
        in_crash = False
        for event in events:
            if event.kind != "crash":
                continue
            payload = event.payload or {}
            section = payload.get("section", "")
            if section == "begin":
                crash = Crash(
                    trigger=payload.get("trigger", ""),
                    vec=payload.get("vec"),
                    err=payload.get("err"),
                    test=payload.get("test"),
                    message=payload.get("message"),
                    file=payload.get("file"),
                    line=payload.get("line"),
                    ts=payload.get("ts"),
                    cpu=payload.get("cpu"),
                )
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
        "".join(json.dumps(e.payload) + "\n" for e in result.events if e.payload is not None),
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
    work: "queue.Queue[str]" = queue.Queue()
    for name in tests:
        work.put(name)
    results: Dict[str, TestResult] = {}
    lock = threading.Lock()

    def worker() -> None:
        harness = KernelHarness(args)
        try:
            while True:
                try:
                    name = work.get_nowait()
                except queue.Empty:
                    break
                desc = descriptor_map.get(name)
                result = _run_one_isolated(harness, name, desc, args, artifact_dir)
                with lock:
                    results[name] = result
        finally:
            harness.stop()

    threads = [threading.Thread(target=worker, name=f"qemu-{i}", daemon=True) for i in range(jobs)]
    for i, th in enumerate(threads):
        th.start()
        if i + 1 < len(threads):
            time.sleep(0.15)  # stagger the initial QEMU spawns to avoid a thundering-herd boot
    for th in threads:
        th.join()
    return [results[name] for name in tests]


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
