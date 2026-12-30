#include <abi/entitlement.h>
#include <kernel/mm/physmap.h>
#include <kernel/obj/entitlement.h>
#include <kernel/obj/port.h>
#include <kernel/sched/task_construction.h>
#include <kernel/testing/spawn.h>
#include <kernel/testing/testing.h>
#include <kernel/time.h>

#include "../../syscalls/internal.h"

using namespace kernel::obj;
using namespace kernel::sched;
using namespace kernel::syscalls;
namespace mm = kernel::mm;

KTEST_MODULE("kernel/entitlement");

namespace {
constexpr abi_entitlement_rule CAMERA{6, "camera", 0, {}};

// Exit with the result of GET(SELF(), 0, 0) from the very first userspace instructions.
// clang-format off
#if defined(ARCH_X86_64)
constexpr uint8_t CHECK_PROFILE[] = {
    0xb8, ABI_SYS_ENTITLEMENT, 0, 0, 0, 0xbf, ABI_ENTITLEMENT_SELF, 0, 0, 0, 0x0f, 0x05,
    0x48, 0x89, 0xc6,              // mov rsi, rax
    0x31, 0xd2, 0x45, 0x31, 0xd2,  // zero index and output offset
    0xb8, ABI_SYS_ENTITLEMENT, 0, 0, 0, 0xbf, ABI_ENTITLEMENT_GET, 0, 0, 0, 0x0f, 0x05,
    0x89, 0xc7, 0xb8, ABI_SYS_EXIT, 0, 0, 0, 0x0f, 0x05};
#elif defined(ARCH_RISCV64)
constexpr uint32_t CHECK_PROFILE[] = {
    (ABI_SYS_ENTITLEMENT << 20) | 0x893, (ABI_ENTITLEMENT_SELF << 20) | 0x513, 0x73,
    0x00050593, 0x613, 0x693,  // mv a1, a0; li a2, 0; li a3, 0
    (ABI_SYS_ENTITLEMENT << 20) | 0x893, (ABI_ENTITLEMENT_GET << 20) | 0x513, 0x73,
    (ABI_SYS_EXIT << 20) | 0x893, 0x73};
#endif
// clang-format on

void launch_with_profile(bool supply) {
    mm::vm_aspace space;
    KTEST_REQUIRE(space.init());
    KTEST_UNWRAP(buffer, ipc_buffer::create(space, 1, 0));
    auto task   = ktl::make_ref<Task>();
    auto thread = ktl::make_ref<Thread>(task);
    KTEST_REQUIRE(task && thread);
    thread->set_ipc(buffer);
    auto& table = task->handles();
    KTEST_UNWRAP(factory, table.emplace<TaskFactory>(RIGHT_WRITE));
    auto cap     = pack_handle(factory);
    auto profile = ktl::make_ref<EntitlementSet>();
    KTEST_REQUIRE(profile && profile->declare(task->id(), CAMERA, true));
    KTEST_UNWRAP(principal, table.insert(profile, RIGHT_TRANSFER));
    KTEST_UNWRAP(read_only, table.insert(profile, RIGHT_READ));
    KTEST_EXPECT_EQUAL(sys_task_build_set(*thread, cap, pack_handle(principal)), errc_of(ktl::errc::invalid_operation));
    buffer.range(0, 5).unwrap().write("probe", 5);
    KTEST_REQUIRE_EQUAL(sys_task_build_create(*thread, cap, 0, 5), 0ull);
    KTEST_EXPECT_EQUAL(sys_task_build_set(*thread, cap, pack_handle(read_only)), errc_of(ktl::errc::rights_violation));
    KTEST_EXPECT_EQUAL(sys_task_build_set(*thread, pack_handle(principal), cap), errc_of(ktl::errc::wrong_type));
    if (supply) {
        KTEST_REQUIRE_EQUAL(sys_task_build_set(*thread, cap, pack_handle(principal)), 0ull);
        KTEST_EXPECT_ERR(profile->declare(task->id(), CAMERA, true), ktl::errc::invalid_operation);
        KTEST_EXPECT_EQUAL(sys_task_build_set(*thread, cap, pack_handle(principal)),
                           errc_of(ktl::errc::invalid_operation));
    }
    KTEST_REQUIRE(table.close(read_only));
    KTEST_REQUIRE(table.close(principal));
    profile.reset();

    auto source = mm::create_anonymous_vmo(1);
    KTEST_REQUIRE(source && source->commit(0, 1));
    KTEST_REQUIRE_VALUE(frame, source->resident_frame(0));
    mm::copy_to_frame(frame, 0, CHECK_PROFILE, sizeof(CHECK_PROFILE));
    auto& build = *thread->construction();
    KTEST_REQUIRE(build.map(*source, 0, 0x400000, 4096, mm::vm_prot::READ | mm::vm_prot::EXECUTE));
    mm::zero_frame(frame);
    KTEST_REQUIRE(build.map(*source, 0, 0x800000, 4096, mm::vm_prot::READ | mm::vm_prot::WRITE));
    KTEST_REQUIRE_EQUAL(sys_task_build_start(*thread, cap, 0x400000, 0x801000, 0), 0ull);
    uint64_t handles[2];
    buffer.range(0, sizeof(handles)).unwrap().read(handles, sizeof(handles));
    KTEST_UNWRAP(child, table.get<Task>(unpack_handle(handles[0])));
    KTEST_REQUIRE(child->wait_signals_deadline(Task::SIGNAL_TERMINATED, kernel::time::now() + 2000));
    KTEST_EXPECT_EQUAL(child->exit_code(), (ABI_TASK_EXIT_EXITED << 32) | (supply ? 1ull : 0ull));
    table.clear();
}

}  // namespace

