#include <abi/message.h>
#include <kernel/obj/event.h>
#include <kernel/obj/registry_view.h>
#include <kernel/synchronization/lockdep.h>
#include <kernel/testing/ipc_buffer.h>

#include "registry_fixture.h"

using namespace kernel::obj;
using namespace kernel::testing;
using namespace kernel::syscalls;
using namespace kernel::sched;

KTEST_MODULE_WITH_INIT("obj/registry", registry_init);

static void registry_init() { obj_init(); }

namespace {

constexpr uint64_t DENIED    = static_cast<uint64_t>(ABI_ERR_RIGHTS_VIOLATION);
constexpr uint64_t MISSING   = static_cast<uint64_t>(ABI_ERR_NOT_FOUND);
constexpr uint64_t DORMANT   = static_cast<uint64_t>(ABI_ERR_UNAVAILABLE);
constexpr uint64_t COLLISION = static_cast<uint64_t>(ABI_ERR_ALREADY_REGISTERED);
constexpr auto SERVICE       = registry_name("com.archipelago.files.v2");
constexpr auto LOCAL         = registry_name("com.archipelago.files");

struct Caller : IpcBufferFixture, RegistryCaller {
    Caller() : RegistryCaller(buffer) {}

    uint64_t transfer_to(Caller& recipient, HandleId handle) {
        KTEST_UNWRAP(pair, Channel::create());
        KTEST_UNWRAP(sender, table.insert(ktl::move(pair.first), Channel::DEFAULT_RIGHTS));
        KTEST_UNWRAP(receiver, recipient.table.insert(ktl::move(pair.second), Channel::DEFAULT_RIGHTS));
        uint64_t value = pack_handle(handle);
        buffer.range(0, sizeof(value)).unwrap().write(&value, sizeof(value));
        KTEST_REQUIRE_EQUAL(sys_channel_send(*thread, pack_handle(sender), 0, 0, 0, 1), 0u);
        KTEST_REQUIRE_FALSE(table.is_valid(handle));
        KTEST_REQUIRE_EQUAL(sys_channel_recv(*recipient.thread, pack_handle(receiver), 0, 0, 0, 1), 1ull << 32);
        recipient.buffer.range(0, sizeof(value)).unwrap().read(&value, sizeof(value));
        KTEST_REQUIRE_TRUE(table.close(sender).is_ok());
        KTEST_REQUIRE_TRUE(recipient.table.close(receiver).is_ok());
        return value;
    }
};

uint64_t accept(Channel& provider, HandleTable& table) {
    KTEST_UNWRAP(offer, provider.read(sizeof(abi_message_header) + SERVICE.size, 1));
    KTEST_REQUIRE_EQUAL(offer.size(), sizeof(abi_message_header) + SERVICE.size);
    KTEST_EXPECT_EQUAL(offer.sender_id(), kernel_task()->id());
    KTEST_EXPECT_TRUE(offer.sender_entitlements() == kernel_task()->entitlements());
    abi_message_header header;
    __builtin_memcpy(&header, offer.data(), sizeof(header));
    KTEST_EXPECT_ALL(header.opcode == ABI_COORD_OP_CONNECTION, header.status == 0, header.txid == 0);
    KTEST_EXPECT_TRUE(__builtin_memcmp(offer.data() + sizeof(header), SERVICE.bytes, SERVICE.size) == 0);
    HandleId ids[MessageBuffer::MAX_HANDLES];
    KTEST_REQUIRE_EQUAL(offer.detach_handles(ids), 1u);
    KTEST_UNWRAP(server, kernel_task()->handles().take(ids[0]));
    KTEST_REQUIRE_EQUAL(server.rights, Channel::DEFAULT_RIGHTS);
    KTEST_UNWRAP(id, table.insert(ktl::move(server.object), server.rights));
    return pack_handle(id);
}

}  // namespace

