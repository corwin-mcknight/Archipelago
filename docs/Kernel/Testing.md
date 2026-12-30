# Testing

Archipelago has a kernel testing framework that runs tests inside QEMU and communicates results over the serial port.
A Python harness on the host drives the VM and collects results.

## Running Tests
```bash
make test                     # Build ISO and run all tests
make test TEST=<name>         # Run a single test
make test-verbose             # Verbose harness output
make test-verbose TEST=<name> # Verbose, single test
```

List available tests:

```bash
python3 tools/test-harness.py --list
```

Artifacts land in `build/<arch>/test-artifacts/<module>/<test-name>/`:

| File           | Contents                                             |
| -------------- | ---------------------------------------------------- |
| `console.log`  | Serial console output                                |
| `events.jsonl` | Structured harness events (one JSON object per line) |
| `harness.json` | Outcome and ordered attempt history                  |

Crash reports include raw frame addresses over serial. The host harness uses `llvm-addr2line` or `addr2line` with the matching unstripped `kernel.elf` to add names and source locations to `crash.json` and `crash.txt`. Keep the ELF from the same build when diagnosing hardware crashes offline.

## Writing Tests
Tests live in `src/sys/kernel/tests/` (unit tests) or alongside the code they test (integration tests).

### Test Macros
From `kernel/testing/testing.h`:

```cpp
KTEST(name, module)                                // Standard test
```

Every QEMU-tier test runs in its own freshly booted kernel, so no macro-level isolation markers exist.

Most test files cover a single module, so the preferred style declares the module (and optional shared init) once and defines each test with `KTEST_CASE`:

```cpp
KTEST_MODULE_WITH_INIT("obj/object", obj_object_init);  // or KTEST_MODULE("obj/object");

static void obj_object_init() { register_all_test_types(); }

KTEST_CASE(obj_object_signal_set_and_clear) { ... }
KTEST_CASE_CRASH(...) { ... }  // expected to crash the kernel (crash = pass)
```

Prefer fewer tests with more assertions: one test per behavior story over one fixture, using the phase-reporting `EXPECT` forms below. Keep a test separate when it pins a specific past bug, needs a virgin VM, or crashes the kernel.

### Assertions
**REQUIRE** -- abort the test on failure:

```cpp
KTEST_REQUIRE(condition)
KTEST_REQUIRE_EQUAL(a, b)
```

**EXPECT** -- log failure but continue:

```cpp
KTEST_EXPECT(condition)
KTEST_EXPECT_EQUAL(a, b)
```

Use `REQUIRE` for preconditions that make the rest of the test meaningless.
Use `EXPECT` when you want to check multiple things and see all failures.

### Concurrency helpers
Freestanding tests that exercise the scheduler have two helpers. `KTEST_YIELD_UNTIL(cond)` yields until the condition holds (bounded, then `REQUIRE`s it), replacing hand-rolled spin loops. `kernel::testing::spawn_fn` (from `<kernel/testing/spawn.h>`) spawns a kernel thread running a capturing lambda held by reference on the caller's frame, so tests need no context struct or `void*` trampoline -- the test must wait for the thread before the lambda goes out of scope:

```cpp
volatile int phase = 0;
auto body          = [&] { phase = 1; };
KTEST_UNWRAP(t, kernel::testing::spawn_fn("worker", body));
KTEST_YIELD_UNTIL(phase == 1);
```

### Example
```cpp
#include <kernel/testing/testing.h>
KTEST(my_feature_test, my_module) {
    int x = compute_something();
    KTEST_REQUIRE(x > 0);
    KTEST_REQUIRE_EQUAL(x, 42);
}
```

### Registration
The macros place test descriptors in the `.ktests` linker section.
The shell's `test` command discovers them at boot by walking the section between `__start__ktests` and `__stop__ktests`.

### Hosted contract checks

For a `constexpr` contract with fixed inputs, use `static_assert` in a hosted test translation unit.
For example, `ktl_ranges_test.cpp` uses small `constexpr` functions to check iteration and write-through.
These checks fail the host build and have no runtime test name. LLVM runtime coverage does not count
constant evaluation. Keep runtime cases for behavior that depends on allocation, object lifetimes,
hardware, or sanitizer instrumentation.

