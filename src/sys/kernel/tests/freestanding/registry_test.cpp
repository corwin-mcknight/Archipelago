#include <abi/message.h>
#include <kernel/obj/event.h>
#include <kernel/sched/scheduler.h>
#include <kernel/testing/user_program.h>

#include "../registry_fixture.h"

using namespace kernel::obj;
using namespace kernel::sched;
using namespace kernel::syscalls;
using namespace kernel::testing;

KTEST_MODULE("kernel/registry");

namespace {

// A real user task receives a factory or view, calls the architecture's syscall
// instruction and returns the resulting handle (or error word) over its parent channel.
uint64_t user_registry(RegistryCaller& parent, uint64_t operation, uint64_t view = 0, abi_registry_name name = {},
                       bool expect_handle = true) {
    bool create = operation == ABI_REGISTRY_CREATE;
    UserProgram program;
    program.save_ipc_base();
    program.syscall(ABI_SYS_CHANNEL_RECV, ABI_BOOTSTRAP_HANDLE, 0, 0, 0, ABI_CHANNEL_MAX_MESSAGE_HANDLES);
    program.syscall(ABI_SYS_OBJECT_WAIT, ABI_BOOTSTRAP_HANDLE,
                    ABI_CHANNEL_SIGNAL_READABLE | ABI_CHANNEL_SIGNAL_PEER_CLOSED, 0, 0, 0);
    if (create) {
        // Start the descriptor at the fourth bootstrap handle, boot init's TaskFactory.
        program.syscall(ABI_SYS_REGISTRY, ABI_REGISTRY_CREATE, 3 * sizeof(uint64_t), 0, 0, 0);
    } else {
        // Land the transferred handle directly into the request's view field.
        program.syscall(ABI_SYS_CHANNEL_RECV, ABI_BOOTSTRAP_HANDLE, 0, sizeof(abi_registry_request),
                        offsetof(abi_registry_request, view), 1);
        program.syscall(ABI_SYS_REGISTRY, ABI_REGISTRY_ACQUIRE, 0, 0, 0, 0);
    }
    program.store_result_at_ipc_base();
    program.syscall(ABI_SYS_CHANNEL_SEND, ABI_BOOTSTRAP_HANDLE, 0, sizeof(uint64_t), 0, expect_handle ? 1 : 0);
    program.syscall(ABI_SYS_EXIT);
    auto factory = create ? ktl::make_ref<TaskFactory>() : ktl::ref<TaskFactory>{};
    KTEST_UNWRAP(child, program.start("registry-test", nullptr, factory));
    KTEST_UNWRAP(mailbox, parent.table.insert(child->mailbox(), Channel::DEFAULT_RIGHTS));
    const auto& buffer = parent.thread->ipc();
    if (create) {
        // Let the child proceed once the parent has pinned the response channel.
        KTEST_REQUIRE_EQUAL(sys_channel_send(*parent.thread, pack_handle(mailbox), 0, 0, 0, 0), 0u);
    } else {
        auto copy = sys_handle_duplicate(parent.table, view, RIGHT_READ);
        KTEST_REQUIRE_TRUE(static_cast<int64_t>(copy) >= 0);
        abi_registry_request request{UINT64_MAX, 0, 0, name, {}};
        buffer.range(0, sizeof(request)).unwrap().write(&request, sizeof(request));
        buffer.range(sizeof(request), sizeof(copy)).unwrap().write(&copy, sizeof(copy));
        KTEST_REQUIRE_EQUAL(
            sys_channel_send(*parent.thread, pack_handle(mailbox), 0, sizeof(request), sizeof(request), 1), 0u);
    }
    for (int i = 0; i < 1000 && child->state() != task_state::TERMINATED; ++i) { sleep_ticks(1); }
    KTEST_REQUIRE_TRUE(child->state() == task_state::TERMINATED);
    KTEST_REQUIRE_EQUAL(child->exit_code(), 0u);
    auto received = sys_channel_recv(*parent.thread, pack_handle(mailbox), 0, sizeof(uint64_t), sizeof(uint64_t), 1);
    KTEST_REQUIRE_EQUAL(received, sizeof(uint64_t) | (uint64_t{expect_handle} << 32));
    uint64_t result;
    buffer.range(expect_handle ? sizeof(result) : 0, sizeof(result)).unwrap().read(&result, sizeof(result));
    KTEST_REQUIRE_TRUE(parent.table.close(mailbox).is_ok());
    return result;
}

}  // namespace