KTEST_CASE(registry_factory_and_descriptor_authority) {
    Caller init, loader;
    auto factory = ktl::make_ref<TaskFactory>();
    KTEST_UNWRAP(id, init.table.insert(factory, RIGHT_WRITE | RIGHT_DUPLICATE));
    KTEST_UNWRAP(copy, init.table.duplicate(id, RIGHT_WRITE));
    KTEST_UNWRAP(bare, init.table.duplicate(id, 0));
    auto foreign = init.transfer_to(loader, copy);
    KTEST_EXPECT_EQUAL(init.call(ABI_REGISTRY_CREATE, pack_handle(id)), DENIED);
    factory->enable_registry_for(init.task->id());
    KTEST_EXPECT_EQUAL(loader.call(ABI_REGISTRY_CREATE, foreign), DENIED);
    KTEST_EXPECT_EQUAL(init.call(ABI_REGISTRY_CREATE, pack_handle(bare)), DENIED);
    KTEST_EXPECT_EQUAL(sys_registry(*init.thread, ABI_REGISTRY_CREATE, UINT64_MAX), errc_of(ktl::errc::out_of_range));
    auto root = init.call(ABI_REGISTRY_CREATE, pack_handle(id));
    KTEST_REQUIRE_TRUE(static_cast<int64_t>(root) >= 0);
    KTEST_EXPECT_EQUAL(init.call(ABI_REGISTRY_CREATE, pack_handle(id)), DENIED);
    KTEST_EXPECT_EQUAL(init.call(ABI_REGISTRY_CREATE, root), errc_of(ktl::errc::wrong_type));
    KTEST_EXPECT_EQUAL(init.call(UINT64_MAX, root), errc_of(ktl::errc::invalid_operation));
    KTEST_EXPECT_EQUAL(init.call(ABI_REGISTRY_ACQUIRE, UINT64_MAX, LOCAL), errc_of(ktl::errc::handle_invalid));
    KTEST_EXPECT_EQUAL(init.call(ABI_REGISTRY_RESERVE, root), errc_of(ktl::errc::out_of_range));
    abi_registry_name oversized{};
    oversized.size = ABI_REGISTRY_NAME_MAX + 1;
    KTEST_EXPECT_EQUAL(init.call(ABI_REGISTRY_RESERVE, root, oversized), errc_of(ktl::errc::out_of_range));
    KTEST_EXPECT_EQUAL(init.call(ABI_REGISTRY_ALIAS, root, LOCAL, root, oversized), errc_of(ktl::errc::out_of_range));
    KTEST_EXPECT_EQUAL(init.call(ABI_REGISTRY_NAME_AT, root), MISSING);
    oversized.size     = ABI_REGISTRY_NAME_MAX;
    oversized.bytes[0] = static_cast<char>(0xf1);
    KTEST_REQUIRE_EQUAL(init.call(ABI_REGISTRY_RESERVE, root, oversized), 0u);
    KTEST_EXPECT_EQUAL(init.call(ABI_REGISTRY_ACQUIRE, root, oversized), DORMANT);
    ++oversized.bytes[ABI_REGISTRY_NAME_MAX - 1];
    KTEST_EXPECT_EQUAL(init.call(ABI_REGISTRY_ACQUIRE, root, oversized), MISSING);
}

