#pragma once

#include <kernel/obj/socket.h>
#include <kernel/sched/task.h>
#include <stddef.h>

#include <ktl/ref>
#include <ktl/result>

namespace kernel::mm {
class vmo;
class vm_aspace;
}  // namespace kernel::mm

namespace kernel::sched {

class TaskFactory;

// Internal launch mechanism: takes ownership of an already prepared address space, including on
// failure. No executable bytes or format metadata cross this interface. Callers validate the
// entry and stack and install all mappings before handing ownership over.
ktl::result<ktl::ref<Task>> start_prepared_user_task(const char* name, kernel::mm::vm_aspace* aspace, uintptr_t entry,
                                                     uintptr_t stack_pointer,
                                                     ktl::ref<kernel::obj::Channel>* parent_end_out = nullptr,
                                                     ktl::ref<TaskFactory> factory                  = {},
                                                     ktl::ref<obj::EntitlementSet> set              = {});
ktl::result<kernel::obj::HandleId> start_user_thread(ktl::ref<Task> task, uintptr_t entry, uintptr_t stack);

// Reaper-only teardown after the task's final thread has been removed.
void teardown_user_task(ktl::ref<Task> task);

// The kernel writes stdin and reads stdout and stderr through these ends.
struct ConsoleStreams {
    ktl::ref<obj::Socket> input;
    ktl::ref<obj::Socket> output;
    ktl::ref<obj::Socket> error;
    ktl::ref<obj::Socket> control;
    uint64_t foreground = 0;

    void refresh_foreground();
    bool route_input(char c);
};

// Boot-only, one-shot launch of the fixed-layout non-ELF "init" module, endowed with the opaque
// "initrd" module. The shell's `boot continue` and integration tests drive the same function.
// Missing boot inputs fail launch; failed endowment kills the newly started coordinator.
ktl::result<ktl::ref<Task>> launch_coordinator(ConsoleStreams* console = nullptr);

// Mail one INITRD message (<abi/message.h>) with a read-only wired VMO and exact byte size.
// Only the module tagged "initrd" is delivered; the kernel never interprets the archive.
// With a console, append narrowed stdin, stdout and stderr sockets and follow with a
// TERMINAL control socket. Return the relay ends only once both messages are queued.
ktl::result<void> endow_initrd(const ktl::ref<Task>& task, ConsoleStreams* console = nullptr);
// Kill every thread of `task`: mark each, wake the blocked ones, and let each exit at its next
// kernel boundary. Asynchronous -- returns once every thread is marked and unblocked, not once the
// task is torn down; wait for SIGNAL_TERMINATED for that. A no-op on an already-terminated task;
// refused for task zero. Defined in user_task.cpp for kernel builds, stubbed by the host runner
// (which schedules nothing).
ktl::result<void> task_kill(const ktl::ref<Task>& task);
// Leave a user-mode fault after the trap handler has logged it and left fault context. This marks
// the current thread dead and hands it to the reaper; the reaper publishes TERMINATED only after
// the task's handles and address space are gone.
[[noreturn]] void terminate_current_user_task_from_fault(uint64_t cause, uint64_t detail, uintptr_t pc);

}  // namespace kernel::sched
