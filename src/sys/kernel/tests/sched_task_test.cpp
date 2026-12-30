#include <kernel/obj/event.h>
#include <kernel/obj/type_registry.h>
#include <kernel/sched/task.h>
#include <kernel/sched/task_construction.h>
#include <kernel/sched/thread.h>
#include <kernel/testing/testing.h>
#include <sys.h>

#include <ktl/ref>
#include <ktl/string_view>
#include <ktl/vector>

using namespace kernel::sched;
using namespace kernel::obj;

KTEST_MODULE_WITH_INIT("sched/task", sched_task_init);

static void sched_task_init() {
    Thread::register_type(g_type_registry).expect("thread type registration failed");
    Task::register_type(g_type_registry).expect("task type registration failed");
    Event::register_type(g_type_registry).expect("event type registration failed");
}

// The kernel task is a singleton object that owns a handle table.
KTEST_CASE(sched_task_kernel_task_singleton_and_handles) {
    auto a = kernel_task();
    auto b = kernel_task();
    KTEST_REQUIRE_TRUE(static_cast<bool>(a));
    KTEST_EXPECT_ALL(a == b, a->type_id() == type_ids::TASK);

    size_t before = a->handles().count();
    KTEST_UNWRAP(id, a->handles().emplace<Event>(RIGHT_READ | RIGHT_SIGNAL));
    KTEST_EXPECT_EQUAL(a->handles().count(), before + 1);
    KTEST_EXPECT_TRUE(a->handles().close(id).is_ok());
    KTEST_EXPECT_EQUAL(a->handles().count(), before);
}

// Thread membership: add, snapshot, remove, and remove-absent over one task.
KTEST_CASE(sched_task_thread_membership) {
    auto task = ktl::make_ref<Task>();
    auto t1   = ktl::make_ref<Thread>(task);
    auto t2   = ktl::make_ref<Thread>(task);
    KTEST_REQUIRE_TRUE(task->add_thread(t1).is_ok());
    KTEST_REQUIRE_TRUE(task->add_thread(t2).is_ok());
    KTEST_EXPECT_EQUAL(task->thread_count(), 2u);

    ktl::vector<ktl::ref<Thread>> snap;
    KTEST_REQUIRE_TRUE(task->snapshot_threads(snap));
    KTEST_EXPECT_EQUAL(snap.size(), 2u);

    task->remove_thread(t1->id());
    KTEST_EXPECT_EQUAL(task->thread_count(), 1u);
    KTEST_EXPECT_EQUAL(snap.size(), 2u);  // snapshot is a copy, not a view
    task->remove_thread(t1->id());        // removing an absent id is a no-op
    KTEST_EXPECT_EQUAL(task->thread_count(), 1u);
    task->remove_thread(t2->id());
}

KTEST_CASE(sched_task_rejects_foreign_thread) {
    auto owner = ktl::make_ref<Task>();
    auto other = ktl::make_ref<Task>();
    KTEST_REQUIRE_TRUE(owner && other);
    auto thread = ktl::make_ref<Thread>(owner);
    KTEST_REQUIRE_TRUE(static_cast<bool>(thread));
    KTEST_EXPECT_ERR(other->add_thread(thread), ktl::errc::invalid_operation);
    KTEST_EXPECT_ERR(owner->add_thread({}), ktl::errc::null_argument);
    KTEST_EXPECT_ALL(owner->thread_count() == 0, other->thread_count() == 0, thread->owner() == owner);
}

KTEST_CASE(sched_task_exit_closes_thread_creation_and_preserves_first_cause) {
    auto task   = ktl::make_ref<Task>();
    auto thread = ktl::make_ref<Thread>(task);
    KTEST_EXPECT_TRUE(task->state() == task_state::NEW);
    task->set_state(task_state::RUNNING);
    KTEST_REQUIRE_TRUE(task->add_thread(thread).is_ok());
    task->record_exit(abi::syscall::TASK_EXIT_FAULTED, 0x80000001u);
    task->record_exit(abi::syscall::TASK_EXIT_KILLED, 0);
    KTEST_EXPECT_EQUAL(task->exit_code(), (abi::syscall::TASK_EXIT_FAULTED << 32) | 0x80000001ull);
    KTEST_EXPECT_ERR(task->add_thread(ktl::make_ref<Thread>(task)), ktl::errc::invalid_operation);
    KTEST_EXPECT_EQUAL(task->thread_count(), 1u);
    task->remove_thread(thread->id());
}

// Feed the actual packed result through the CRT. Dispatch and rights checks run in QEMU.
static uint64_t status_reply;
uint64_t sys_task_status(uint64_t handle) {
    KTEST_EXPECT_EQUAL(handle, uint64_t{17});
    return status_reply;
}