`make host-test` runs the KTL runtime tests, including self-move assignment and the refcount overflow crash case.
Run `tools/dev python3 tools/host-portability-check.py` to verify the exact overflow panic message and check the
compile-fail fixture under `src/sys/kernel/tests/compile_fail/`. Clang verifies that lvalue bindings compile and
that `maybe<T&>` rvalue bindings diagnose the deleted constructor. Both hosted CI platforms run these checks.

The same script calls the PMM's `free()` with synthetic frame descriptors and checks the panic message for each rejected release. The fixture leaves the direct map uninitialized so an attempt to access the frame produces a distinct failure.

### Hosted concurrency

`make host-tsan` runs real pthreads under ThreadSanitizer. The grant harness races installation and ordinary inheritance against revocation, then checks that no revoked branch remains usable. The same lane runs a slow subscriber alongside a consumer that alternates unbinding and closing ports during grant changes. The hosted port tests also force a last-handle close during wakeup under ASan. The host mutex adapter uses acquire and release with a scheduling yield on contention. The freestanding entitlement tests exercise the kernel mutex, scheduler, port wakeup and teardown in each guest.

## How It Works
When `CONFIG_KERNEL_TESTING` is enabled (the default), the [[Shell|kernel shell]] provides the `test` command group.
The shell boots into interactive mode; the host harness sends `harness enable` to switch to protocol mode, then drives tests programmatically.

### Protocol
The harness communicates with the shell over UART.
After connecting, it sends `harness enable` to enter protocol mode, then uses shell commands.

Commands (host to kernel):

| Command | Description |
|---------|-------------|
| `harness enable` | Switch to protocol mode |
| `test list` | Enumerate all registered tests |
| `test run <name>` | Run a specific test |

Events (kernel to host) are emitted as `@@HARNESS {...}` JSON lines:

| Event | Fields | Meaning |
|-------|--------|---------|
| `ready` | `protocol` | Shell is idle, ready for a command |
| `test` | `name`, `module` | Test descriptor (response to `test list`) |
| `test_start` | `name`, `timestamp` | Test beginning |
| `test_end` | `name`, `status`, `reason`, `timestamp` | Test completed (`pass`/`fail`) |
| `error` | `message` | Assertion failure or command error |
| `abort` | `code` | Guest requested QEMU exit |

Both the hosted runner and the kernel shell JSON-escape assertion messages and failure reasons. After decoding, each field contains the original diagnostic text, including any embedded newlines. The shell holds the console line lock through the terminating newline of each event.

### Harness Behavior
- Boots QEMU with `-serial stdio`, waits for boot output to settle, then sends `harness enable`.
- Waits for the `ready` event before sending commands.
- Boots a fresh VM for each test and retries infrastructure failures or timeouts up to three times by default.
- Records each attempt’s number, outcome, and reason in `harness.json`. Console, event, and crash files describe the final attempt. The suite’s `summary.json` includes the attempt count and duration of the final test run.

### Harness Options
| Flag | Default | Description |
|------|---------|-------------|
| `--iso` | `build/<arch>/image.iso` | Path to bootable image |
| `--memory` | 64 (x86_64), 256 (riscv64) | Guest RAM in MiB |
| `--boot-timeout` | 30s (x86_64), 60s (riscv64) | Wait for boot handshake |
| `--test-timeout` | 5s | Wait for test completion |
| `--retries` | 3 | Infrastructure failure retries |
| `--no-artifacts` | false | Skip artifact generation |
| `--list` | -- | List tests and exit |
| `--qemu-arg` | -- | Extra QEMU arguments (repeatable) |

## Userspace executable loading
The host runner also builds `src/lib/elf/tests/elf_loader_test.cpp` against the userspace parser. Its fuzz target lives beside those tests. The host runner and fuzz package track the source root so changes in both the kernel test support and userspace parser invalidate their builds.

The host runner also builds `src/lib/initrd/tests/initrd_test.cpp` under ASan/UBSan. These cases check archive bounds, checksums, octal fields, safe paths, ordering, duplicates, padding, and bootstrap naming. File-service cases exercise nested writable nodes, permission ceilings, exclusive names, and growth of both the node table and node contents. `python3 -m plume.selfcheck` covers rebuilds after dependency and compiler flag changes, failed installs, package output removal, and deterministic archive writing.

