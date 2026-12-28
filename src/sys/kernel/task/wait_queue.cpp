// src/sys/kernel/task/wait_queue.cpp
#include <kernel/arch.h>
#include <kernel/assert.h>
#include <kernel/log.h>
#include <kernel/obj/object.h>
#include <kernel/sched/internal.h>
#include <kernel/sched/scheduler.h>
#include <kernel/sched/thread.h>
#include <kernel/sched/wait_queue.h>
#include <kernel/synchronization/execution_context.h>

#include <ktl/static_vector>

namespace kernel::sched {

bool wait_queue::block_if(uint32_t mask, bool (*should_block)(void*), void* ctx, ktl::maybe<ktime_t> deadline) {
    assert(!current_is_idle(), "block_if: idle thread cannot block");
    if (lifecycle_log_verbose_enabled() && kernel::arch::interrupts_enabled()) {
        g_log.debug("sched: block id={0}", current()->id());
    }
    // The node stays on our stack until both the waker and the deadline registry are done.
    // Mask IRQs through the switch. An early return releases both locks before restoring IRQs.
    wait_node node;
    node.mask = mask;
    {
        kernel::synchronization::irq_off off;
        Thread* parked;
        {
            // Serialize with task kill and expiry, then with ordinary signal wakers.
            sched_guard sched(g_sched_lock);
            kernel::synchronization::lock_guard queue(m_lock);
            const auto& self = cur_cpu().current;
            // A killed thread may still need to acquire a mutex (mask zero) to finish a syscall.
            if (mask != 0 && self->killed()) { return false; }
            if (should_block != nullptr && !should_block(ctx)) { return false; }
            if (deadline && kernel::time::now() >= *deadline) { return false; }

            self->stats().blocks += 1;
            self->set_state(thread_state::BLOCKED);
            parked = self.get();
            parked->set_parked(this, &node);
            node.thread = self;
            node.next   = m_waiters;
            if (m_waiters != nullptr) { m_waiters->prev = &node; }
            m_waiters = &node;
            if (deadline) { timed_wait_register_locked(this, &node, *deadline); }
        }
        // A remote wake can queue us here. Thread::on_cpu keeps us off other CPUs until switched out.
        schedule_out(switch_reason::BLOCK);
        parked->set_parked(nullptr, nullptr);
        if (deadline) { timed_wait_unregister(&node); }
    }
    if (lifecycle_log_verbose_enabled() && kernel::arch::interrupts_enabled()) {
        g_log.debug("sched: woke id={0}", current()->id());
    }
    return true;
}

// Unlink under the queue lock; the caller takes the thread ref before the node becomes dead
// memory on the (about-to-wake) thread's stack.
void wait_queue::unlink(wait_node* node) {
    if (node->prev != nullptr) { node->prev->next = node->next; }
    if (node->next != nullptr) { node->next->prev = node->prev; }
    if (m_waiters == node) { m_waiters = node->next; }
    node->next = nullptr;
    node->prev = nullptr;
}

namespace {
// Wakes drain through a fixed stack batch instead of a heap-allocated list: waking is what
// interrupt-side paths call (the timer today, interrupt objects later), and the heap forbids
// interrupt-context allocation. A batch that fills simply triggers another collection pass;
// waiters that re-block between passes are re-checked by block_if's predicate, so an extra wake
// is spurious, never wrong.
constexpr size_t WAKE_BATCH = 8;
}  // namespace

ktl::ref<Thread> wait_queue::claim(wait_node* node) {
    kernel::synchronization::lock_guard guard(m_lock);
    if (!node->thread) { return ktl::ref<Thread>(); }
    ktl::ref<Thread> woken = ktl::move(node->thread);
    unlink(node);
    return woken;
}

void wait_queue::wake_one() {
    ktl::ref<Thread> woken;
    {
        kernel::synchronization::critical_irq_lock_guard guard(m_lock);
        for (wait_node* node = m_waiters; node != nullptr; node = node->next) {
            if (node->mask != 0) { continue; }  // signal waiters are woken by wake_matching
            woken = ktl::move(node->thread);
            unlink(node);
            break;
        }
    }
    if (woken) { make_ready(ktl::move(woken)); }
}

size_t wait_queue::wake_matching(uint32_t signals) {
    size_t woken_count = 0;
    while (true) {
        ktl::static_vector<ktl::ref<Thread>, WAKE_BATCH> batch;
        bool scanned_all = false;
        {
            kernel::synchronization::critical_irq_lock_guard guard(m_lock);
            wait_node* node = m_waiters;
            while (node != nullptr && batch.size() < batch.capacity()) {
                wait_node* next = node->next;
                if (node->mask != 0 && (node->mask & signals) != 0) {
                    (void)batch.push_back(ktl::move(node->thread));
                    unlink(node);
                }
                node = next;
            }
            scanned_all = node == nullptr;
        }
        woken_count += batch.size();
        for (auto woken = batch.pop_back(); woken.has_value(); woken = batch.pop_back()) {
            make_ready(ktl::move(*woken));
        }
        if (scanned_all) { return woken_count; }
    }
}

bool wait_queue::has_waiters() {
    kernel::synchronization::critical_irq_lock_guard guard(m_lock);
    return m_waiters != nullptr;
}

}  // namespace kernel::sched

namespace kernel::obj {

void object_signal_wake(Object* obj) { obj->waiters().wake_matching(obj->signals()); }

static uint32_t wait_for_signals(Object& obj, uint32_t mask, ktl::maybe<ktime_t> deadline) {
    assert(mask != 0, "wait_signals: empty mask would never wake");
    struct Check {
        Object& obj;
        uint32_t mask;
        uint32_t observed;
    } check{obj, mask, 0};
    auto pending = [](void* p) {
        auto& c    = *static_cast<Check*>(p);
        c.observed = c.obj.signals();
        return (c.observed & c.mask) == 0;
    };
    // Check once without locking, then again under the queue lock to close the race with
    // signal_set. A rejected park has already observed a signal, a kill, or the deadline.
    while (pending(&check) && (!deadline || kernel::time::now() < *deadline)) {
        if (!obj.waiters().block_if(mask, pending, &check, deadline)) { break; }
    }
    return check.observed;
}

uint32_t Object::wait_signals(uint32_t mask) { return wait_for_signals(*this, mask, {}); }
uint32_t Object::wait_signals_deadline(uint32_t mask, ktime_t deadline) {
    return wait_for_signals(*this, mask, deadline);
}

}  // namespace kernel::obj
