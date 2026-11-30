#include <abi/message.h>
#include <abi/syscall.h>
#include <fileservice/protocol.h>
#include <kernel/obj/channel.h>
#include <kernel/obj/port.h>
#include <kernel/sched/task.h>
#include <kernel/testing/test_objects.h>
#include <kernel/testing/testing.h>
#include <sys.h>

extern "C" int files_daemon_main();
extern "C" int ram_provider_main();

namespace {
using namespace kernel::obj;
using namespace fileservice;

// Run the real daemon in the single-threaded hosted runner. Channel queues, peer closure and port
// notifications use kernel objects. The test peers advance only when the daemon has run out of work.
char ipc[2 * MESSAGE_BYTES];
HandleTable handles;
uint64_t parent, ram, archive, ram_client, boot_client, held_reply;
unsigned phase;
void (*advance_peers)();
bool fail_next_send;

uint64_t install(ktl::ref<Channel> end) {
    return pack_handle(handles.insert(ktl::move(end), Channel::DEFAULT_RIGHTS).unwrap());
}

ktl::ref<Channel> channel(uint64_t handle) { return handles.get<Channel>(unpack_handle(handle)).unwrap(); }

uint64_t move_handle(HandleTable& from, HandleTable& to, uint64_t handle) {
    auto moved = from.take(unpack_handle(handle)).unwrap();
    return pack_handle(to.insert(ktl::move(moved.object), moved.rights).unwrap());
}

struct Ends {
    uint64_t first, second;
};

Ends pair() {
    auto ends = Channel::create().unwrap();
    return {install(ktl::move(ends.first)), install(ktl::move(ends.second))};
}

void send(uint64_t end, abi_message_header header, const void* payload = nullptr, size_t length = 0,
          const uint64_t* cargo = nullptr, size_t count = 0) {
    sys_copy_out(0, &header, sizeof(header));
    if (length) { sys_copy_out(sizeof(header), payload, length); }
    if (count) { sys_copy_out(MESSAGE_BYTES, cargo, count * sizeof(uint64_t)); }
    KTEST_REQUIRE_EQUAL(sys_channel_send(end, 0, sizeof(header) + length, MESSAGE_BYTES, count), 0u);
}

uint64_t receive(uint64_t end, uint32_t opcode, uint64_t txid) {
    uint64_t got = sys_channel_recv(end, 0, MESSAGE_BYTES, MESSAGE_BYTES, 1);
    KTEST_REQUIRE_FALSE(sys_is_error(got));
    KTEST_REQUIRE_TRUE(static_cast<uint32_t>(got) >= sizeof(abi_message_header));
    abi_message_header header;
    sys_copy_in(&header, 0, sizeof(header));
    KTEST_REQUIRE_EQUAL(header.opcode, opcode);
    KTEST_REQUIRE_EQUAL(header.txid, txid);
    KTEST_REQUIRE_EQUAL(header.status, 0u);
    KTEST_REQUIRE_EQUAL(got >> 32, 1u);
    uint64_t handle;
    sys_copy_in(&handle, MESSAGE_BYTES, sizeof(handle));
    return handle;
}

uint64_t connect_client() {
    const auto ends = pair();
    send(parent, {ABI_COORD_OP_CONNECTION, 0, 0}, NAME, sizeof(NAME) - 1, &ends.second, 1);
    return ends.first;
}

void drive_daemon() {
    switch (phase++) {
        case 0:
            ram_client = connect_client();
            send(ram_client, {STAT, 0, 11});
            break;
        case 1: {
            held_reply             = receive(ram, STAT, 11);
            boot_client            = connect_client();
            const char open_boot[] = {0, 0, 0, 0, 'b', 'o', 'o', 't'};
            send(boot_client, {OPEN, 0, 12}, open_boot, sizeof(open_boot));
            break;
        }
        case 2: {
            const auto reply = receive(archive, OPEN_SELF, 12);
            const auto node  = pair();
            send(reply, {OPEN_SELF, 0, 12}, nullptr, 0, &node.second, 1);
            KTEST_REQUIRE_EQUAL(sys_handle_close(reply), 0u);
            break;
        }
        case 3: {
            // RAM still holds its reply end. The other mount must already have completed.
            (void)receive(boot_client, OPEN, 12);
            KTEST_REQUIRE_EQUAL(sys_handle_close(held_reply), 0u);
            break;
        }
        case 4: {
            // Losing one response ends that client connection. A fresh lookup uses the same RAM mount.
            KTEST_REQUIRE_TRUE(channel(ram_client)->signals() & Channel::SIGNAL_PEER_CLOSED);
            ram_client            = connect_client();
            const char open_ram[] = {0, 0, 0, 0, 'x'};
            send(ram_client, {OPEN, 0, 13}, open_ram, sizeof(open_ram));
            break;
        }
        case 5: {
            const auto reply = receive(ram, OPEN, 13);
            const auto node  = pair();
            send(reply, {OPEN, 0, 13}, nullptr, 0, &node.second, 1);
            KTEST_REQUIRE_EQUAL(sys_handle_close(reply), 0u);
            break;
        }
        case 6:
            (void)receive(ram_client, OPEN, 13);
            KTEST_REQUIRE_EQUAL(sys_handle_close(parent), 0u);
            break;
        default: KTEST_REQUIRE_TRUE(false);
    }
}
void drive_provider() {
    switch (phase++) {
        case 0: {
            const auto reply = pair();
            ram_client       = reply.first;
            send(ram, {STAT, 0, 21}, nullptr, 0, &reply.second, 1);
            fail_next_send = true;
            break;
        }
        case 1: {
            KTEST_REQUIRE_FALSE(fail_next_send);
            KTEST_REQUIRE_TRUE(channel(ram_client)->signals() & Channel::SIGNAL_PEER_CLOSED);
            const auto reply = pair();
            ram_client       = reply.first;
            send(ram, {STAT, 0, 22}, nullptr, 0, &reply.second, 1);
            break;
        }
        case 2: {
            abi_message_header header;
            KTEST_REQUIRE_EQUAL(sys_channel_recv(ram_client, 0, MESSAGE_BYTES, 0, 0), sizeof(header) + 16);
            sys_copy_in(&header, 0, sizeof(header));
            KTEST_REQUIRE_EQUAL(header.opcode, STAT);
            KTEST_REQUIRE_EQUAL(header.status, 0u);
            KTEST_REQUIRE_EQUAL(header.txid, 22u);
            KTEST_REQUIRE_EQUAL(sys_handle_close(parent), 0u);
            break;
        }
        default: KTEST_REQUIRE_TRUE(false);
    }
}

void bootstrap(void (*driver)()) {
    advance_peers = driver;
    kernel::testing::expect_registered(Channel::register_type(g_type_registry), "channel registration");
    kernel::testing::expect_registered(Port::register_type(g_type_registry), "port registration");
    const auto ends = pair();
    KTEST_REQUIRE_EQUAL(ends.first, ABI_BOOTSTRAP_HANDLE);
    parent                   = ends.second;
    uint64_t self_handles[3] = {pair().second, pair().second, pair().second};
    sys_copy_out(MESSAGE_BYTES, self_handles, sizeof(self_handles));
    KTEST_REQUIRE_EQUAL(sys_channel_send(parent, 0, 0, MESSAGE_BYTES, 3), 0u);
}
}  // namespace