KTEST_CASE(registry_alias_transfer_shared_edits_and_snapshot) {
    Caller manager, client;
    auto root           = manager.create_admin();
    constexpr auto NAME = registry_name("org.example.Signal.v1");
    auto event          = ktl::make_ref<Event>();
    KTEST_UNWRAP(id, manager.table.insert(event, RIGHT_READ | RIGHT_DUPLICATE));
    KTEST_UNWRAP(read_only, manager.table.duplicate(id, RIGHT_READ));
    KTEST_EXPECT_EQUAL(manager.publish_object(root, NAME, read_only, RIGHT_READ), DENIED);
    KTEST_EXPECT_EQUAL(manager.publish_object(root, NAME, id, RIGHT_SIGNAL), DENIED);
    KTEST_EXPECT_EQUAL(manager.publish_object(root, NAME, id, (1ull << 32) | RIGHT_READ), DENIED);
    KTEST_EXPECT_EQUAL(manager.publish_object(root, NAME, unpack_handle(root), RIGHT_READ),
                       errc_of(ktl::errc::invalid_operation));
    KTEST_UNWRAP(task, manager.table.insert(client.task, RIGHT_READ | RIGHT_DUPLICATE));
    KTEST_UNWRAP(thread, manager.table.insert(client.thread, RIGHT_READ | RIGHT_DUPLICATE));
    KTEST_EXPECT_EQUAL(manager.publish_object(root, NAME, task, RIGHT_READ), errc_of(ktl::errc::invalid_operation));
    KTEST_EXPECT_EQUAL(manager.publish_object(root, NAME, thread, RIGHT_READ), errc_of(ktl::errc::invalid_operation));
    KTEST_REQUIRE_EQUAL(manager.publish_object(root, NAME, id, RIGHT_READ), 0u);
    KTEST_EXPECT_EQUAL(manager.publish_object(root, NAME, id, RIGHT_READ), COLLISION);
    KTEST_EXPECT_EQUAL(manager.call(ABI_REGISTRY_RESERVE, root, NAME), COLLISION);
    KTEST_EXPECT_EQUAL(manager.call(ABI_REGISTRY_REMOVE, root, NAME), DENIED);
    KTEST_REQUIRE_TRUE(manager.table.close(id).is_ok());
    auto edits = manager.call(ABI_REGISTRY_NEW_VIEW, root);
    KTEST_REQUIRE_TRUE(static_cast<int64_t>(edits) >= 0);
    KTEST_EXPECT_EQUAL(manager.call(ABI_REGISTRY_RESERVE, edits, SERVICE), DENIED);
    KTEST_EXPECT_EQUAL(manager.publish_object(edits, NAME, read_only, RIGHT_READ), DENIED);
    KTEST_EXPECT_EQUAL(manager.call(ABI_REGISTRY_ALIAS, edits, LOCAL, edits, NAME), MISSING);
    KTEST_EXPECT_EQUAL(manager.call(ABI_REGISTRY_ALIAS, root, LOCAL, root, NAME), DENIED);
    constexpr auto SHORT = registry_name("a");
    auto dirty           = SHORT;
    dirty.bytes[1]       = 'X';
    KTEST_REQUIRE_EQUAL(manager.call(ABI_REGISTRY_ALIAS, edits, dirty, root, NAME), 0u);
    KTEST_EXPECT_EQUAL(manager.call(ABI_REGISTRY_ALIAS, edits, SHORT, root, NAME), COLLISION);
    KTEST_UNWRAP(read_view, manager.table.duplicate(unpack_handle(edits), RIGHT_READ));
    KTEST_EXPECT_EQUAL(manager.call(ABI_REGISTRY_ALIAS, edits, LOCAL, pack_handle(read_view), SHORT), DENIED);
    KTEST_UNWRAP(restricted, manager.table.duplicate(unpack_handle(edits), RIGHT_READ | RIGHT_DUPLICATE));
    auto restricted_copy = manager.call(ABI_REGISTRY_DERIVE, pack_handle(restricted));
    KTEST_EXPECT_EQUAL(manager.call(ABI_REGISTRY_REMOVE, restricted_copy, SHORT), DENIED);
    auto shared = manager.transfer_to(client, read_view);
    KTEST_EXPECT_EQUAL(sys_object_info(client.table, shared), (uint64_t{RIGHT_READ} << 32) | RegistryView::TYPE_ID);
    KTEST_EXPECT_EQUAL(client.call(ABI_REGISTRY_REMOVE, shared, SHORT), DENIED);
    KTEST_EXPECT_EQUAL(client.call(ABI_REGISTRY_DERIVE, shared), DENIED);
    KTEST_EXPECT_EQUAL(client.call(ABI_REGISTRY_ACQUIRE, shared, NAME), MISSING);
    KTEST_EXPECT_EQUAL(client.call(ABI_REGISTRY_ACQUIRE, shared, registry_name("A")), MISSING);
    KTEST_EXPECT_EQUAL(client.call(ABI_REGISTRY_NAME_AT, shared), 1u);
    abi_registry_request enumerated;
    client.buffer.range(Caller::OFFSET, sizeof(enumerated)).unwrap().read(&enumerated, sizeof(enumerated));
    KTEST_EXPECT_ALL(enumerated.name.size == 1, enumerated.name.bytes[0] == 'a', enumerated.name.bytes[1] == 0);
    KTEST_EXPECT_EQUAL(client.call(ABI_REGISTRY_NAME_AT, shared, {}, 1), MISSING);
    auto acquired = client.call(ABI_REGISTRY_ACQUIRE, shared, SHORT);
    KTEST_UNWRAP(original, client.table.get<Event>(unpack_handle(acquired), RIGHT_READ));
    KTEST_EXPECT_TRUE(original == event);
    KTEST_EXPECT_ERR(client.table.duplicate(unpack_handle(acquired), RIGHTS_ALL), ktl::errc::rights_violation);

    auto snapshot = manager.call(ABI_REGISTRY_DERIVE, edits);
    KTEST_REQUIRE_TRUE(static_cast<int64_t>(snapshot) >= 0);
    KTEST_REQUIRE_EQUAL(manager.call(ABI_REGISTRY_REMOVE, edits, SHORT), 0u);
    KTEST_EXPECT_EQUAL(manager.call(ABI_REGISTRY_REMOVE, edits, SHORT), MISSING);
    KTEST_EXPECT_EQUAL(client.call(ABI_REGISTRY_ACQUIRE, shared, SHORT), MISSING);
    KTEST_EXPECT_TRUE(client.table.is_valid(unpack_handle(acquired)));
    KTEST_REQUIRE_EQUAL(manager.call(ABI_REGISTRY_ALIAS, edits, LOCAL, snapshot, SHORT), 0u);
    KTEST_EXPECT_EQUAL(manager.call(ABI_REGISTRY_ACQUIRE, snapshot, LOCAL), MISSING);
    KTEST_REQUIRE_TRUE(manager.table.close(unpack_handle(root)).is_ok());
    auto fresh = client.call(ABI_REGISTRY_ACQUIRE, shared, LOCAL);
    KTEST_EXPECT_NOT_EQUAL(fresh, acquired);
    KTEST_EXPECT_EQUAL(sys_object_info(client.table, fresh), (uint64_t{RIGHT_READ} << 32) | Event::TYPE_ID);
    KTEST_EXPECT_EQUAL(sys_object_info(manager.table, manager.call(ABI_REGISTRY_ACQUIRE, snapshot, SHORT)),
                       (uint64_t{RIGHT_READ} << 32) | Event::TYPE_ID);
}

