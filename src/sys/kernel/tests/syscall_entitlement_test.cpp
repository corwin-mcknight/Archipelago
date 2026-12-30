#include <abi/entitlement.h>
#include <kernel/obj/entitlement.h>
#include <kernel/obj/port.h>
#include <kernel/sched/task_construction.h>
#include <kernel/testing/ipc_buffer.h>
#include <kernel/testing/testing.h>

#include "../syscalls/internal.h"

using namespace kernel::obj;
using namespace kernel::sched;
using namespace kernel::syscalls;

KTEST_MODULE_WITH_INIT("syscalls/entitlement", init_objects);

static void init_objects() { obj_init(); }

namespace {

struct Client {
    kernel::testing::IpcBufferFixture memory;
    ktl::ref<Task> task;
    Thread thread;
    HandleTable& table;

    explicit Client(ktl::ref<EntitlementSet> set = {})
        : task(ktl::make_ref<Task>(ktl::move(set))), thread(task), table(task->handles()) {
        thread.set_ipc(memory.buffer);
    }

    uint64_t call(uint64_t op, uint64_t a = 0, uint64_t b = 0, uint64_t c = 0) {
        return sys_entitlement(thread, op, a, b, c);
    }

    uint64_t admin() {
        auto factory = ktl::make_ref<TaskFactory>();
        task->set_boot_factory(factory->id());
        KTEST_UNWRAP(cap, table.insert(factory, RIGHT_WRITE));
        uint64_t result = call(ABI_ENTITLEMENT_ADMIN_CREATE, pack_handle(cap));
        KTEST_REQUIRE(static_cast<int64_t>(result) >= 0);
        return result;
    }

    void stage(const abi_entitlement_rule& rule) {
        memory.buffer.range(0, sizeof(rule)).unwrap().write(&rule, sizeof(rule));
    }
};

constexpr uint64_t DENIED  = static_cast<uint64_t>(ktl::errc::rights_violation);
constexpr uint64_t BOUNDS  = static_cast<uint64_t>(ktl::errc::out_of_range);
constexpr uint64_t INVALID = static_cast<uint64_t>(ktl::errc::invalid_operation);
constexpr uint64_t MISSING = static_cast<uint64_t>(ktl::errc::handle_invalid);
constexpr uint64_t WRONG   = static_cast<uint64_t>(ktl::errc::wrong_type);
constexpr uint64_t AT      = KERNEL_MINIMUM_PAGE_SIZE - 32;

}  // namespace

KTEST_CASE(entitlement_boot_mint_cannot_follow_moved_factory) {
    Client init, loader;
    auto factory = ktl::make_ref<TaskFactory>();
    init.task->set_boot_factory(factory->id());
    KTEST_UNWRAP(cap, init.table.insert(factory, RIGHT_WRITE));
    KTEST_UNWRAP(bare, init.table.insert(factory, 0));
    KTEST_UNWRAP(other, init.table.emplace<TaskFactory>(RIGHT_WRITE));
    KTEST_EXPECT_EQUAL(init.call(ABI_ENTITLEMENT_ADMIN_CREATE, pack_handle(bare)), DENIED);
    KTEST_EXPECT_EQUAL(init.call(ABI_ENTITLEMENT_ADMIN_CREATE, pack_handle(other)), DENIED);
    auto admin = init.call(ABI_ENTITLEMENT_ADMIN_CREATE, pack_handle(cap));
    KTEST_REQUIRE(init.table.get<GrantAdmin>(unpack_handle(admin), GrantAdmin::DEFAULT_RIGHTS));
    KTEST_UNWRAP(moved, init.table.take(cap));
    KTEST_UNWRAP(handed, loader.table.insert(ktl::move(moved.object), moved.rights));
    KTEST_EXPECT_EQUAL(loader.call(ABI_ENTITLEMENT_ADMIN_CREATE, pack_handle(handed)), DENIED);
    KTEST_EXPECT_EQUAL(init.call(ABI_ENTITLEMENT_ADMIN_CREATE, pack_handle(cap)), MISSING);
    KTEST_EXPECT_EQUAL(init.call(ABI_ENTITLEMENT_ADMIN_CREATE, admin), WRONG);
    KTEST_EXPECT_EQUAL(init.call(UINT64_MAX), INVALID);
}

