#pragma once

#include <kernel/arch.h>
#include <kernel/config.h>
#include <kernel/obj/object.h>
#include <kernel/obj/type_registry.h>
#include <kernel/obj/types.h>
#include <kernel/panic.h>
#include <kernel/sched/ipc_buffer.h>
#include <kernel/synchronization/execution_context.h>
#include <std/new.h>

#include <ktl/atomic>
#include <ktl/ref>
#include <ktl/result>
#include <ktl/static_vector>

namespace kernel::sched {

class Task;
class TaskConstruction;

using thread_entry_fn = void (*)(void*);

enum class thread_state : uint32_t { READY = 0, RUNNING, BLOCKED, DEAD };

// Per-thread scheduler accounting. Plain data: mutated only by the scheduler with interrupts
// disabled on the scheduling core; read by the shell via snapshots.
struct thread_stats {
    uint64_t cpu_cycles               = 0;
    uint64_t scheduled                = 0;
    uint64_t preemptions              = 0;
    uint64_t yields                   = 0;
    uint64_t blocks                   = 0;
    uint64_t sleeps                   = 0;
    uint64_t wakes                    = 0;
    uint64_t lat_total_cycles         = 0;
    uint64_t lat_max_cycles           = 0;
    uint64_t migrations               = 0;        // resumed on a different core than it last ran on
    uint32_t last_core                = NO_CORE;  // core that last ran (or is running) the thread

    static constexpr uint32_t NO_CORE = UINT32_MAX;
};

class Thread : public kernel::obj::Object {
   public:
    DECLARE_OBJECT_TYPE(Thread, kernel::obj::type_ids::THREAD)
    static constexpr uint32_t SIGNAL_TERMINATED = 1u << 0;

    // Threads allocate from their AUMI arena (exact-size zeroed slots) rather than the general
    // heap. Defined in mm/object_arena.cpp beside the arena so hosted builds link them without
    // building this class's kernel-only translation units.
    static void* operator new(size_t size, const std::nothrow_t&) noexcept;
    static void operator delete(void* ptr);

    explicit Thread(ktl::ref<Task> owner) : Object(TYPE_ID), m_owner(ktl::move(owner)) {
        if (!m_owner) { panic("thread requires a parent task"); }
    }

    Thread(const Thread&)            = delete;
    Thread& operator=(const Thread&) = delete;

    // Adopting constructor: wraps an already-running context (the boot/idle thread). It owns no
    // stack, and the context is already executing, so it starts RUNNING. kstack_floor is whatever
    // tripwire the arch established for that stack (0 disables the check).
    Thread(const char* name, ktl::ref<Task> owner, uintptr_t kstack_floor)
        : Object(TYPE_ID), m_state(thread_state::RUNNING), m_kstack_floor(kstack_floor), m_owner(ktl::move(owner)) {
        if (!m_owner) { panic("thread requires a parent task"); }
        set_name(name);
    }

    // Spawned thread: owns the stack identified by its physical base and its HHDM-mapped virtual
    // base. Starts READY; the scheduler prepares the initial switch frame and records it via
    // set_saved_sp().
    Thread(const char* name, ktl::ref<Task> owner, uintptr_t kstack_phys, uintptr_t kstack_virt_base)
        : Object(TYPE_ID),
          m_kstack_phys(kstack_phys),
          m_kstack_floor(kstack_virt_base + CONFIG_KERNEL_STACK_TRIPWIRE_MARGIN),
          m_kstack_top(kstack_virt_base + CONFIG_KERNEL_STACK_SIZE),
          m_owner(ktl::move(owner)) {
        if (!m_owner) { panic("thread requires a parent task"); }
        set_name(name);
    }

    thread_state state() const { return m_state; }
    void set_state(thread_state s) { m_state = s; }

    // Set while a core runs this thread, cleared by sched_finish_switch once the outgoing state is
    // fully saved. A thread found READY but still on-cpu is mid-switch on another core: the picker
    // leaves it for later rather than resuming state that is still being written, and the reaper
    // waits for it before freeing a dead thread's stack.
    bool on_cpu() const { return m_on_cpu.load(ktl::memory_order::acquire); }
    void set_on_cpu(bool on) { m_on_cpu.store(on, ktl::memory_order::release); }

    // Set once by task kill, never cleared. A killed thread is forced onto the exit path at its
    // next kernel boundary: the syscall dispatcher and the preemption service check it, blocked
    // threads are woken by the killer, and the wait primitives refuse to park it on a wait whose
    // wake might never come (see wait_queue.cpp).
    bool killed() const { return m_killed.load(ktl::memory_order::relaxed); }
    void set_killed() { m_killed.store(true, ktl::memory_order::relaxed); }

