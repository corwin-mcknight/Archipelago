# Archipelago
Archipelago is a minimal, security-focused operating system written in freestanding C++20. It boots via the [Limine](https://github.com/limine-bootloader/limine) bootloader and runs in QEMU.

This vault mixes documentation for the current system with documentation for the planned architecture.
Today, Archipelago provides a small kernel with boot, memory-management, testing, and bootstrap driver support. The planned architecture is a microkernel built around typed kernel objects, capability handles, userspace servers, and programmable fast paths. The system is built with [[Plume]], a custom package manager.
## Current System
- [[Boot Process]]: Limine handoff, early heap, SMP bringup
- [[Memory Subsystem]]: Current allocators plus planned virtual memory design
- [[Interrupt Model]]: Current interrupt dispatch plus planned object-model direction
- [[Scheduling]]: Kernel-owned, instrumented round-robin scheduler for kernel threads
- [[Device Drivers]]: Planned userspace driver model plus today's bootstrap UART/timer drivers
- [[KTL]]: Freestanding container library
- [[Configuration]]: Compile-time constants
- [[Testing]]: Test framework and harness
- [[JH7110 Board]]: Netboot loop, watchdog reset, memory map, and UART on the first real board
## Development
- [GitHub planning](https://github.com/users/corwin-mcknight/projects/1): Work queue, with [issues](https://github.com/corwin-mcknight/Archipelago/issues) and [milestones](https://github.com/corwin-mcknight/Archipelago/milestones)
- [Contributing](../CONTRIBUTING.md): Issue-to-PR workflow and validation evidence
- [Accepted Constraints](Design/Accepted%20Constraints.md): Current policy boundaries
- [[Development]]: Native toolchain setup, editors, debugging, code style
- [[Plume]]: Package manager and build system
## Application and service contracts

[Application Execution](Design/Application%20Execution.md) follows a shell command through the executor, loader and task result. [Service Coordination](Design/Service%20Coordination.md) distinguishes the running coordinator from configured bootstrap and service supervision. The [Capability Registry](Design/Capability%20Registry.md) governs discovery. [Entitlements](Design/Entitlements.md) describes who can use each operation and how grants change.

## Planned Architecture
The following pages describe the long-term design for Archipelago. These features are not yet implemented.
- [[Design Principles]]: Core philosophy
- [[Object Model]]: Typed kernel objects and capability handles
- [[Handle Table]]: Per-process handle management
- [[Task Model]]: Tasks, threads, and the kernel as task zero
- [[Syscall Interface]]: Single entry point and three-path dispatch
- [[IPC Primitives]]: Inter-process communication
- [[Object Transaction Programs]]: Programmable dispatch optimization
- [[Server Lifecycle]]: Server registration and crash recovery
