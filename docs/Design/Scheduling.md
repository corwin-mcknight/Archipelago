# Scheduling

## Current behavior

The kernel schedules **threads from both kernel and userspace tasks** on x86_64 and riscv64. Scheduling policy stays in the kernel. One [FIFO run queue](../../src/sys/kernel/task/scheduler.cpp) shared by all scheduling cores gives round-robin rotation among runnable threads. Running threads may resume on a different core after yielding, blocking, or being preempted. If a queued thread is still switching out on its previous core, the queue picker rotates it to the back until that switch finishes.

### Multicore startup and idle

The boot processor initializes the scheduler and creates an idle thread for each participating core. Each core adopts its own boot context as its idle thread, keeping the existing stack. Secondary cores wait for scheduler initialization, join the scheduler, and start their local timers. An idle core checks the shared queue before waiting for an interrupt. The scheduler tracks available idle CPUs in a bit mask under the queue lock. Each new runnable thread claims one available CPU. An idle CPU can take the first wake locally and send reschedule IPIs to distinct idle peers for the rest of a burst. A CPU that checks the queue and finds no eligible thread becomes available again. Local ticks provide a fallback if delivery fails. See [Boot Process](../Kernel/Boot%20Process.md#3-smp-bringup).

### Yield, block, and preempt

Kernel threads call the scheduler directly. A userspace thread can yield or sleep through the [syscall interface](Syscall%20Interface.md), or block explicitly on object signals or a port. A yield leaves the current thread running if there is no eligible replacement. A blocked thread becomes runnable when its wait is satisfied or its deadline expires.

Every scheduling core has a local tick. The boot core alone advances the shared kernel tick count and scans the sleeper and timed-wait lists using a single snapshot of that count. Every core charges its running thread's timeslice when the run queue has work. If the slice expires or idle has work to run, the tick requests preemption. The switch is serviced at an eligible boundary, such as interrupt exit or the outermost preemption-enable, after interrupt and fault nesting and preemption-disable depth have cleared.

Yield and preemption share a rotation path. Selecting a replacement, requeuing the outgoing thread and recording the handoff happen under one acquisition of the scheduler lock. Rotation keeps the runnable population constant and sends no IPI. The scheduler releases the lock with interrupts still masked before transferring execution context and switching stacks. The incoming thread clears the outgoing thread’s `on_cpu` flag only once the old stack is safe.

The low-level context switch saves and restores the kernel's callee-saved context. An interrupted thread already has a register frame on its kernel stack and eventually resumes through the interrupt return path. A syscall can switch through an explicit yield, wait, or exit, and its exit boundary can service pending preemption. The scheduler also activates the incoming task's address space as needed and saves or restores user FP state when switching out of or into a user thread. See [Tasks](../Kernel/Tasks.md#scheduling-and-address-spaces).

### Wait queues and execution context

Object signal waits, thread joins, and contended kernel mutexes use wait queues. Sleep uses a separate deadline list. A timed wait publishes its stack-resident wait node and deadline together under the scheduler and wait-queue locks after checking the predicate, kill flag and deadline. A signal, timeout or kill can claim the node exactly once. The waiter removes any remaining deadline entry before returning. A mutex checks its acquisition predicate under the wait-queue lock to close the race between failed acquisition, enqueue, and unlock.

Per-core execution context tracks IRQ, fault, and syscall nesting and distinguishes preemption control from local IRQ masking. Blocking and voluntary scheduling require preemptible thread context with no locks held. Syscall handlers can block in thread context. See [Kernel Locking](../Kernel/Locking.md).

Thread creation reserves space for runnable, sleeping, timed-wait and terminated threads and for recycled stacks. Each container checks its guaranteed capacity before allocating. Growth allocates replacement storage outside the scheduler lock and rechecks capacity under the lock before moving entries. The deque excludes one block from its guarantee to accommodate a partially consumed front block during rotation.

### Thread exit and stack protection

All kernel threads, including per-core idle threads, the reaper, and the kernel shell, belong to [task zero](Task%20Model.md#the-kernel-as-task-zero). An exiting thread marks itself dead, signals termination, and switches away. The reaper waits for the outgoing switch to finish before reclaiming the stack and other thread resources. The last dead thread of a userspace task triggers [task teardown](../Kernel/Tasks.md#teardown).

The scheduler publishes the incoming kernel stack floor on each switch. Trap entry can detect a stack pointer below that floor and divert to an emergency stack to report the overflow. This software check is independent of page protection.

### Observability

The kernel shell exposes per-thread CPU accounting, scheduling counts, migrations, runnable-to-running latency, and a bounded event trace. Trace detail is pulled on demand, and lifecycle logging can be enabled separately.

The scheduler increments the global spawn count and records a spawn event once the run queue accepts the thread, under the same scheduler lock.

## Future extensions

The current scheduler has no priorities, fairness weights, scheduling classes, or user-configurable policy. Per-core run queues are a possible future optimization if profiling shows contention on the shared queue lock.