KTEST_CASE(registry_dormancy_replacement_and_connection_lifetime) {
    Caller caller;
    auto root = caller.create_admin();
    KTEST_REQUIRE_EQUAL(caller.call(ABI_REGISTRY_RESERVE, root, SERVICE), 0u);
    KTEST_EXPECT_EQUAL(caller.call(ABI_REGISTRY_RESERVE, root, SERVICE), COLLISION);
    auto view = caller.call(ABI_REGISTRY_NEW_VIEW, root);
    KTEST_REQUIRE_EQUAL(caller.call(ABI_REGISTRY_ALIAS, view, LOCAL, root, SERVICE), 0u);
    auto snapshot = caller.call(ABI_REGISTRY_DERIVE, view);
    KTEST_EXPECT_EQUAL(caller.call(ABI_REGISTRY_ACQUIRE, snapshot, SERVICE), MISSING);
    KTEST_EXPECT_EQUAL(caller.call(ABI_REGISTRY_ACQUIRE, snapshot, LOCAL), DORMANT);
    KTEST_EXPECT_EQUAL(caller.call(ABI_REGISTRY_ACQUIRE, root, LOCAL), MISSING);

    KTEST_UNWRAP(first, Channel::create());
    KTEST_UNWRAP(endpoint, caller.table.insert(ktl::move(first.first), RIGHT_WRITE | RIGHT_TRANSFER));
    KTEST_REQUIRE_EQUAL(caller.call(ABI_REGISTRY_PUBLISH_SERVICE, root, SERVICE, pack_handle(endpoint)), 0u);
    KTEST_EXPECT_FALSE(caller.table.is_valid(endpoint));
    KTEST_EXPECT_ERR(first.second->write(MessageBuffer{}), ktl::errc::invalid_operation);
    KTEST_UNWRAP(second, Channel::create());
    KTEST_UNWRAP(replacement, caller.table.insert(ktl::move(second.first), Channel::DEFAULT_RIGHTS));
    KTEST_EXPECT_EQUAL(caller.call(ABI_REGISTRY_PUBLISH_SERVICE, root, SERVICE, pack_handle(replacement)), COLLISION);
    KTEST_EXPECT_TRUE(caller.table.is_valid(replacement));
    auto client = caller.call(ABI_REGISTRY_ACQUIRE, snapshot, LOCAL);
    // Dequeuing the offer must not nest the escrow mutex under the channel
    // mutex. The provider may have to sleep until a concurrent sender releases it.
    const auto edges = kernel::synchronization::lockdep::edge_count_for_testing();
    auto server      = accept(*first.second, caller.table);
    KTEST_EXPECT_EQUAL(kernel::synchronization::lockdep::edge_count_for_testing(), edges);
    KTEST_REQUIRE_EQUAL(sys_channel_send(*caller.thread, client, 0, 0, 0, 0), 0u);
    KTEST_REQUIRE_EQUAL(caller.call(ABI_REGISTRY_REMOVE, view, LOCAL), 0u);
    first.second.reset();
    KTEST_EXPECT_EQUAL(caller.call(ABI_REGISTRY_ACQUIRE, snapshot, LOCAL), DORMANT);
    KTEST_EXPECT_EQUAL(caller.call(ABI_REGISTRY_PUBLISH_SERVICE, view, SERVICE, pack_handle(replacement)), DENIED);
    KTEST_EXPECT_EQUAL(g_type_registry.live_count(Channel::TYPE_ID), 4u);
    KTEST_EXPECT_EQUAL(sys_channel_recv(*caller.thread, server, 0, 0, 0, 0), 0u);
    KTEST_REQUIRE_TRUE(caller.table.close(unpack_handle(server)).is_ok());
    KTEST_REQUIRE_EQUAL(caller.call(ABI_REGISTRY_PUBLISH_SERVICE, root, SERVICE, pack_handle(replacement)), 0u);
    KTEST_EXPECT_EQUAL(sys_channel_send(*caller.thread, client, 0, 0, 0, 0), errc_of(ktl::errc::peer_closed));
    auto fresh = caller.call(ABI_REGISTRY_ACQUIRE, snapshot, LOCAL);
    KTEST_EXPECT_NOT_EQUAL(fresh, client);
    auto next = accept(*second.second, caller.table);
    KTEST_EXPECT_EQUAL(sys_channel_recv(*caller.thread, next, 0, 0, 0, 0), errc_of(ktl::errc::would_block));
    KTEST_REQUIRE_EQUAL(sys_channel_send(*caller.thread, fresh, 0, 0, 0, 0), 0u);
    KTEST_EXPECT_EQUAL(sys_channel_recv(*caller.thread, next, 0, 0, 0, 0), 0u);
    caller.table.clear();
    KTEST_EXPECT_TRUE((second.second->signals() & Channel::SIGNAL_PEER_CLOSED) != 0);
}

