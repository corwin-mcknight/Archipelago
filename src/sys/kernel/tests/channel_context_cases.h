#pragma once

#include <abi/entitlement.h>
#include <kernel/obj/event.h>
#include <kernel/testing/testing.h>

#include "../syscalls/internal.h"

// Run the same sender/escrow scenarios against discontiguous hosted frames and real
// guest VM mappings. Only construction of the three thread buffers differs by tier.
namespace kernel::testing::channel_context {
using namespace obj;
using namespace sched;
using namespace syscalls;

constexpr uint64_t CARGO   = 32;
constexpr uint64_t CONTEXT = 96;
constexpr uint64_t INFO    = 2048;
constexpr abi_entitlement_rule READ{4, "read", 1, {{6, "/notes"}}};
constexpr abi_entitlement_rule CHILD{4, "read", 1, {{8, "/notes/a"}}};

inline ktl::ref<Thread> client(const ipc_buffer& buffer, ktl::ref<EntitlementSet> set = {}) {
    auto task = ktl::make_ref<Task>(ktl::move(set));
    KTEST_REQUIRE(task && task->entitlements());
    auto thread = ktl::make_ref<Thread>(task);
    KTEST_REQUIRE(thread);
    thread->set_ipc(buffer);
    return thread;
}

struct Ends {
    uint64_t send;
    uint64_t receive;
};

inline Ends connect(Thread& from, Thread& to) {
    KTEST_UNWRAP(pair, Channel::create());
    KTEST_UNWRAP(first, from.owner()->handles().insert(ktl::move(pair.first), Channel::DEFAULT_RIGHTS));
    KTEST_UNWRAP(second, to.owner()->handles().insert(ktl::move(pair.second), Channel::DEFAULT_RIGHTS));
    return {pack_handle(first), pack_handle(second)};
}

template <typename T> void put(Thread& caller, uint64_t offset, const T& value) {
    caller.ipc().range(offset, sizeof(value)).unwrap().write(&value, sizeof(value));
}

template <typename T> T get(Thread& caller, uint64_t offset) {
    T value;
    caller.ipc().range(offset, sizeof(value)).unwrap().read(&value, sizeof(value));
    return value;
}

inline uint64_t inspect(Thread& caller, uint64_t handle) {
    return sys_entitlement(caller, ABI_ENTITLEMENT_GET, handle, 0, INFO);
}

inline void moved_endpoint(const ipc_buffer& a, const ipc_buffer& b, const ipc_buffer& c) {
    auto profile = ktl::make_ref<EntitlementSet>();
    KTEST_REQUIRE(profile && profile->declare(17, READ, true) && profile->seal());
    auto first   = client(a, ktl::move(profile));
    auto next    = client(b);
    auto service = client(c);
    auto line    = connect(*first, *service);
    auto courier = connect(*first, *next);
    auto id      = first->owner()->id();
    auto& table  = service->owner()->handles();
    KTEST_UNWRAP(endpoint, table.get<Channel>(unpack_handle(line.receive)));

    // Both payloads claim the other's identity. The first send is still queued when
    // its sender hands off the endpoint, then exits before either request is served.
    put(*first, 0, next->owner()->id());
    KTEST_REQUIRE_EQUAL(sys_channel_send(*first, line.send, 0, 8, 0, 0), 0ull);
    put(*first, CARGO, line.send);
    KTEST_REQUIRE_EQUAL(sys_channel_send(*first, courier.send, 0, 0, CARGO, 1), 0ull);
    KTEST_EXPECT_EQUAL(sys_channel_send(*first, line.send, 0, 0, 0, 0), errc_of(ktl::errc::handle_invalid));
    auto count = next->owner()->handles().count();
    KTEST_REQUIRE_EQUAL(sys_channel_recv(*next, courier.receive, 0, 0, CARGO, 1), 1ull << 32);
    KTEST_EXPECT_EQUAL(next->owner()->handles().count(), count + 1);
    auto moved = get<uint64_t>(*next, CARGO);
    KTEST_EXPECT_EQUAL(first->owner().ref_count(), 1u);
    first.reset();
    KTEST_EXPECT_FALSE(endpoint->signals() & Channel::SIGNAL_PEER_CLOSED);
    put(*next, 0, id);
    KTEST_REQUIRE_EQUAL(sys_channel_send(*next, moved, 0, 8, 0, 0), 0ull);
    KTEST_REQUIRE_EQUAL(sys_handle_close(next->owner()->handles(), moved), 0ull);
    KTEST_EXPECT(endpoint->signals() & Channel::SIGNAL_PEER_CLOSED);

    KTEST_REQUIRE_EQUAL(sys_channel_recv(*service, line.receive, 0, 8, 0, 0, CONTEXT), 8ull);
    auto original = get<abi_sender_context>(*service, CONTEXT);
    KTEST_EXPECT_EQUAL(get<uint64_t>(*service, 0), next->owner()->id());
    KTEST_EXPECT_EQUAL(original.task_id, id);
    KTEST_EXPECT_EQUAL(sys_object_info(table, original.entitlements) >> 32, static_cast<uint64_t>(RIGHT_READ));
    KTEST_REQUIRE_EQUAL(inspect(*service, original.entitlements), 1ull);
    auto info = ktl::make_ref<abi_entitlement_info>();
    KTEST_REQUIRE(info);
    service->ipc().range(INFO, sizeof(*info)).unwrap().read(info.get(), sizeof(*info));
    KTEST_EXPECT_ALL(info->name_size == 4, info->scope_count == 1, info->scopes[0].size == 6);
    KTEST_EXPECT_EQUAL(sys_entitlement(*service, ABI_ENTITLEMENT_REMOVE, original.entitlements, info->grant_id, 0),
                       errc_of(ktl::errc::rights_violation));

    KTEST_REQUIRE_EQUAL(sys_channel_recv(*service, line.receive, 0, 8, 0, 0, CONTEXT), 8ull);
    auto other = get<abi_sender_context>(*service, CONTEXT);
    KTEST_EXPECT_EQUAL(get<uint64_t>(*service, 0), id);
    KTEST_EXPECT_EQUAL(other.task_id, next->owner()->id());
    KTEST_EXPECT_EQUAL(inspect(*service, other.entitlements), 0ull);
    KTEST_EXPECT_EQUAL(sys_channel_recv(*service, line.receive, 0, 8, 0, 0, CONTEXT), errc_of(ktl::errc::peer_closed));

    // The ordinary executor can attenuate only the grants of the supplied sender.
    KTEST_UNWRAP(admin, table.emplace<GrantAdmin>(RIGHT_READ));
    put(*service, 0, CHILD);
    auto launch = [&](abi_sender_context sender) {
        auto child = sys_entitlement(*service, ABI_ENTITLEMENT_CREATE, pack_handle(admin), sender.entitlements, 0);
        KTEST_REQUIRE(table.get<EntitlementSet>(unpack_handle(child)));
        auto result = sys_entitlement(*service, ABI_ENTITLEMENT_DECLARE, child, 0, 1);
        if (result == 0) {
            KTEST_REQUIRE_EQUAL(inspect(*service, child), 1ull);
            service->ipc().range(INFO, sizeof(*info)).unwrap().read(info.get(), sizeof(*info));
            KTEST_EXPECT_ALL(info->scope_count == 2, info->scopes[0].size == 6, info->scopes[1].size == 8,
                             info->sources[0].issuer_id == 17);
        }
        KTEST_REQUIRE_EQUAL(sys_handle_close(table, child), 0ull);
        KTEST_REQUIRE_EQUAL(sys_handle_close(table, sender.entitlements), 0ull);
        return result;
    };
    KTEST_EXPECT_EQUAL(launch(original), 0ull);
    KTEST_EXPECT_EQUAL(launch(other), errc_of(ktl::errc::rights_violation));
}

inline void queued_revoke(const ipc_buffer& a, const ipc_buffer& b) {
    auto profile = ktl::make_ref<EntitlementSet>();
    KTEST_UNWRAP(source, Grant::create(1, READ));
    KTEST_REQUIRE(profile && profile->declare(2, READ, false) && profile->add(source) && profile->seal());
    auto sender  = client(a, profile);
    auto service = client(b);
    auto line    = connect(*sender, *service);
    auto& table  = service->owner()->handles();
    auto& escrow = kernel_task()->handles();
    auto before  = escrow.count();
    auto handles = table.count();
    auto refs    = profile.ref_count();

    // Keep a previously delivered context alive through a grant change. The
    // second message carries the maximum number of independent capabilities.
    KTEST_REQUIRE_EQUAL(sys_channel_send(*sender, line.send, 0, 0, 0, 0), 0ull);
    KTEST_REQUIRE_EQUAL(sys_channel_recv(*service, line.receive, 0, 0, 0, 0, CONTEXT), 0ull);
    auto held = get<abi_sender_context>(*service, CONTEXT);
    KTEST_REQUIRE_EQUAL(inspect(*service, held.entitlements), 1ull);
    constexpr size_t COUNT = MessageBuffer::MAX_HANDLES;
    for (size_t i = 0; i < COUNT; ++i) {
        KTEST_UNWRAP(event, sender->owner()->handles().emplace<Event>(RIGHT_SIGNAL));
        put(*sender, CARGO + i * 8, pack_handle(event));
    }
    KTEST_REQUIRE_EQUAL(sys_channel_send(*sender, line.send, 0, 0, CARGO, COUNT), 0ull);
    KTEST_EXPECT_EQUAL(escrow.count(), before + COUNT);
    source->revoke();
    KTEST_EXPECT_EQUAL(inspect(*service, held.entitlements), 0ull);
    KTEST_REQUIRE_EQUAL(sys_channel_recv(*service, line.receive, 0, 0, CARGO, COUNT, CONTEXT), COUNT << 32);
    auto after = get<abi_sender_context>(*service, CONTEXT);
    KTEST_EXPECT_EQUAL(after.task_id, held.task_id);
    KTEST_EXPECT_NOT_EQUAL(after.entitlements, held.entitlements);
    KTEST_EXPECT_EQUAL(inspect(*service, after.entitlements), 0ull);
    KTEST_EXPECT_EQUAL(escrow.count(), before);
    KTEST_EXPECT_EQUAL(table.count(), handles + COUNT + 2);
    for (size_t i = 0; i < COUNT; ++i) {
        auto arrived = get<uint64_t>(*service, CARGO + i * 8);
        KTEST_REQUIRE(table.get<Event>(unpack_handle(arrived), RIGHT_SIGNAL));
        KTEST_REQUIRE_EQUAL(sys_handle_close(table, arrived), 0ull);
    }
    KTEST_REQUIRE_EQUAL(sys_handle_close(table, held.entitlements), 0ull);
    KTEST_REQUIRE_EQUAL(sys_handle_close(table, after.entitlements), 0ull);
    KTEST_EXPECT_EQUAL(table.count(), handles);
    KTEST_EXPECT_EQUAL(profile.ref_count(), refs);
}

inline void dropped_messages(const ipc_buffer& a, const ipc_buffer& b) {
    auto sender     = client(a);
    auto service    = client(b);
    auto line       = connect(*sender, *service);
    auto& from      = sender->owner()->handles();
    auto& to        = service->owner()->handles();
    auto& escrow    = kernel_task()->handles();
    const auto& set = sender->owner()->entitlements();
    auto refs       = set.ref_count();
    auto count      = to.count();
    auto before     = escrow.count();
    auto attach     = [&] {
        KTEST_UNWRAP(event, from.emplace<Event>(RIGHT_SIGNAL));
        put(*sender, CARGO, pack_handle(event));
        return event;
    };

    // The second take fails. The first handle was already consumed and must close.
    auto taken = attach();
    put(*sender, CARGO + 8, pack_handle(taken));
    KTEST_EXPECT_EQUAL(sys_channel_send(*sender, line.send, 0, 1, CARGO, 2), errc_of(ktl::errc::handle_invalid));
    KTEST_EXPECT_ALL(!from.is_valid(taken), escrow.count() == before, set.ref_count() == refs);
    KTEST_EXPECT_EQUAL(sys_channel_recv(*service, line.receive, 0, 1, CARGO, 1, CONTEXT),
                       errc_of(ktl::errc::would_block));

    put(*service, CONTEXT, abi_sender_context{77, 88});
    for (unsigned i = 0; i < 2; ++i) {
        attach();
        KTEST_REQUIRE_EQUAL(sys_channel_send(*sender, line.send, 0, 1, CARGO, 1), 0ull);
        KTEST_EXPECT_EQUAL(sys_channel_recv(*service, line.receive, 0, i, CARGO, 1 - i, CONTEXT),
                           errc_of(ktl::errc::truncated));
        auto unchanged = get<abi_sender_context>(*service, CONTEXT);
        KTEST_EXPECT_ALL(unchanged.task_id == 77, unchanged.entitlements == 88, to.count() == count,
                         escrow.count() == before, set.ref_count() == refs);
    }
    for (size_t i = 0; i < Channel::QUEUE_DEPTH; ++i) {
        attach();
        KTEST_REQUIRE_EQUAL(sys_channel_send(*sender, line.send, 0, 1, CARGO, 1), 0ull);
    }
    auto kept = attach();
    KTEST_EXPECT_EQUAL(sys_channel_send(*sender, line.send, 0, 1, CARGO, 1), errc_of(ktl::errc::capacity_exhausted));
    KTEST_EXPECT_EQUAL(sys_channel_send(*sender, line.send, 0, 1, 0, 0), errc_of(ktl::errc::capacity_exhausted));
    KTEST_EXPECT_ALL(from.is_valid(kept), escrow.count() == before + Channel::QUEUE_DEPTH,
                     set.ref_count() == refs + Channel::QUEUE_DEPTH);
    KTEST_REQUIRE_EQUAL(sys_handle_close(to, line.receive), 0ull);
    KTEST_EXPECT_EQUAL(sys_channel_send(*sender, line.send, 0, 1, CARGO, 1), errc_of(ktl::errc::peer_closed));
    KTEST_EXPECT_ALL(from.is_valid(kept), escrow.count() == before, set.ref_count() == refs);
}

}  // namespace kernel::testing::channel_context