    // Where this thread is parked while BLOCKED on a wait queue, recorded under that queue's lock
    // by block_if and cleared when the thread resumes. This is what lets task kill find and claim
    // a blocked thread without a reverse index; sleepers are found through the sleeper list
    // instead and have no entry here.
    wait_queue* parked_queue() const { return m_parked_queue; }
    wait_node* parked_node() const { return m_parked_node; }
    void set_parked(wait_queue* queue, wait_node* node) {
        m_parked_queue = queue;
        m_parked_node  = node;
    }

    uintptr_t kstack_phys() const { return m_kstack_phys; }
    uintptr_t kstack_floor() const { return m_kstack_floor; }
    void set_kstack_floor(uintptr_t floor) { m_kstack_floor = floor; }
    uintptr_t kstack_top() const { return m_kstack_top; }

    const ktl::ref<Task>& owner() const { return m_owner; }

    const ktl::ref<TaskConstruction>& construction() const { return m_construction; }
    void set_construction(ktl::ref<TaskConstruction> construction) { m_construction = ktl::move(construction); }

    uintptr_t user_stack_pointer() const { return m_user_stack_pointer; }
    void set_user_stack_pointer(uintptr_t value) { m_user_stack_pointer = value; }

    uintptr_t saved_sp() const { return m_saved_sp; }
    uintptr_t* saved_sp_slot() { return &m_saved_sp; }
    void set_saved_sp(uintptr_t sp) { m_saved_sp = sp; }

    // User FP/SIMD register state, saved/restored when the thread is switched out/in. Kernel
    // threads never execute FP code (the kernel is built without it), so the scheduler skips
    // their areas entirely.
    void* fpu_area() { return m_fpu_area; }

    void reset_slice() { m_slice = CONFIG_SCHED_TIMESLICE_TICKS; }
    // Returns the remaining slice after the decrement; saturates at zero.
    uint32_t decrement_slice() {
        if (m_slice > 0) { --m_slice; }
        return m_slice;
    }

    // Syscall nesting travels with the thread: it blocks mid-syscall on one core and may resume on
    // another, so the switch carries it between the cores' execution contexts.
    uint32_t syscall_depth() const { return m_syscall_depth; }
    void set_syscall_depth(uint32_t depth) { m_syscall_depth = depth; }

    thread_stats& stats() { return m_stats; }
    const thread_stats& stats() const { return m_stats; }
#ifndef NDEBUG
    kernel::synchronization::held_lock* held_locks() { return m_held_locks; }
    size_t held_lock_count() const { return m_held_lock_count; }
    void set_held_lock_count(size_t count) { m_held_lock_count = count; }
#endif

    // Timestamp of the last enqueue onto the run queue; 0 when not pending. Set at every
    // enqueue, consumed (and zeroed) when the thread is switched in -- READY latency.
    uint64_t ready_ts() const { return m_ready_ts; }
    void set_ready_ts(uint64_t ts) { m_ready_ts = ts; }

    // The only memory a syscall reads from this thread. Invalid for kernel threads, which have no
    // address space to map one into and make no syscalls.
    const ipc_buffer& ipc() const { return m_ipc; }
    void set_ipc(ipc_buffer buffer) { m_ipc = ktl::move(buffer); }

    // Only the owning thread appends to its partial SYS_WRITE line, even across migration.
    auto& debug_line() { return m_debug_line; }

    static ktl::result<void> register_type(kernel::obj::TypeRegistry& registry) {
        using namespace kernel::obj;
        return registry.register_type(TYPE_ID, "thread", RIGHT_READ | RIGHT_WAIT | RIGHT_DUPLICATE);
    }

   private:
    // Mutated under the scheduler lock (block_if additionally holds the wait queue's lock).
    thread_state m_state           = thread_state::READY;
    ktl::atomic<bool> m_on_cpu     = false;
    ktl::atomic<bool> m_killed     = false;
    wait_queue* m_parked_queue     = nullptr;
    wait_node* m_parked_node       = nullptr;
    uintptr_t m_kstack_phys        = 0;
    uintptr_t m_kstack_floor       = 0;
    uintptr_t m_kstack_top         = 0;
    uintptr_t m_saved_sp           = 0;
    uintptr_t m_user_stack_pointer = 0;
    const ktl::ref<Task> m_owner;
    uint32_t m_slice         = CONFIG_SCHED_TIMESLICE_TICKS;
    uint32_t m_syscall_depth = 0;
    thread_stats m_stats;
    uint64_t m_ready_ts = 0;
    ipc_buffer m_ipc;
    ktl::static_vector<char, 120> m_debug_line;
    ktl::ref<TaskConstruction> m_construction;
    alignas(kernel::arch::FPU_AREA_ALIGN) uint8_t m_fpu_area[kernel::arch::FPU_AREA_SIZE] = {};
#ifndef NDEBUG
    kernel::synchronization::held_lock m_held_locks[CONFIG_LOCKDEP_MAX_HELD] = {};
    size_t m_held_lock_count                                                 = 0;
#endif
};

}  // namespace kernel::sched