KTEST_CASE(registry_failed_publication_and_undelivered_offers_release_escrow) {
    Caller caller;
    auto root       = caller.create_admin();
    auto& escrow    = kernel_task()->handles();
    size_t baseline = escrow.count();
    KTEST_UNWRAP(pair, Channel::create());
    KTEST_UNWRAP(id, caller.table.insert(ktl::move(pair.first), Channel::DEFAULT_RIGHTS));
    KTEST_REQUIRE_TRUE(pair.second->write(MessageBuffer{}).is_ok());
    KTEST_EXPECT_EQUAL(caller.call(ABI_REGISTRY_PUBLISH_SERVICE, root, SERVICE, pack_handle(id)),
                       errc_of(ktl::errc::invalid_operation));
    KTEST_EXPECT_EQUAL(caller.call(ABI_REGISTRY_ACQUIRE, root, SERVICE), MISSING);
    KTEST_REQUIRE_EQUAL(sys_channel_recv(*caller.thread, pack_handle(id), 0, 0, 0, 0), 0u);
    KTEST_REQUIRE_EQUAL(caller.call(ABI_REGISTRY_PUBLISH_SERVICE, root, SERVICE, pack_handle(id)), 0u);
    uint64_t clients[Channel::QUEUE_DEPTH];
    for (auto& client : clients) {
        client = caller.call(ABI_REGISTRY_ACQUIRE, root, SERVICE);
        KTEST_REQUIRE_TRUE(static_cast<int64_t>(client) >= 0);
    }
    size_t full = caller.table.count();
    KTEST_EXPECT_EQUAL(caller.call(ABI_REGISTRY_ACQUIRE, root, SERVICE), errc_of(ktl::errc::capacity_exhausted));
    KTEST_EXPECT_ALL(caller.table.count() == full, escrow.count() == baseline + Channel::QUEUE_DEPTH);
    pair.second.reset();
    KTEST_EXPECT_EQUAL(escrow.count(), baseline);
    for (auto client : clients) {
        KTEST_EXPECT_EQUAL(sys_channel_recv(*caller.thread, client, 0, 0, 0, 0), errc_of(ktl::errc::peer_closed));
    }
    KTEST_UNWRAP(dead, Channel::create());
    KTEST_UNWRAP(weak, caller.table.insert(ktl::move(dead.first), RIGHT_WRITE));
    KTEST_UNWRAP(closed, caller.table.insert(ktl::move(dead.second), Channel::DEFAULT_RIGHTS));
    KTEST_EXPECT_EQUAL(caller.call(ABI_REGISTRY_PUBLISH_SERVICE, root, SERVICE, pack_handle(weak)), DENIED);
    KTEST_REQUIRE_TRUE(caller.table.close(weak).is_ok());
    KTEST_EXPECT_EQUAL(caller.call(ABI_REGISTRY_PUBLISH_SERVICE, root, SERVICE, pack_handle(closed)),
                       errc_of(ktl::errc::peer_closed));
    KTEST_EXPECT_TRUE(caller.table.is_valid(closed));
    KTEST_EXPECT_EQUAL(caller.call(ABI_REGISTRY_ACQUIRE, root, SERVICE), DORMANT);
    caller.table.clear();
    KTEST_EXPECT_EQUAL(g_type_registry.live_count(Channel::TYPE_ID), 0u);
    KTEST_EXPECT_EQUAL(g_type_registry.live_count(RegistryView::TYPE_ID), 0u);
}