KTEST_CASE(sched_task_structured_results) {
    const SysTaskResult cases[] = {{ABI_TASK_EXIT_EXITED, 0},
                                   {ABI_TASK_EXIT_EXITED, UINT32_MAX},
                                   {ABI_TASK_EXIT_KILLED, 0},
                                   {ABI_TASK_EXIT_FAULTED, 0x80000001u}};
    for (const auto& expected : cases) {
        Task task;
        task.record_exit(expected.cause, expected.status);
        task.record_exit(ABI_TASK_EXIT_FAULTED, 1);
        status_reply = task.exit_code();
        SysTaskResult result{};
        KTEST_EXPECT_EQUAL(sys_task_result(17, &result), uint64_t{0});
        KTEST_EXPECT_EQUAL(result.cause, expected.cause);
        KTEST_EXPECT_EQUAL(result.status, expected.status);
    }
    SysTaskResult previous{ABI_TASK_EXIT_EXITED, 42};
    status_reply = static_cast<uint64_t>(ktl::errc::rights_violation);
    KTEST_EXPECT_EQUAL(sys_task_result(17, &previous), status_reply);
    KTEST_EXPECT_ALL(previous.cause == ABI_TASK_EXIT_EXITED, previous.status == 42);
}

KTEST_CASE(sched_task_ipc_slots_exhaust_and_reuse_per_task) {
    Task first, other;
    for (size_t i = 0; i < IPC_BUFFER_MAX_SLOTS; ++i) {
        auto slot = first.acquire_ipc_slot();
        KTEST_REQUIRE_TRUE(slot.has_value());
        KTEST_EXPECT_EQUAL(*slot, i);
    }
    KTEST_EXPECT_FALSE(first.acquire_ipc_slot().has_value());
    KTEST_EXPECT_EQUAL(other.acquire_ipc_slot().value(), 0u);
    first.release_ipc_slot(IPC_BUFFER_MAX_SLOTS - 1);
    first.release_ipc_slot(0);
    KTEST_EXPECT_EQUAL(first.acquire_ipc_slot().value(), 0u);
    KTEST_EXPECT_EQUAL(first.acquire_ipc_slot().value(), IPC_BUFFER_MAX_SLOTS - 1);
    KTEST_EXPECT_FALSE(first.acquire_ipc_slot().has_value());
}

KTEST_CASE(sched_task_owns_and_bounds_loader_name) {
    Task task;
    char name[80];
    for (auto& c : name) { c = 'a'; }
    name[sizeof(name) - 1] = 0;
    task.set_owned_name(name);
    name[0] = 'b';
    KTEST_EXPECT_EQUAL(ktl::string_view(task.name()).size(), 63u);
    KTEST_EXPECT_EQUAL(task.name()[0], 'a');
    task.set_owned_name("init");
    KTEST_EXPECT_TRUE(ktl::string_view(task.name()) == "init");
    task.set_owned_name(nullptr);
    KTEST_EXPECT_TRUE(ktl::string_view(task.name()).empty());
}

KTEST_CASE(sched_task_bootstrap_mailbox_pins_peer_until_teardown) {
    Channel::register_type(g_type_registry).expect("channel registration failed");
    auto task = ktl::make_ref<Task>();
    KTEST_UNWRAP(pair, Channel::create());
    KTEST_EXPECT_FALSE(task->owner_handle().is_valid());
    auto parent = kernel_task();
    KTEST_UNWRAP(id, parent->handles().insert(task, RIGHT_READ));
    task->set_owner_handle(id);
    KTEST_UNWRAP(child, parent->handles().get<Task>(task->owner_handle(), RIGHT_READ));
    KTEST_EXPECT_TRUE(child == task);
    task->set_mailbox(ktl::move(pair.second));
    KTEST_REQUIRE_TRUE(static_cast<bool>(task->mailbox()));
    KTEST_EXPECT_TRUE((pair.first->signals() & Channel::SIGNAL_PEER_CLOSED) == 0);
    task->set_mailbox({});
    KTEST_EXPECT_TRUE((pair.first->signals() & Channel::SIGNAL_PEER_CLOSED) != 0);
    KTEST_EXPECT_TRUE(parent->handles().close(task->owner_handle()).is_ok());
}

KTEST_CASE(sched_task_factory_authority_bound_to_owner) {
    TaskFactory::register_type(g_type_registry).expect("task factory registration failed");
    ThreadFactory::register_type(g_type_registry).expect("thread factory registration failed");
    Task owner, other;
    KTEST_UNWRAP(task_factory, owner.handles().emplace<TaskFactory>(RIGHT_WRITE | RIGHT_DUPLICATE));
    KTEST_UNWRAP(thread_factory, owner.handles().emplace<ThreadFactory>(RIGHT_WRITE, owner.id()));
    KTEST_EXPECT_ERR(owner.handles().get<ThreadFactory>(task_factory), ktl::errc::wrong_type);
    KTEST_UNWRAP(factory, owner.handles().get<ThreadFactory>(thread_factory, RIGHT_WRITE));
    KTEST_EXPECT_TRUE(factory->permits(owner.id()));
    KTEST_EXPECT_FALSE(factory->permits(other.id()));
}
