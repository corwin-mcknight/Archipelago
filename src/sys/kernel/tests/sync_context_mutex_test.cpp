#include <kernel/synchronization/execution_context.h>
#include <kernel/synchronization/guard.h>
#include <kernel/synchronization/lockdep.h>
#include <kernel/synchronization/mutex.h>
#include <kernel/testing/testing.h>

using namespace kernel::synchronization;

KTEST(sync_context_nesting_restores_depth, "sync/context") {
    init_execution_context(0);
    KTEST_EXPECT_FALSE(preemption_disabled());
    {
        critical_section outer;
        KTEST_EXPECT_EQUAL(current_execution_context().preempt_depth, 1u);
        {
            critical_section inner;
            KTEST_EXPECT_EQUAL(current_execution_context().preempt_depth, 2u);
        }
        KTEST_EXPECT_EQUAL(current_execution_context().preempt_depth, 1u);
    }
    KTEST_EXPECT_FALSE(preemption_disabled());
}

KTEST(sync_mutex_uncontended_and_try_lock, "sync/mutex") {
    init_execution_context(0);
    mutex lock;
    KTEST_REQUIRE_TRUE(lock.try_lock());
    KTEST_EXPECT_FALSE(lock.try_lock());
    lock.unlock();
    {
        lock_guard guard(lock);
        KTEST_EXPECT_TRUE(lock.is_locked());
    }
    KTEST_EXPECT_FALSE(lock.is_locked());
}

KTEST(sync_lockdep_learns_order, "sync/lockdep") {
    init_execution_context(0);
    lockdep::reset_for_testing();
    mutex first;
    mutex second;
    {
        lock_guard a(first);
        lock_guard b(second);
        KTEST_EXPECT_EQUAL(current_execution_context().held_count, 2u);
    }
    KTEST_EXPECT_EQUAL(lockdep::edge_count_for_testing(), 1u);
    KTEST_EXPECT_EQUAL(current_execution_context().held_count, 0u);
}

KTEST(sync_lockdep_reclaims_identities, "sync/lockdep") {
    init_execution_context(0);
    lockdep::reset_for_testing();
    // Each mutex (plus its embedded wait-queue spinlock) must return its identity slot on
    // destruction. Churning far past the fixed pool would panic ("capacity exhausted") if slots
    // leaked.
    for (size_t i = 0; i < CONFIG_LOCKDEP_MAX_LOCKS * 3; ++i) {
        mutex m;
        lock_guard guard(m);
    }
    KTEST_EXPECT_EQUAL(current_execution_context().held_count, 0u);
}

namespace {
unsigned preemption_calls;
bool pending_during_callback;

void observe_preemption() {
    ++preemption_calls;
    pending_during_callback = current_execution_context().preempt_pending;
}
}  // namespace

KTEST(sync_deferred_preemption_waits_for_last_protected_scope, "sync/context") {
    init_execution_context(0);
    preemption_calls = 0;
    set_deferred_preempt_hook(observe_preemption);
    auto& context = current_execution_context();
    set_current_thread_id(42);
    KTEST_EXPECT_EQUAL(context.thread_id, 42u);

    syscall_enter();
    syscall_enter();
    KTEST_EXPECT_EQUAL(context.syscall_depth, 2u);
    KTEST_EXPECT_TRUE(blocking_allowed());
    interrupt_enter();
    fault_enter();
    {
        critical_irq_section irq;
        request_preemption();
        request_preemption();
        KTEST_EXPECT_EQUAL(context.irq_depth, 1u);
        KTEST_EXPECT_TRUE(preemption_disabled());
        syscall_exit();
        KTEST_EXPECT_EQUAL(context.syscall_depth, 1u);
        KTEST_EXPECT_FALSE(blocking_allowed());
    }
    KTEST_EXPECT_EQUAL(context.irq_depth, 0u);
    KTEST_EXPECT_FALSE(preemption_disabled());
    interrupt_exit();
    KTEST_EXPECT_FALSE(blocking_allowed());
    KTEST_EXPECT_TRUE(context.preempt_pending);
    KTEST_EXPECT_EQUAL(preemption_calls, 0u);
    fault_exit();
    KTEST_EXPECT_TRUE(blocking_allowed());
    KTEST_EXPECT_EQUAL(preemption_calls, 1u);
    KTEST_EXPECT_FALSE(pending_during_callback);
    syscall_exit();
    KTEST_EXPECT_EQUAL(context.syscall_depth, 0u);
    KTEST_EXPECT_EQUAL(preemption_calls, 1u);
    set_deferred_preempt_hook(nullptr);
}

KTEST(sync_preemption_request_survives_missing_hook, "sync/context") {
    init_execution_context(0);
    set_deferred_preempt_hook(nullptr);
    preemption_calls = 0;
    interrupt_enter();
    request_preemption();
    interrupt_exit();
    KTEST_EXPECT_TRUE(current_execution_context().preempt_pending);
    set_deferred_preempt_hook(observe_preemption);
    syscall_enter();
    syscall_exit();
    KTEST_EXPECT_EQUAL(preemption_calls, 1u);
    KTEST_EXPECT_FALSE(current_execution_context().preempt_pending);
    set_deferred_preempt_hook(nullptr);
}

KTEST(sync_lockdep_retains_only_edges_between_live_locks, "sync/lockdep") {
    init_execution_context(0);
    lockdep::reset_for_testing();
    mutex first;
    mutex second;
    {
        mutex third;
        for (size_t i = 0; i < 2; ++i) {
            lock_guard a(first);
            lock_guard b(second);
            lock_guard c(third);
        }
        KTEST_EXPECT_EQUAL(lockdep::edge_count_for_testing(), 3u);
    }
    assert_no_locks_held("guards should have released all locks");
    KTEST_EXPECT_EQUAL(lockdep::edge_count_for_testing(), 1u);
    mutex replacement;
    {
        lock_guard a(replacement);
        lock_guard b(first);
    }
    KTEST_EXPECT_EQUAL(lockdep::edge_count_for_testing(), 2u);
}
