#include <kernel/testing/ipc_buffer.h>

#include "channel_context_cases.h"

using namespace kernel::testing::channel_context;
using kernel::testing::IpcBufferFixture;

KTEST_MODULE_WITH_INIT("syscalls/channel_context", init_objects);

static void init_objects() { obj_init(); }

KTEST_CASE(syscall_channel_attribution_follows_the_writer_after_transfer) {
    IpcBufferFixture a, b, c;
    moved_endpoint(a.buffer, b.buffer, c.buffer);
}

KTEST_CASE(syscall_channel_queued_and_held_contexts_observe_revocation) {
    IpcBufferFixture a, b;
    queued_revoke(a.buffer, b.buffer);
}

KTEST_CASE(syscall_channel_failed_send_truncation_and_unread_teardown) {
    IpcBufferFixture a, b;
    dropped_messages(a.buffer, b.buffer);
}

KTEST_CASE(syscall_channel_context_disjoint_checked_ranges_before_dequeue) {
    IpcBufferFixture a, b;
    auto sender  = client(a.buffer);
    auto service = client(b.buffer);
    auto line    = connect(*sender, *service);
    auto& table  = service->owner()->handles();
    auto count   = table.count();
    put(*sender, 0, 123ull);
    KTEST_REQUIRE_EQUAL(sys_channel_send(*sender, line.send, 0, 8, 0, 0), 0ull);
    auto receive = [&](uint64_t bytes, uint64_t handles, uint64_t context) {
        return sys_channel_recv(*service, line.receive, bytes, 8, handles, 1, context);
    };
    auto bounds  = errc_of(ktl::errc::out_of_range);
    auto invalid = errc_of(ktl::errc::invalid_operation);
    KTEST_EXPECT_EQUAL(receive(0, CARGO, UINT64_MAX), bounds);
    KTEST_EXPECT_EQUAL(receive(UINT64_MAX, CARGO, CONTEXT), bounds);
    KTEST_EXPECT_EQUAL(receive(0, UINT64_MAX, CONTEXT), bounds);
    KTEST_EXPECT_EQUAL(receive(0, CARGO, 7), invalid);
    KTEST_EXPECT_EQUAL(receive(0, CARGO, CARGO - 15), invalid);
    KTEST_EXPECT_EQUAL(receive(8, 12, CONTEXT), invalid);
    KTEST_EXPECT_EQUAL(sys_channel_recv(*service, line.receive, 0, 8, 0, 5, CONTEXT), bounds);
    KTEST_EXPECT_EQUAL(table.count(), count);
    constexpr uint64_t split = IpcBufferFixture::PAGE - 8;
    KTEST_REQUIRE_EQUAL(receive(0, 8, split), 8ull);
    auto context = get<abi_sender_context>(*service, split);
    KTEST_EXPECT_EQUAL(get<uint64_t>(*service, 0), 123ull);
    KTEST_EXPECT_EQUAL(context.task_id, sender->owner()->id());
    KTEST_EXPECT_EQUAL(inspect(*service, context.entitlements), 0ull);
    KTEST_REQUIRE_EQUAL(sys_handle_close(table, context.entitlements), 0ull);

    // Zero is a real context offset, not an opt-out sentinel.
    KTEST_REQUIRE_EQUAL(sys_channel_send(*sender, line.send, 0, 8, 0, 0), 0ull);
    KTEST_REQUIRE_EQUAL(receive(16, 24, 0), 8ull);
    context = get<abi_sender_context>(*service, 0);
    KTEST_EXPECT_EQUAL(context.task_id, sender->owner()->id());
    KTEST_REQUIRE_EQUAL(sys_handle_close(table, context.entitlements), 0ull);
    KTEST_EXPECT_EQUAL(table.count(), count);
}