KTEST_CASE(registry_provider_close_breaks_pending_offer_back_reference) {
    Caller caller;
    auto root       = caller.create_admin();
    auto& escrow    = kernel_task()->handles();
    size_t baseline = escrow.count();
    KTEST_REQUIRE_EQUAL(sys_channel_create(*caller.thread, 0), 0u);
    uint64_t pair[2];
    caller.buffer.range(0, sizeof(pair)).unwrap().read(pair, sizeof(pair));
    KTEST_REQUIRE_EQUAL(caller.call(ABI_REGISTRY_PUBLISH_SERVICE, root, SERVICE, pair[0]), 0u);
    KTEST_EXPECT_EQUAL(caller.call(ABI_REGISTRY_PUBLISH_SERVICE, root, LOCAL, pair[1]),
                       errc_of(ktl::errc::invalid_operation));
    auto client = caller.call(ABI_REGISTRY_ACQUIRE, root, SERVICE);
    // Queue the last view on the new channel before the server has accepted it.
    caller.buffer.range(0, sizeof(root)).unwrap().write(&root, sizeof(root));
    KTEST_REQUIRE_EQUAL(sys_channel_send(*caller.thread, client, 0, 0, 0, 1), 0u);
    KTEST_REQUIRE_EQUAL(sys_handle_close(caller.table, client), 0u);
    KTEST_EXPECT_EQUAL(escrow.count(), baseline + 2);
    KTEST_REQUIRE_EQUAL(sys_handle_close(caller.table, pair[1]), 0u);
    KTEST_EXPECT_ALL(escrow.count() == baseline, caller.table.count() == 0,
                     g_type_registry.live_count(Channel::TYPE_ID) == 0,
                     g_type_registry.live_count(RegistryView::TYPE_ID) == 0);
}