KTEST(files_namespace_isolates_provider_replies, "files/namespace") {
    bootstrap(drive_daemon);
    const auto ram_pair = pair(), archive_pair = pair();
    ram                    = ram_pair.first;
    archive                = archive_pair.first;
    const uint64_t roots[] = {ram_pair.second, archive_pair.second};
    send(parent, {NAMESPACE_ROOTS, 0, 1}, nullptr, 0, roots, 2);
    KTEST_EXPECT_EQUAL(files_daemon_main(), 0);
    KTEST_EXPECT_EQUAL(phase, 7u);
    handles.clear();
}

KTEST(files_provider_survives_reply_oom, "files/provider") {
    bootstrap(drive_provider);
    const auto retained = pair(), mount = pair();
    ram                    = mount.first;
    const uint64_t roots[] = {retained.second, mount.second};
    send(parent, {PROVIDER_ROOT, 0, 1}, nullptr, 0, roots, 2);
    KTEST_EXPECT_EQUAL(ram_provider_main(), 0);
    KTEST_EXPECT_EQUAL(phase, 3u);
    handles.clear();
}

char* sys_ipc_base() { return ipc; }
void sys_copy_out(size_t off, const void* src, size_t len) {
    KTEST_REQUIRE_TRUE(off <= sizeof(ipc) && len <= sizeof(ipc) - off);
    __builtin_memmove(ipc + off, src, len);
}
void sys_copy_in(void* dst, size_t off, size_t len) {
    KTEST_REQUIRE_TRUE(off <= sizeof(ipc) && len <= sizeof(ipc) - off);
    __builtin_memmove(dst, ipc + off, len);
}
uint64_t sys_print(const char*) { return 0; }
int sys_is_error(uint64_t ret) { return static_cast<int64_t>(ret) < 0; }
uint64_t sys_handle_close(uint64_t handle) {
    auto result = handles.close(unpack_handle(handle));
    return result.is_ok() ? 0 : static_cast<uint64_t>(result.unwrap_err());
}
void sys_close_arrived(uint64_t got, uint64_t at) {
    for (uint64_t i = 0; i < got >> 32; ++i) {
        uint64_t h;
        sys_copy_in(&h, at + i * sizeof(h), sizeof(h));
        (void)sys_handle_close(h);
    }
}
uint64_t sys_channel_create(uint64_t at) {
    const auto ends = pair();
    sys_copy_out(at, &ends, sizeof(ends));
    return 0;
}
uint64_t sys_channel_send(uint64_t h, uint64_t at, uint64_t size, uint64_t cargo, uint64_t count) {
    if (fail_next_send) {
        fail_next_send = false;
        return static_cast<uint64_t>(ktl::errc::oom);
    }
    auto message = MessageBuffer::create(size).unwrap();
    if (size) { sys_copy_in(message.data(), at, size); }
    for (size_t i = 0; i < count; ++i) {
        uint64_t value;
        sys_copy_in(&value, cargo + i * sizeof(value), sizeof(value));
        auto id = move_handle(handles, kernel::sched::kernel_task()->handles(), value);
        KTEST_REQUIRE_TRUE(message.attach_handle(unpack_handle(id)));
    }
    auto result = channel(h)->write(ktl::move(message));
    return result.is_ok() ? 0 : static_cast<uint64_t>(result.unwrap_err());
}
uint64_t sys_channel_recv(uint64_t h, uint64_t at, uint64_t cap, uint64_t cargo, uint64_t count) {
    auto result = channel(h)->read(cap, count);
    if (result.is_err()) { return static_cast<uint64_t>(result.unwrap_err()); }
    auto message = result.unwrap();
    if (message.size()) { sys_copy_out(at, message.data(), message.size()); }
    HandleId ids[MessageBuffer::MAX_HANDLES];
    auto got = message.detach_handles(ids);
    for (size_t i = 0; i < got; ++i) {
        uint64_t value = move_handle(kernel::sched::kernel_task()->handles(), handles, pack_handle(ids[i]));
        sys_copy_out(cargo + i * sizeof(value), &value, sizeof(value));
    }
    return (static_cast<uint64_t>(got) << 32) | message.size();
}
uint64_t sys_object_wait(uint64_t h, uint64_t mask, uint64_t) {
    auto signals = channel(h)->signals();
    // An unsatisfied synchronous wait here would block all clients in the guest.
    KTEST_REQUIRE_TRUE(mask == 0 || (signals & mask) != 0);
    return signals;
}
uint64_t sys_port_create() { return pack_handle(handles.emplace<Port>(Port::DEFAULT_RIGHTS).unwrap()); }
uint64_t sys_port_bind(uint64_t port, uint64_t h, uint64_t key, uint64_t mask) {
    auto result = handles.get<Port>(unpack_handle(port)).unwrap()->bind(channel(h), key, mask);
    return result.is_ok() ? 0 : static_cast<uint64_t>(result.unwrap_err());
}
uint64_t sys_port_unbind(uint64_t port, uint64_t key) {
    return handles.get<Port>(unpack_handle(port)).unwrap()->unbind(key);
}
uint64_t sys_port_wait(uint64_t port, uint64_t at, uint64_t) {
    auto p = handles.get<Port>(unpack_handle(port)).unwrap();
    Port::Packet packet;
    if (!p->dequeue(packet)) {
        advance_peers();
        KTEST_REQUIRE_TRUE(p->dequeue(packet));
    }
    sys_copy_out(at, &packet, sizeof(packet));
    return 0;
}
