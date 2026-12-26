# Archipelago

Archipelago is a minimal, security-focused operating system for x86_64 and riscv64, written in freestanding C++20. It's a blend of a microkernel and exokernel.

It boots via [Limine](https://github.com/limine-bootloader/limine), runs on QEMU, and is developed against a fully automated test harness with fuzzing, thread-sanitizer, and crash-forensics lanes.

![Archipelago booting to the kernel shell in QEMU](docs/hero.png)

## The idea
Archipelago is built around a small set of opinionated design principles, documented in [docs/Design](docs/Design/Design%20Principles.md).

The kernel is taught, it's not UNIX, and we achieve performance through avoidance.

The kernel works by providing typed [kernel objects](docs/Design/Object%20Model.md) that can be accessed via a rights-carrying [handle](docs/Design/Handle%20Table.md). Every task views the system through its handle table. These are types such as [tasks, threads](docs/Design/Task%20Model.md), VMOs, [channels, ports](docs/Design/IPC%20Primitives.md).

Subsystems like filesystems and networking are userspace servers, which register object types with the kernel, and then teach the kernel how to operate on those during runtime. The kernel enforces rights, flips signal bits, manages buffers for servers, without ever interpreting meaning beyond what was taught.

Teaching happens by attaching kernel-validated [transaction programs](docs/Design/Object%20Transaction%20Programs.md) to optimize common operations on user-defined objects. This can skip IPC entirely in some cases.

## Where it is now
Today, the kernel boots on x86_64 and riscv64, schedules kernel threads across SMP cores, and runs userspace ELF programs with task-owned address spaces, capability handles, and syscalls. Boot can launch userspace directly or provide an interactive kernel shell. The kernel loads only a minimal non-ELF init image; a capability-endowed userspace ELF loader constructs subsequent tasks.

Run **`make shell ARCH=x86_64`** or **`make shell ARCH=riscv64`**, then enter **`shell`** at the fresh `%` prompt. At `archipelago>`, try `help` or `cat /boot/hello.txt`. The [userspace shell](BUILDING.md#using-the-userspace-shell) can read the boot archive and create files in RAM through the [file service](docs/Design/File%20Service.md).

## Engineering practice
The distinguishing feature of this project is not the kernel's size but how it is built.

* **Two-tier testing:** A unified custom testing system compiles kernel tests on a more mature host as well as in QEMU, with shared JUnit, coverage, and per-test artifacts. 260+ tests run in under a minute.

* **Fuzzing and race detection:** Utilizing libFuzzer, most testable surfaces of the kernel are stressed with AddressSanitizer or ThreadSanitizer as appropriate.

* **Crash forensics:** Kernel crashes produce rich debugging information including machine state, the recent logs, and backtraces.

```text
*** KERNEL CRASH ***
Trigger: exception (vec=13, err=0)

Registers:
  rip = 0xFFFFFFFF80018C3E  (crash_dump_pagefault_body() at tests/freestanding/crash_dump_test.cpp:21)

Backtrace (4 frames):
  [0] 0xFFFFFFFF800121A5  execute_test(ShellOutput&, ktest&) at shell/commands/test.cpp:94
  [1] 0xFFFFFFFF80011B49  test_handler(int, string_view const*, ShellOutput&) at shell/commands/test.cpp
  [2] 0xFFFFFFFF800152EF  kernel::shell::shell_main() at shell/shell.cpp
  [3] 0xFFFFFFFF8000CFE5  _start at x86_64/main.cpp:237
```

The design docs and [testing internals](docs/Kernel/Testing.md) live with the code. [GitHub issues](https://github.com/corwin-mcknight/Archipelago/issues) hold the backlog, evidence, and implementation plans; the [project](https://github.com/users/corwin-mcknight/projects/1) tracks the work queue. See [CONTRIBUTING.md](CONTRIBUTING.md) for the issue-to-PR workflow.

## Quickstart
On macOS, install Homebrew and Apple's Command Line Tools, then use the native workflow below. The checkout supplies its own Python environment and selects Homebrew LLVM, NASM, QEMU, and image tools. Any local editor or AI coding tool can work directly in the checkout; Linux command-line development is also supported.

```bash
make setup     # install native prerequisites and pinned Python dependencies
make doctor    # check the local environment
make clangd    # generate the selected-target compilation database
make install   # build all packages and assemble a bootable ISO
make run       # boot it in QEMU, dropping into the kernel shell
make test      # run the QEMU test suite
make host-test # run the host-tier test suite
```

Builds are orchestrated by [Plume](docs/Plume.md), a purpose-built Python package manager: each component builds in isolation and installs into a per-target sysroot, from which the ISO is assembled.
See [BUILDING.md](BUILDING.md) for the full reference.

## Documentation
- [docs/Design](docs/Design) -- the planned architecture: object model, handles, IPC, scheduling, task model, syscalls
- [docs/Kernel](docs/Kernel) -- the current system: boot, memory, interrupts, shell, KTL, testing
- [GitHub milestones](https://github.com/corwin-mcknight/Archipelago/milestones) -- system outcomes and completion criteria
- [GitHub issues](https://github.com/corwin-mcknight/Archipelago/issues) and [project](https://github.com/users/corwin-mcknight/projects/1) -- planning, dependencies, and progress
- [CONTRIBUTING.md](CONTRIBUTING.md) -- contributions and validation expectations
- [BUILDING.md](BUILDING.md) -- toolchain and build system reference