KTEST_CASE(entitlement_ordinary_admin_and_inspector_have_no_mint_authority) {
    Client client;
    auto admin = client.admin();
    KTEST_UNWRAP(narrow, client.table.duplicate(unpack_handle(admin), RIGHT_READ));
    uint64_t restricted = pack_handle(narrow);
    KTEST_EXPECT_EQUAL(client.call(ABI_ENTITLEMENT_CREATE, restricted, ABI_ENTITLEMENT_INDEPENDENT), DENIED);
    KTEST_EXPECT_EQUAL(client.call(ABI_GRANT_CREATE, restricted), DENIED);
    KTEST_EXPECT_EQUAL(client.call(ABI_ENTITLEMENT_CREATE, restricted, UINT64_MAX - 1), MISSING);
    KTEST_EXPECT_EQUAL(client.call(ABI_ENTITLEMENT_CREATE, admin, UINT64_MAX), MISSING);
    KTEST_EXPECT_EQUAL(client.call(ABI_ENTITLEMENT_CREATE, restricted, admin), WRONG);
    auto self = client.call(ABI_ENTITLEMENT_SELF);
    KTEST_EXPECT_EQUAL(sys_object_info(client.table, self) >> 32, static_cast<uint64_t>(RIGHT_READ));
    KTEST_EXPECT_EQUAL(client.call(ABI_ENTITLEMENT_GET, self, 0, AT), 0ull);
    KTEST_EXPECT_EQUAL(client.call(ABI_ENTITLEMENT_DECLARE, self, 0, 1), DENIED);
    auto ordinary = client.call(ABI_ENTITLEMENT_CREATE, restricted, self);
    KTEST_REQUIRE(client.table.get<EntitlementSet>(unpack_handle(ordinary)));
    client.stage({4, "read", 0, {}});
    KTEST_EXPECT_EQUAL(client.call(ABI_ENTITLEMENT_DECLARE, ordinary, 0, 1), DENIED);
    KTEST_EXPECT_EQUAL(client.call(ABI_ENTITLEMENT_DECLARE, ordinary, 0, 0), 0ull);
    auto root = client.call(ABI_GRANT_CREATE, admin);
    KTEST_EXPECT_EQUAL(client.call(ABI_ENTITLEMENT_ADD, ordinary, root), DENIED);
    KTEST_EXPECT_EQUAL(client.call(ABI_ENTITLEMENT_CREATE, restricted, ordinary), INVALID);
    KTEST_EXPECT_EQUAL(client.call(ABI_ENTITLEMENT_CREATE, self, self), WRONG);
}