The hosted bootstrap parser tests cover reordering, duplicates, invalid names and limits. The QEMU `kernel/bootstrap` cases substitute a configuration in a fresh guest before the one-shot launch. They observe the readiness barrier with a delayed member, reject registration without readiness, check early-exit cleanup and reject an invalid dependency order before launch. Use `QEMU_TEST_TIMEOUT=30` for `bootstrap_registration_does_not_satisfy_ready` because the intentional five-second service timeout consumes the default local test allowance.

The QEMU `coordinator_boot` test boots non-ELF init with exactly two modules, checks that only the ELF loader retains construction authority, and exercises workers loading echo and selftest from the initrd. `boot_module_endowment` checks the one read-only archive VMO and its exact size; `coordinator_rejects_corrupt_initrd` checks that malformed boot content starts no services. Native instruction fixtures test kernel lifecycle and faults without putting an executable parser back in the kernel.

For **task exit**, run `make test ARCH=x86_64 TEST="user_task_worker_exit user_task_competing_stop syscall_exit_keeps_task_zero_running coordinator_boot"` and repeat with `ARCH=riscv64`. The native cases cover blocked siblings, thread-only exit, independent tasks, competing kill requests, separate observer rights and task zero. During `coordinator_boot`, selftest launches the probe twice. Its `main` returns zero and then `-1` while a worker spins without syscalls. Selftest checks both results twice through a read-only task handle.

Run **`make test ARCH=x86_64 TEST=userspace_shell_interactive`** or use `ARCH=riscv64`. This test drives the shell over sockets, checks the fresh root listing, error recovery, editing and file contents, and closes input with commands still queued. To try the terminal relay yourself, follow [Using the userspace shell](../../BUILDING.md#using-the-userspace-shell).

**`userspace_shell_native_startup`** keeps the input socket open until the interactive shell produces output. It checks the live shell’s read-only RegistryView, single directory channel, three directional stream sockets and separate control socket after both startup frames arrive. Closing input must let the shell exit.

**`boot_terminal_endowment`** checks the two attended boot messages and routes an interrupt with a full input socket. **`userspace_shell_interrupt`** drives the relay’s byte router, cancels a partial line, stops a CPU-bound foreground task, checks an unrelated service and exercises queued commands, stale notifications, input sharing and EOF. **`userspace_shell_interrupt_exit_race`** sends Ctrl-C as a program returns and checks the next command on every iteration.

**`userspace_shell_directory`** checks directory changes in the archive and RAM, recovery from a failed change, relative reads and writes, and the working directory reported by `pwd` through each form of command lookup.

**`userspace_shell_foreground`** runs `pwd` by name and by absolute path, checks ordered arguments, separate diagnostics, the declared view and shared stream rights, and verifies prompt recovery after failed launches, a nonzero exit and a fault. **`userspace_shell_repeated_launch`** runs 72 consecutive commands, exceeding the file service’s 64 endpoint slots over the session. **`userspace_application_invalid_manifest`** changes a unique fixture string in the guest archive and checks that the next program still runs. **`userspace_application_outlives_launcher`** waits for a child to report ready, stops its shell and executor and verifies continued input, output and exit status.

Run **`make test ARCH=x86_64 TEST=userspace_shell_batch`** or use `ARCH=riscv64`. To watch the commands execute, run `make shell ARCH=x86_64` and enter `test run userspace_shell_batch` at a fresh kernel prompt. The userspace shell lists `/boot/bin`, reports a deliberately missing file, runs `pwd` before and after changing into `/boot/data` and reads `file_service.txt` by relative name. Look for `shell.elf`, `shell: not found`, `/`, `/boot/data`, `Archipelago file service` and `shell: batch complete` in order. The test uses the packaged [batch file](../../src/sys/shell/shell.rc). Its commands run automatically and the shell exits at EOF.

At a fresh kernel shell prompt, run `test run coordinator_boot` to see the file service in action. The userspace selftest opens `/boot/hello.txt` through the service, checks its contents, and prints the received bytes to the console. The independent writer task creates `/hello`, appends the same message, closes its handles, and signals the selftest through the coordinator. The selftest reads all 14 bytes from its own connection. It also opens an archive fnode directly and through the mount root, checks its rights, and verifies the single sorted `boot` entry across several root listing pages. Look for `writer: wrote and closed /hello`, then `selftest: reading /hello from the writer`, `Hello, world!`, `selftest: launched /boot/bin/probe through init`, and `selftest: file service ok`. The launch message requires a callback from the probe after init rejects a text file. The same test verifies that a read-only snapshot preserves the original bytes across an overwrite and closure of the file handles.