KTEST_CASE(syscall_channel_forwarding_cannot_impersonate_even_with_original_set_as_cargo) {
    IpcBufferFixture a, b, c;
    auto profile = ktl::make_ref<EntitlementSet>();
    KTEST_REQUIRE(profile && profile->declare(1, READ, true) && profile->seal());
    auto source  = client(a.buffer, profile);
    auto proxy   = client(b.buffer);
    auto service = client(c.buffer);
    auto first   = connect(*source, *proxy);
    auto second  = connect(*proxy, *service);
    KTEST_REQUIRE_EQUAL(sys_channel_send(*source, first.send, 0, 0, 0, 0), 0ull);
    KTEST_REQUIRE_EQUAL(sys_channel_recv(*proxy, first.receive, 0, 0, 0, 0, CONTEXT), 0ull);
    auto original = get<abi_sender_context>(*proxy, CONTEXT);
    KTEST_EXPECT_EQUAL(original.task_id, source->owner()->id());
    put(*proxy, CARGO, original.entitlements);
    KTEST_REQUIRE_EQUAL(sys_channel_send(*proxy, second.send, CONTEXT, sizeof(original), CARGO, 1), 0ull);
    KTEST_REQUIRE_EQUAL(sys_channel_recv(*service, second.receive, 0, sizeof(original), CARGO, 1, CONTEXT),
                        (1ull << 32) | sizeof(original));
    auto actual    = get<abi_sender_context>(*service, CONTEXT);
    auto delivered = get<uint64_t>(*service, CARGO);
    KTEST_EXPECT_EQUAL(actual.task_id, proxy->owner()->id());
    KTEST_EXPECT_EQUAL(get<abi_sender_context>(*service, 0).task_id, source->owner()->id());
    KTEST_EXPECT_EQUAL(inspect(*service, actual.entitlements), 0ull);
    KTEST_EXPECT_EQUAL(inspect(*service, delivered), 1ull);
    KTEST_EXPECT_EQUAL(sys_object_info(service->owner()->handles(), delivered) >> 32,
                       static_cast<uint64_t>(RIGHT_READ));
}

// Omit the entitlement type from this fork's registry to force handle installation
// failure after dequeue, independently of allocator behavior.
KTEST(syscall_channel_failed_context_install_never_publishes_cargo, "syscalls/channel_context") {
    KTEST_REQUIRE(Channel::register_type(g_type_registry));
    KTEST_REQUIRE(Event::register_type(g_type_registry));
    IpcBufferFixture a, b;
    auto sender  = client(a.buffer);
    auto service = client(b.buffer);
    auto line    = connect(*sender, *service);
    auto& table  = service->owner()->handles();
    auto& escrow = kernel_task()->handles();
    auto before  = escrow.count();
    auto count   = table.count();
    auto refs    = sender->owner()->entitlements().ref_count();
    KTEST_UNWRAP(event, sender->owner()->handles().emplace<Event>(RIGHT_SIGNAL));
    put(*sender, CARGO, pack_handle(event));
    put(*sender, 0, 42ull);
    put(*service, 0, 13ull);
    put(*service, CARGO, 14ull);
    put(*service, CONTEXT, abi_sender_context{15, 16});
    KTEST_REQUIRE_EQUAL(sys_channel_send(*sender, line.send, 0, 8, CARGO, 1), 0ull);
    KTEST_EXPECT_EQUAL(sys_channel_recv(*service, line.receive, 0, 8, CARGO, 1, CONTEXT),
                       errc_of(ktl::errc::wrong_type));
    auto untouched = get<abi_sender_context>(*service, CONTEXT);
    KTEST_EXPECT_ALL(get<uint64_t>(*service, 0) == 13, get<uint64_t>(*service, CARGO) == 14, untouched.task_id == 15,
                     untouched.entitlements == 16);
    KTEST_EXPECT_ALL(escrow.count() == before, table.count() == count,
                     sender->owner()->entitlements().ref_count() == refs);
    KTEST_EXPECT_EQUAL(sys_channel_recv(*service, line.receive, 0, 8, CARGO, 1), errc_of(ktl::errc::would_block));
}

KTEST_CASE(syscall_channel_attribution_does_not_bypass_channel_rights) {
    IpcBufferFixture a;
    auto caller = client(a.buffer);
    auto& table = caller->owner()->handles();
    KTEST_REQUIRE_EQUAL(sys_channel_create(*caller, 0), 0ull);
    auto send    = get<uint64_t>(*caller, 0);
    auto receive = get<uint64_t>(*caller, 8);
    KTEST_REQUIRE(table.restrict_rights(unpack_handle(send), RIGHT_WRITE));
    KTEST_UNWRAP(event, table.emplace<Event>(RIGHT_READ));
    put(*caller, CARGO, pack_handle(event));
    KTEST_EXPECT_EQUAL(sys_channel_send(*caller, send, 0, 0, CARGO, 1), errc_of(ktl::errc::rights_violation));
    KTEST_EXPECT_TRUE(table.is_valid(event));
    KTEST_REQUIRE_EQUAL(sys_channel_send(*caller, send, 0, 0, 0, 0), 0ull);
    KTEST_EXPECT_EQUAL(sys_channel_recv(*caller, send, 0, 0, 0, 0, CONTEXT), errc_of(ktl::errc::rights_violation));
    KTEST_REQUIRE_EQUAL(sys_channel_recv(*caller, receive, 0, 0, 0, 0, CONTEXT), 0ull);
    auto context = get<abi_sender_context>(*caller, CONTEXT);
    KTEST_EXPECT_EQUAL(context.task_id, caller->owner()->id());
    KTEST_REQUIRE_EQUAL(sys_handle_close(table, context.entitlements), 0ull);
}