KTEST_CASE(registry_provider_cannot_move_into_its_own_pending_offer) {
    Caller caller;
    auto root               = caller.create_admin();
    size_t baseline         = kernel_task()->handles().count();
    constexpr bool states[] = {false, true};
    for (bool accepted : states) {
        KTEST_REQUIRE_EQUAL(sys_channel_create(*caller.thread, 0), 0u);
        uint64_t pair[2];
        caller.buffer.range(0, sizeof(pair)).unwrap().read(pair, sizeof(pair));
        KTEST_REQUIRE_EQUAL(caller.call(ABI_REGISTRY_PUBLISH_SERVICE, root, SERVICE, pair[0]), 0u);
        auto client = caller.call(ABI_REGISTRY_ACQUIRE, root, SERVICE);
        if (accepted) {
            KTEST_REQUIRE_EQUAL(sys_channel_recv(*caller.thread, pair[1], 0, 256, 256, 1),
                                (1ull << 32) | (sizeof(abi_message_header) + SERVICE.size));
        }
        caller.buffer.range(0, sizeof(uint64_t)).unwrap().write(&pair[1], sizeof(uint64_t));
        auto sent = sys_channel_send(*caller.thread, client, 0, 0, 0, 1);
        KTEST_REQUIRE_EQUAL(sent, accepted ? 0u : errc_of(ktl::errc::invalid_operation));
        if (accepted) {
            uint64_t server;
            caller.buffer.range(256, sizeof(server)).unwrap().read(&server, sizeof(server));
            KTEST_REQUIRE_EQUAL(sys_channel_recv(*caller.thread, server, 0, 0, 0, 1), 1ull << 32);
            uint64_t moved;
            caller.buffer.range(0, sizeof(moved)).unwrap().read(&moved, sizeof(moved));
            KTEST_REQUIRE_EQUAL(sys_handle_close(caller.table, moved), 0u);
            KTEST_REQUIRE_EQUAL(sys_handle_close(caller.table, server), 0u);
        }
        KTEST_EXPECT_EQUAL(caller.call(ABI_REGISTRY_ACQUIRE, root, SERVICE), DORMANT);
        KTEST_REQUIRE_EQUAL(sys_handle_close(caller.table, client), 0u);
        KTEST_EXPECT_EQUAL(kernel_task()->handles().count(), baseline);
    }
}