KTEST_CASE(entitlement_first_instruction_observes_only_bound_profile) {
    auto sets   = g_type_registry.live_count(EntitlementSet::TYPE_ID);
    auto grants = g_type_registry.live_count(Grant::TYPE_ID);
    launch_with_profile(false);
    launch_with_profile(true);
    KTEST_YIELD_UNTIL(g_type_registry.live_count(EntitlementSet::TYPE_ID) == sets);
    KTEST_EXPECT_EQUAL(g_type_registry.live_count(Grant::TYPE_ID), grants);
}

KTEST_CASE(entitlement_revoke_wakes_port_and_teardown_unlinks_watch) {
    auto baseline = g_type_registry.live_count(Grant::TYPE_ID);
    auto port     = ktl::make_ref<Port>();
    KTEST_REQUIRE(port);
    {
        KTEST_UNWRAP(source, Grant::create(1, CAMERA));
        KTEST_UNWRAP(leaf, Grant::create(2, CAMERA, source));
        EntitlementSet sender;
        KTEST_REQUIRE(sender.declare(3, CAMERA, false));
        KTEST_REQUIRE(sender.add(leaf));
        KTEST_REQUIRE(sender.seal());
        {
            KTEST_UNWRAP(child, EntitlementSet::inherit(sender));
            KTEST_REQUIRE(child->declare(4, CAMERA, true));
            KTEST_REQUIRE(child->watch(*port, 42));
            auto revoke = [&] {
                sleep_ticks(2);
                source->revoke();
            };
            KTEST_UNWRAP(worker, kernel::testing::spawn_fn("revoke", revoke));
            auto got = port->wait_signals_deadline(Port::SIGNAL_READABLE, kernel::time::now() + 500);
            (void)worker->wait_signals(Thread::SIGNAL_TERMINATED);
            KTEST_REQUIRE(got & Port::SIGNAL_READABLE);
            Port::Packet packet;
            KTEST_REQUIRE(port->dequeue(packet));
            KTEST_EXPECT_ALL(packet.key == 42, packet.signals == ABI_ENTITLEMENT_SIGNAL_CHANGED);
            auto info = ktl::make_ref<abi_entitlement_info>();
            KTEST_REQUIRE(info);
            KTEST_EXPECT_FALSE(child->inspect(0, *info));
        }
        // A port binding may outlast its subject. No dangling fanout entry or grant ownership.
        leaf->revoke();
        Port::Packet packet;
        KTEST_EXPECT_FALSE(port->dequeue(packet));
    }
    KTEST_EXPECT_EQUAL(g_type_registry.live_count(Grant::TYPE_ID), baseline);
    KTEST_EXPECT_EQUAL(port->unbind(42), 1u);
}

KTEST_CASE(entitlement_concurrent_add_and_revoke_fail_closed) {
    EntitlementSet set;
    KTEST_REQUIRE(set.declare(1, CAMERA, false));
    KTEST_REQUIRE(set.seal());
    constexpr uint32_t ROUNDS = 64;
    ktl::ref<Grant> current_grant;
    auto info = ktl::make_ref<abi_entitlement_info>();
    KTEST_REQUIRE(info);
    ktl::atomic<uint32_t> ready{0}, done{0};
    auto revoke = [&] {
        for (uint32_t i = 1; i <= ROUNDS; ++i) {
            while (ready.load() != i) { yield(); }
            current_grant->revoke();
            done.store(i);
        }
    };
    KTEST_UNWRAP(worker, kernel::testing::spawn_fn("grant-race", revoke));
    for (uint32_t i = 1; i <= ROUNDS; ++i) {
        KTEST_UNWRAP(source, Grant::create(2, CAMERA));
        current_grant = ktl::move(source);
        ready.store(i);
        if ((i & 1) == 0) { yield(); }
        auto added = set.add(current_grant);
        KTEST_EXPECT(added.is_ok() || added.unwrap_err() == ktl::errc::rights_violation);
        KTEST_YIELD_UNTIL(done.load() == i);
        KTEST_EXPECT_FALSE(set.inspect(0, *info));
    }
    (void)worker->wait_signals(Thread::SIGNAL_TERMINATED);
}
