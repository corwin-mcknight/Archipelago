// src/sys/kernel/task/sleep.cpp
#include <kernel/assert.h>
#include <kernel/log.h>
#include <kernel/sched/internal.h>
#include <kernel/sched/scheduler.h>
#include <kernel/sched/wait_queue.h>
#include <kernel/synchronization/execution_context.h>
#include <kernel/time.h>

#include <ktl/vector>

namespace kernel::sched {

namespace {

struct sleeper {
    ktime_t wake_at = 0;
    ktl::ref<Thread> thread;
};
[[clang::no_destroy]] constinit ktl::vector<sleeper> g_sleepers;

// Waiters parked on some object's wait queue with a deadline. Unlike sleepers, an entry does not
// own the thread -- the wait node on the waiter's stack does. The entry only records where to look:
// on expiry the scan asks the queue to claim() the node, which resolves the race against signal
// wakers under that queue's own lock. Expiry or the resuming waiter removes the entry before
// the waiter's stack frame unwinds.
struct timed_wait {
    ktime_t wake_at   = 0;
    wait_queue* queue = nullptr;
    wait_node* node   = nullptr;
};
[[clang::no_destroy]] constinit ktl::vector<timed_wait> g_timed_waits;

}  // namespace

void sleep_ticks(uint64_t ticks) {
    kernel::synchronization::assert_blocking_allowed("sleep_ticks: scheduling is forbidden in this context");
    kernel::synchronization::assert_no_locks_held("sleep_ticks: scheduling while holding a lock");
    if (ticks == 0) {
        yield();
        return;
    }
    if (lifecycle_log_verbose_enabled()) { g_log.debug("sched: sleep id={0} ticks={1}", current()->id(), ticks); }
    kernel::synchronization::irq_off off;
    {
        sched_guard guard(g_sched_lock);
        auto& c = cur_cpu();
        assert(c.current.get() != c.idle.get(), "sleep_ticks: idle thread cannot sleep");
        // A killed thread must not enter the sleeper list: its deadline could be arbitrarily far
        // out, and the kill scan that wakes sleepers early has already run. Checked under the lock
        // so a kill cannot slip between the check and the park; the thread exits at the syscall
        // boundary.
        if (c.current->killed()) { return; }
        c.current->stats().sleeps += 1;
        c.current->set_state(thread_state::BLOCKED);
        ktime_t now     = kernel::time::now();
        ktime_t wake_at = ticks > UINT64_MAX - now ? UINT64_MAX : now + ticks;
        bool ok         = g_sleepers.push_back(sleeper{wake_at, c.current});
        ensure(ok, "sleep_ticks: sleeper push failed despite reservation");
    }
    schedule_out(switch_reason::SLEEP);
}

void wake_due_sleepers(ktime_t now) {
    for (size_t i = 0; i < g_sleepers.size();) {
        if (g_sleepers[i].wake_at <= now) {
            ktl::ref<Thread> t = ktl::move(g_sleepers[i].thread);
            g_sleepers.swap_remove(i);
            make_ready_locked(ktl::move(t));
        } else {
            ++i;
        }
    }
}

size_t sleeper_count() { return g_sleepers.size(); }

bool wake_sleeper(Thread* thread) {
    for (size_t i = 0; i < g_sleepers.size(); i++) {
        if (g_sleepers[i].thread.get() != thread) { continue; }
        ktl::ref<Thread> woken = ktl::move(g_sleepers[i].thread);
        g_sleepers.swap_remove(i);
        make_ready_locked(ktl::move(woken));
        return true;
    }
    return false;
}

bool sleepers_reserve(size_t capacity) {
    return grow_under_sched_lock(g_sleepers, capacity) && grow_under_sched_lock(g_timed_waits, capacity);
}

void timed_wait_register_locked(wait_queue* queue, wait_node* node, ktime_t wake_at) {
    bool ok = g_timed_waits.push_back(timed_wait{wake_at, queue, node});
    ensure(ok, "timed_wait_register: push failed despite reservation");
}

void timed_wait_unregister(wait_node* node) {
    sched_guard guard(g_sched_lock);
    for (size_t i = 0; i < g_timed_waits.size(); i++) {
        if (g_timed_waits[i].node == node) {
            g_timed_waits.swap_remove(i);
            break;
        }
    }
    // Absent is normal: the expiry scan already removed the entry.
}

void wake_due_timed_waits(ktime_t now) {
    for (size_t i = 0; i < g_timed_waits.size();) {
        if (g_timed_waits[i].wake_at > now) {
            ++i;
            continue;
        }
        // Registration and parking are atomic under g_sched_lock. A failed claim therefore
        // means a signal or kill already won, and the deadline is finished either way.
        ktl::ref<Thread> woken = g_timed_waits[i].queue->claim(g_timed_waits[i].node);
        g_timed_waits.swap_remove(i);
        if (woken) { make_ready_locked(ktl::move(woken)); }
    }
}

}  // namespace kernel::sched