KTEST_CASE(entitlement_explicit_grant_rights_and_local_release) {
    Client manager;
    uint64_t admin = manager.admin();
    auto set       = manager.call(ABI_ENTITLEMENT_CREATE, admin, ABI_ENTITLEMENT_INDEPENDENT);
    manager.stage({4, "read", 0, {}});
    KTEST_REQUIRE_EQUAL(manager.call(ABI_ENTITLEMENT_DECLARE, set, 0, 0), 0ull);
    KTEST_UNWRAP(profile, manager.table.get<EntitlementSet>(unpack_handle(set)));
    KTEST_REQUIRE(profile->seal());
    Client user(profile);
    auto self = user.call(ABI_ENTITLEMENT_SELF);
    auto root = manager.call(ABI_GRANT_CREATE, admin);
    manager.stage({4, "read", 1, {{6, "/notes"}}});
    auto leaf = manager.call(ABI_GRANT_DERIVE, root);
    KTEST_UNWRAP(read, manager.table.duplicate(unpack_handle(leaf), RIGHT_READ));
    KTEST_UNWRAP(revoke, manager.table.duplicate(unpack_handle(root), RIGHT_SIGNAL));
    KTEST_UNWRAP(observer, manager.table.duplicate(unpack_handle(set), RIGHT_READ));
    KTEST_EXPECT_EQUAL(manager.call(ABI_GRANT_DERIVE, pack_handle(read)), DENIED);
    KTEST_EXPECT_EQUAL(manager.call(ABI_GRANT_REVOKE, pack_handle(read)), DENIED);
    KTEST_EXPECT_EQUAL(manager.call(ABI_ENTITLEMENT_ADD, set, pack_handle(read)), DENIED);
    KTEST_EXPECT_EQUAL(manager.call(ABI_ENTITLEMENT_GET, pack_handle(revoke), 0, AT), DENIED);
    KTEST_EXPECT_EQUAL(manager.call(ABI_ENTITLEMENT_GET, pack_handle(read), 0, AT), 1ull);
    KTEST_EXPECT_EQUAL(manager.call(ABI_ENTITLEMENT_GET, pack_handle(read), 1, AT), 0ull);
    KTEST_REQUIRE_EQUAL(manager.call(ABI_ENTITLEMENT_ADD, set, leaf), 0ull);
    KTEST_REQUIRE_EQUAL(user.call(ABI_ENTITLEMENT_GET, self, 0, AT), 1ull);
    abi_entitlement_info info;
    user.memory.buffer.range(AT, sizeof(info)).unwrap().read(&info, sizeof(info));
    KTEST_EXPECT_ALL(info.name_size == 4, info.scope_count == 1, info.scopes[0].size == 6,
                     info.sources[2].issuer_id == manager.task->id(), info.sources[2].kind == ABI_ENTITLEMENT_DERIVED);
    KTEST_EXPECT_EQUAL(manager.call(ABI_ENTITLEMENT_REMOVE, pack_handle(observer), info.grant_id), DENIED);
    KTEST_REQUIRE_EQUAL(user.call(ABI_ENTITLEMENT_REMOVE, self, info.grant_id), 0ull);
    KTEST_EXPECT_EQUAL(user.call(ABI_ENTITLEMENT_GET, self, 0, AT), 0ull);
    KTEST_REQUIRE_EQUAL(manager.call(ABI_ENTITLEMENT_ADD, set, leaf), 0ull);
    KTEST_UNWRAP(port, user.table.emplace<Port>(Port::DEFAULT_RIGHTS));
    KTEST_REQUIRE_EQUAL(user.call(ABI_ENTITLEMENT_WATCH, self, pack_handle(port), 18), 0ull);
    KTEST_REQUIRE_EQUAL(manager.call(ABI_GRANT_REVOKE, pack_handle(revoke)), 0ull);
    KTEST_UNWRAP(packets, user.table.get<Port>(port));
    Port::Packet packet;
    KTEST_REQUIRE(packets->dequeue(packet));
    KTEST_EXPECT_ALL(packet.key == 18, packet.signals == ABI_ENTITLEMENT_SIGNAL_CHANGED);
    KTEST_EXPECT_EQUAL(user.call(ABI_ENTITLEMENT_GET, self, 0, AT), 0ull);
    KTEST_EXPECT_EQUAL(manager.call(ABI_ENTITLEMENT_GET, leaf, 0, AT), 0ull);
    KTEST_EXPECT_EQUAL(manager.call(ABI_GRANT_DERIVE, root), DENIED);
    KTEST_EXPECT_EQUAL(manager.call(ABI_ENTITLEMENT_ADD, set, leaf), DENIED);
}

KTEST_CASE(entitlement_syscall_failures_do_not_install_handles_or_grants) {
    Client c;
    auto admin        = c.admin();
    auto set          = c.call(ABI_ENTITLEMENT_CREATE, admin, ABI_ENTITLEMENT_INDEPENDENT);
    const auto before = c.table.count();
    KTEST_EXPECT_EQUAL(c.call(ABI_ENTITLEMENT_DECLARE, set, 0, 2), INVALID);
    KTEST_EXPECT_EQUAL(c.call(ABI_ENTITLEMENT_DECLARE, set, 0, 1), INVALID);
    KTEST_EXPECT_EQUAL(c.call(ABI_ENTITLEMENT_DECLARE, set, UINT64_MAX, 1), BOUNDS);
    KTEST_EXPECT_EQUAL(c.call(ABI_ENTITLEMENT_GET, set, 0, UINT64_MAX), BOUNDS);
    KTEST_EXPECT_EQUAL(c.call(ABI_ENTITLEMENT_GET, admin, 0, AT), WRONG);
    KTEST_EXPECT_EQUAL(c.call(ABI_ENTITLEMENT_WATCH, set, admin, 1), WRONG);
    KTEST_EXPECT_EQUAL(c.call(ABI_ENTITLEMENT_WATCH, admin, admin, 1), WRONG);
    KTEST_EXPECT_EQUAL(c.call(ABI_ENTITLEMENT_REMOVE, admin, 1), WRONG);
    KTEST_EXPECT_EQUAL(c.call(ABI_ENTITLEMENT_ADD, admin, set), WRONG);
    KTEST_EXPECT_EQUAL(c.call(ABI_GRANT_CREATE, admin, UINT64_MAX), BOUNDS);
    KTEST_EXPECT_EQUAL(c.call(ABI_GRANT_CREATE, admin, 0), INVALID);
    KTEST_EXPECT_EQUAL(c.call(ABI_ENTITLEMENT_GET, set, 0, AT), 0ull);
    KTEST_EXPECT_EQUAL(c.table.count(), before);
}