KTEST_CASE(registry_user_acquires_object_and_service) {
    kernel::mm::vm_aspace space;
    KTEST_REQUIRE_TRUE(space.init());
    KTEST_UNWRAP(ipc, ipc_buffer::create(space, 2, 0));
    RegistryCaller manager(ipc);
    auto root = user_registry(manager, ABI_REGISTRY_CREATE);
    auto view = manager.call(ABI_REGISTRY_NEW_VIEW, root);
    KTEST_REQUIRE_TRUE(static_cast<int64_t>(view) >= 0);
    constexpr auto OBJECT  = registry_name("org.example.signal.v1");
    constexpr auto EVENT   = registry_name("event");
    constexpr auto SERVICE = registry_name("org.example.files.v2");
    constexpr auto LOCAL   = registry_name("files");
    KTEST_UNWRAP(event, manager.table.emplace<Event>(RIGHT_DUPLICATE | RIGHT_READ | RIGHT_SIGNAL));
    KTEST_REQUIRE_EQUAL(manager.publish_object(root, OBJECT, event, RIGHT_READ), 0u);
    KTEST_REQUIRE_EQUAL(manager.call(ABI_REGISTRY_ALIAS, view, EVENT, root, OBJECT), 0u);
    auto copy = user_registry(manager, ABI_REGISTRY_ACQUIRE, view, EVENT);
    KTEST_UNWRAP(original, manager.table.get<Event>(event));
    KTEST_UNWRAP(returned, manager.table.get<Event>(unpack_handle(copy), RIGHT_READ));
    KTEST_EXPECT_TRUE(original == returned);
    KTEST_EXPECT_EQUAL(sys_object_info(manager.table, copy) >> 32, RIGHT_READ);

    KTEST_REQUIRE_EQUAL(manager.call(ABI_REGISTRY_RESERVE, root, SERVICE), 0u);
    KTEST_REQUIRE_EQUAL(manager.call(ABI_REGISTRY_ALIAS, view, LOCAL, root, SERVICE), 0u);
    KTEST_EXPECT_EQUAL(user_registry(manager, ABI_REGISTRY_ACQUIRE, view, SERVICE, false),
                       static_cast<uint64_t>(ABI_ERR_NOT_FOUND));
    KTEST_EXPECT_EQUAL(user_registry(manager, ABI_REGISTRY_ACQUIRE, view, LOCAL, false),
                       static_cast<uint64_t>(ABI_ERR_UNAVAILABLE));

    auto& thread = *manager.thread;
    KTEST_REQUIRE_EQUAL(sys_channel_create(thread, 0), 0u);
    uint64_t pair[2];
    ipc.range(0, sizeof(pair)).unwrap().read(pair, sizeof(pair));
    KTEST_REQUIRE_EQUAL(manager.call(ABI_REGISTRY_PUBLISH_SERVICE, root, SERVICE, pair[0]), 0u);
    auto client = user_registry(manager, ABI_REGISTRY_ACQUIRE, view, LOCAL);
    auto offer  = sys_channel_recv(thread, pair[1], 0, 256, 256, 1);
    KTEST_REQUIRE_EQUAL(offer, (1ull << 32) | (sizeof(abi_message_header) + SERVICE.size));
    abi_message_header header;
    ipc.range(0, sizeof(header)).unwrap().read(&header, sizeof(header));
    KTEST_EXPECT_ALL(header.opcode == ABI_COORD_OP_CONNECTION, header.status == 0, header.txid == 0);
    char name[SERVICE.size];
    ipc.range(sizeof(header), sizeof(name)).unwrap().read(name, sizeof(name));
    KTEST_EXPECT_TRUE(__builtin_memcmp(name, SERVICE.bytes, sizeof(name)) == 0);
    uint64_t server;
    ipc.range(256, sizeof(server)).unwrap().read(&server, sizeof(server));
    KTEST_REQUIRE_EQUAL(sys_channel_send(thread, client, sizeof(header), sizeof(name), 0, 0), 0u);
    KTEST_REQUIRE_EQUAL(sys_channel_recv(thread, server, 0, sizeof(name), 0, 0), sizeof(name));
    ipc.range(0, sizeof(name)).unwrap().read(name, sizeof(name));
    KTEST_EXPECT_TRUE(__builtin_memcmp(name, SERVICE.bytes, sizeof(name)) == 0);
    KTEST_REQUIRE_EQUAL(sys_handle_close(manager.table, server), 0u);
    KTEST_EXPECT_EQUAL(sys_channel_recv(thread, client, 0, 0, 0, 0), errc_of(ktl::errc::peer_closed));
}
