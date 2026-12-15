#include <abi/message.h>
#include <abi/syscall.h>
#include <fileservice/protocol.h>
#include <kernel/obj/channel.h>
#include <kernel/obj/port.h>
#include <kernel/sched/task.h>
#include <kernel/testing/test_objects.h>
#include <kernel/testing/testing.h>
#include <sys.h>

#include "../endpoint.h"

extern "C" int files_daemon_main();
extern "C" int ram_provider_main();
extern "C" int initrd_provider_main();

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

// The host runner has no VM subsystem. Give each snapshot its own zeroed page,
// using the real handle table for rights, transfer and lifetime.
struct SnapshotPage : Object {
    DECLARE_OBJECT_TYPE(SnapshotPage, type_ids::VMO)
    SnapshotPage() : Object(TYPE_ID) {}
    char bytes[ABI_VM_PAGE_SIZE]{};
};
bool fail_create, fail_map;
uint64_t writable_mapping;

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

size_t receive_reply(uint64_t end, uint32_t opcode, uint64_t txid, uint32_t status, size_t handle_count = 0) {
    uint64_t got = sys_channel_recv(end, 0, MESSAGE_BYTES, MESSAGE_BYTES, 1);
    KTEST_REQUIRE_FALSE(sys_is_error(got));
    KTEST_REQUIRE_TRUE(static_cast<uint32_t>(got) >= sizeof(abi_message_header));
    abi_message_header header;
    sys_copy_in(&header, 0, sizeof(header));
    KTEST_REQUIRE_EQUAL(header.opcode, opcode);
    KTEST_REQUIRE_EQUAL(header.txid, txid);
    KTEST_REQUIRE_EQUAL(header.status, status);
    KTEST_REQUIRE_EQUAL(got >> 32, handle_count);
    return static_cast<uint32_t>(got);
}

uint64_t receive(uint64_t end, uint32_t opcode, uint64_t txid) {
    (void)receive_reply(end, opcode, txid, 0, 1);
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

uint64_t root, writer, reader;
constexpr char NODE_NAME[]               = "note";
constexpr size_t HEADER                  = sizeof(abi_message_header);
constexpr unsigned FILE_OPERATION_PHASES = 10;

void request_file(uint32_t op, uint64_t txid, uint32_t rights) {
    const uint32_t masks[] = {rights, 0};
    char payload[sizeof(masks) + sizeof(NODE_NAME) - 1];
    __builtin_memcpy(payload, masks, sizeof(masks));
    __builtin_memcpy(payload + sizeof(masks), NODE_NAME, sizeof(NODE_NAME) - 1);
    send(root, {op, 0, txid}, payload, sizeof(payload));
}

template <size_t N> void write_file(uint64_t end, uint64_t txid, uint64_t offset, const char (&bytes)[N]) {
    char payload[sizeof(offset) + N - 1];
    __builtin_memcpy(payload, &offset, sizeof(offset));
    __builtin_memcpy(payload + sizeof(offset), bytes, N - 1);
    send(end, {WRITE, 0, txid}, payload, sizeof(payload));
}

void read_file(uint64_t txid, uint64_t offset, uint32_t limit) {
    char payload[sizeof(offset) + sizeof(limit)];
    __builtin_memcpy(payload, &offset, sizeof(offset));
    __builtin_memcpy(payload + sizeof(offset), &limit, sizeof(limit));
    send(reader, {READ, 0, txid}, payload, sizeof(payload));
}

template <typename T> T reply_field(size_t offset) {
    T field;
    sys_copy_in(&field, HEADER + offset, sizeof(field));
    return field;
}

constexpr uint64_t MOUNT_LISTED = uint64_t{1} << 63;
constexpr size_t PAGE_HEADER    = sizeof(uint64_t) + sizeof(uint32_t);
constexpr size_t ENTRY_HEADER   = sizeof(uint16_t) + sizeof(uint8_t);

void list_root(uint64_t txid, uint64_t cursor) { send(ram_client, {READ_DIR, 0, txid}, &cursor, sizeof(cursor)); }

void request_list_page(uint64_t endpoint, uint64_t txid, uint32_t budget) {
    const uint64_t cursor = 0;
    char payload[PAGE_HEADER];
    __builtin_memcpy(payload, &cursor, sizeof(cursor));
    __builtin_memcpy(payload + sizeof(cursor), &budget, sizeof(budget));
    send(endpoint, {LIST_PAGE, 0, txid}, payload, sizeof(payload));
}

// Names without padding, in the same little-endian wire format used by the provider.
constexpr char BO[]            = {2, 0, FILE, 'b', 'o'};
constexpr char BOAT_AND_CAT[]  = {4, 0, FILE, 'b', 'o', 'a', 't', 3, 0, FILE, 'c', 'a', 't'};
constexpr char BOAT_BOOT_CAT[] = {4,   0,   FILE, 'b', 'o', 'a', 't',  4,   0,   DIRECTORY,
                                  'b', 'o', 'o',  't', 3,   0,   FILE, 'c', 'a', 't'};
constexpr char DOG[]           = {3, 0, FILE, 'd', 'o', 'g'};
constexpr char NOTE[]          = {4, 0, FILE, 'n', 'o', 't', 'e'};

template <size_t N> void provider_page(uint64_t txid, uint64_t cursor, uint64_t next, const char (&entries)[N]) {
    KTEST_REQUIRE_EQUAL(receive_reply(ram, LIST_PAGE, txid, 0, 1), HEADER + PAGE_HEADER);
    KTEST_REQUIRE_EQUAL(reply_field<uint64_t>(0), cursor);
    KTEST_REQUIRE_EQUAL(reply_field<uint32_t>(sizeof(cursor)), MESSAGE_BYTES - ENTRY_HEADER - 4);
    uint64_t reply;
    sys_copy_in(&reply, MESSAGE_BYTES, sizeof(reply));
    const uint32_t end = next == 0;
    char payload[PAGE_HEADER + N];
    __builtin_memcpy(payload, &next, sizeof(next));
    __builtin_memcpy(payload + sizeof(next), &end, sizeof(end));
    __builtin_memcpy(payload + PAGE_HEADER, entries, N);
    send(reply, {LIST_PAGE, 0, txid}, payload, sizeof(payload));
    KTEST_REQUIRE_EQUAL(sys_handle_close(reply), 0u);
}

template <size_t N>
uint64_t expect_page(uint64_t endpoint, uint32_t opcode, uint64_t txid, uint64_t next, const char (&entries)[N]) {
    KTEST_REQUIRE_EQUAL(receive_reply(endpoint, opcode, txid, 0), HEADER + PAGE_HEADER + N);
    const auto cursor = reply_field<uint64_t>(0);
    KTEST_REQUIRE_EQUAL(cursor, next);
    KTEST_REQUIRE_EQUAL(reply_field<uint32_t>(sizeof(cursor)), next ? 0u : 1u);
    KTEST_REQUIRE_EQUAL(__builtin_memcmp(ipc + HEADER + PAGE_HEADER, entries, N), 0);
    return cursor;
}

void drive_pagination() {
    constexpr uint64_t SECOND = (uint64_t{1} << 32) | 2;
    constexpr uint64_t THIRD  = (uint64_t{1} << 32) | 3;
    switch (phase++) {
        case 0:
            ram_client = connect_client();
            list_root(1, 0);
            break;
        case 1: provider_page(1, 0, SECOND, BO); break;
        case 2: list_root(2, expect_page(ram_client, READ_DIR, 1, SECOND, BO)); break;
        case 3: provider_page(2, SECOND, THIRD, BOAT_AND_CAT); break;
        case 4: list_root(3, expect_page(ram_client, READ_DIR, 2, THIRD | MOUNT_LISTED, BOAT_BOOT_CAT)); break;
        case 5: provider_page(3, THIRD, 0, DOG); break;
        case 6:
            (void)expect_page(ram_client, READ_DIR, 3, 0, DOG);
            list_root(4, MOUNT_LISTED);
            break;
        case 7:
            KTEST_REQUIRE_EQUAL(receive_reply(ram_client, READ_DIR, 4, INVALID_CURSOR), HEADER);
            KTEST_REQUIRE_FALSE(channel(ram)->signals() & Channel::SIGNAL_READABLE);
            KTEST_REQUIRE_EQUAL(sys_handle_close(parent), 0u);
            break;
        default: KTEST_REQUIRE_TRUE(false);
    }
}

void drive_backpressure() {
    switch (phase++) {
        case 0: {
            ram_client = connect_client();
            send(ram_client, {STAT, 0, 1});
            boot_client            = connect_client();
            const char open_boot[] = {0, 0, 0, 0, 'b', 'o', 'o', 't', '/', 'a'};
            send(boot_client, {OPEN, 0, 2}, open_boot, sizeof(open_boot));
            break;
        }
        case 1: {
            KTEST_REQUIRE_EQUAL(receive_reply(archive, OPEN, 2, 0, 1), HEADER + sizeof(uint32_t) + 1);
            KTEST_REQUIRE_EQUAL(reply_field<uint32_t>(0), 0u);
            KTEST_REQUIRE_EQUAL(reply_field<char>(sizeof(uint32_t)), 'a');
            uint64_t reply;
            sys_copy_in(&reply, MESSAGE_BYTES, sizeof(reply));
            const auto node = pair();
            send(reply, {OPEN, 0, 2}, nullptr, 0, &node.second, 1);
            KTEST_REQUIRE_EQUAL(sys_handle_close(reply), 0u);
            break;
        }
        case 2:
            (void)receive(boot_client, OPEN, 2);
            KTEST_REQUIRE_FALSE(channel(ram_client)->signals() & Channel::SIGNAL_READABLE);
            for (size_t i = 0; i < Channel::QUEUE_DEPTH; ++i) {
                KTEST_REQUIRE_EQUAL(sys_channel_recv(ram, 0, MESSAGE_BYTES, 0, 0), 0u);
            }
            break;
        case 3: {
            const auto reply      = receive(ram, STAT, 1);
            const uint64_t stat[] = {5, FILE};
            send(reply, {STAT, 0, 1}, stat, sizeof(stat));
            KTEST_REQUIRE_EQUAL(sys_handle_close(reply), 0u);
            break;
        }
        case 4:
            KTEST_REQUIRE_EQUAL(receive_reply(ram_client, STAT, 1, 0), HEADER + 16);
            KTEST_REQUIRE_EQUAL(reply_field<uint64_t>(0), 5u);
            KTEST_REQUIRE_EQUAL(reply_field<uint32_t>(sizeof(uint64_t)), DIRECTORY);
            KTEST_REQUIRE_EQUAL(sys_handle_close(parent), 0u);
            break;
        default: KTEST_REQUIRE_TRUE(false);
    }
}

void drive_file_operations() {
    switch (phase++) {
        case 0: request_file(CREATE, 1, READ_WRITE); break;
        case 1:
            writer = receive(root, CREATE, 1);
            write_file(writer, 2, APPEND_OFFSET, "abcd");
            write_file(writer, 3, 1, "X");
            request_file(CREATE, 4, READ_WRITE);
            break;
        case 2:
            KTEST_REQUIRE_EQUAL(receive_reply(writer, WRITE, 2, 0), HEADER);
            KTEST_REQUIRE_EQUAL(receive_reply(writer, WRITE, 3, 0), HEADER);
            KTEST_REQUIRE_EQUAL(receive_reply(root, CREATE, 4, ALREADY_EXISTS), HEADER);
            KTEST_REQUIRE_EQUAL(sys_handle_close(writer), 0u);
            request_file(OPEN_RIGHTS, 5, READ_BYTES);
            break;
        case 3:
            reader = receive(root, OPEN_RIGHTS, 5);
            write_file(reader, 6, APPEND_OFFSET, "bad");
            read_file(7, 1, 2);
            read_file(8, 4, 1);
            break;
        case 4: {
            KTEST_REQUIRE_EQUAL(receive_reply(reader, WRITE, 6, ACCESS_DENIED), HEADER);
            KTEST_REQUIRE_EQUAL(receive_reply(reader, READ, 7, 0), HEADER + 2);
            KTEST_REQUIRE_EQUAL(__builtin_memcmp(ipc + HEADER, "Xc", 2), 0);
            KTEST_REQUIRE_EQUAL(receive_reply(reader, READ, 8, 0), HEADER);
            const uint64_t cursor = 0;
            send(root, {READ_DIR, 0, 9}, &cursor, sizeof(cursor));
            break;
        }
        case 5: {
            (void)expect_page(root, READ_DIR, 9, 0, NOTE);
            const uint64_t foreign_cursor = (uint64_t{2} << 32) | 1;
            send(root, {READ_DIR, 0, 10}, &foreign_cursor, sizeof(foreign_cursor));
            break;
        }
        case 6: {
            KTEST_REQUIRE_EQUAL(receive_reply(root, READ_DIR, 10, INVALID_CURSOR), HEADER);
            KTEST_REQUIRE_EQUAL(sys_handle_close(reader), 0u);
            const uint32_t masks[] = {LIST, 0};
            send(root, {OPEN_SELF, 0, 11}, masks, sizeof(masks));
            break;
        }
        case 7:
            reader = receive(root, OPEN_SELF, 11);
            request_list_page(reader, 12, MESSAGE_BYTES);
            request_list_page(root, 13, HEADER + PAGE_HEADER + sizeof(NOTE) - 1);
            request_list_page(root, 14, HEADER + PAGE_HEADER + sizeof(NOTE));
            break;
        case 8:
            KTEST_REQUIRE_EQUAL(receive_reply(reader, LIST_PAGE, 12, UNSUPPORTED), HEADER);
            KTEST_REQUIRE_EQUAL(receive_reply(root, LIST_PAGE, 13, UNSUPPORTED), HEADER);
            (void)expect_page(root, LIST_PAGE, 14, 0, NOTE);
            KTEST_REQUIRE_EQUAL(sys_handle_close(reader), 0u);
            KTEST_REQUIRE_EQUAL(sys_handle_close(root), 0u);
            KTEST_REQUIRE_EQUAL(sys_handle_close(ram), 0u);
            break;
        case 9: KTEST_REQUIRE_EQUAL(sys_handle_close(parent), 0u); break;
        default: KTEST_REQUIRE_TRUE(false);
    }
}

void check_snapshot(uint64_t txid, const char* expected, size_t length) {
    KTEST_REQUIRE_EQUAL(receive_reply(reader, SNAPSHOT, txid, 0, 1), HEADER + sizeof(uint64_t));
    KTEST_EXPECT_EQUAL(reply_field<uint64_t>(0), length);
    uint64_t handle;
    sys_copy_in(&handle, MESSAGE_BYTES, sizeof(handle));
    const auto id = unpack_handle(handle);
    KTEST_EXPECT_EQUAL(handles.verify(id, 0).unwrap().rights, RIGHT_READ);
    KTEST_EXPECT_EQUAL(writable_mapping, 0u);
    auto page = handles.get<SnapshotPage>(id, RIGHT_READ).unwrap();
    KTEST_EXPECT_EQUAL(__builtin_memcmp(page->bytes, expected, length), 0);
    KTEST_EXPECT_EQUAL(page->bytes[length], 0);
    KTEST_REQUIRE_EQUAL(sys_handle_close(handle), 0u);
}

// One slot belongs to the retained root. Keep every returned handle alive
// until the next open fails, then read through an existing endpoint.
void drive_capacity() {
    constexpr uint32_t masks[] = {READ_BYTES, 0};
    const auto step = phase++;
    if (step < ENDPOINT_LIMIT) {
        if (step) { reader = receive(root, OPEN_SELF, step); }
        send(root, {OPEN_SELF, 0, step + 1}, masks, sizeof(masks));
    } else if (step == ENDPOINT_LIMIT) {
        KTEST_REQUIRE_EQUAL(receive_reply(root, OPEN_SELF, step, RESOURCE_EXHAUSTED), HEADER);
        read_file(1, 0, 1);
    } else {
        KTEST_REQUIRE_EQUAL(receive_reply(reader, READ, 1, 0), HEADER);
        KTEST_REQUIRE_EQUAL(sys_handle_close(parent), 0u);
    }
}

void drive_snapshots() {
    static size_t baseline;
    switch (phase++) {
        case 0:
            request_file(CREATE, 1, APPEND_BYTES);
            request_file(OPEN_RIGHTS, 2, READ_BYTES);
            break;
        case 1:
            writer   = receive(root, CREATE, 1);
            reader   = receive(root, OPEN_RIGHTS, 2);
            baseline = handles.count();
            send(writer, {SNAPSHOT, 0, 3});
            send(reader, {SNAPSHOT, 0, 4});
            break;
        case 2:
            KTEST_REQUIRE_EQUAL(receive_reply(writer, SNAPSHOT, 3, ACCESS_DENIED), HEADER);
            check_snapshot(4, "", 0);
            write_file(writer, 5, APPEND_OFFSET, "a\0b");
            break;
        case 3:
            KTEST_REQUIRE_EQUAL(receive_reply(writer, WRITE, 5, 0), HEADER);
            fail_create = true;
            fail_map    = true;
            send(reader, {SNAPSHOT, 0, 6});
            send(reader, {SNAPSHOT, 0, 7});
            break;
        case 4:
            KTEST_REQUIRE_EQUAL(receive_reply(reader, SNAPSHOT, 6, RESOURCE_EXHAUSTED), HEADER);
            KTEST_REQUIRE_EQUAL(receive_reply(reader, SNAPSHOT, 7, RESOURCE_EXHAUSTED), HEADER);
            KTEST_EXPECT_EQUAL(handles.count(), baseline);
            send(reader, {SNAPSHOT, 0, 8});
            break;
        case 5:
            // Leave the first reply queued while the source changes.
            write_file(writer, 9, APPEND_OFFSET, "c");
            break;
        case 6:
            KTEST_REQUIRE_EQUAL(receive_reply(writer, WRITE, 9, 0), HEADER);
            send(reader, {SNAPSHOT, 0, 10});
            break;
        case 7:
            check_snapshot(8, "a\0b", 3);
            check_snapshot(10, "a\0bc", 4);
            KTEST_EXPECT_EQUAL(handles.count(), baseline);
            send(reader, {SNAPSHOT, 0, 11}, "x", 1);
            break;
        case 8:
            KTEST_EXPECT_TRUE(channel(reader)->signals() & Channel::SIGNAL_PEER_CLOSED);
            KTEST_REQUIRE_EQUAL(sys_handle_close(parent), 0u);
            break;
        default: KTEST_REQUIRE_TRUE(false);
    }
}

void drive_open_permissions() {
    const uint32_t restricted[]    = {LOOKUP, READ_BYTES};
    constexpr char writable_note[] = {WRITE_ACCESS, 0, 0, 0, 'n', 'o', 't', 'e'};
    constexpr char unknown_flags[] = {2, 0, 0, 0, 'n'};
    constexpr char nested[]        = {0, 0, 0, 0, 'a', '/', 'b'};
    switch (phase++) {
        case 0:
            request_file(CREATE, 1, READ_WRITE);
            send(root, {OPEN_SELF, 0, 2}, restricted, sizeof(restricted));
            break;
        case 1:
            KTEST_REQUIRE_EQUAL(sys_handle_close(receive(root, CREATE, 1)), 0u);
            reader = receive(root, OPEN_SELF, 2);
            send(root, {OPEN, 0, 3}, writable_note, sizeof(writable_note));
            send(root, {OPEN, 0, 4}, unknown_flags, sizeof(unknown_flags));
            send(reader, {OPEN, 0, 5}, nested, sizeof(nested));
            send(reader, {OPEN_SELF, 0, 6}, restricted, sizeof(restricted));
            break;
        case 2:
            writer = receive(root, OPEN, 3);
            KTEST_REQUIRE_EQUAL(receive_reply(root, OPEN, 4, UNSUPPORTED), HEADER);
            KTEST_REQUIRE_EQUAL(receive_reply(reader, OPEN, 5, ACCESS_DENIED), HEADER);
            KTEST_REQUIRE_EQUAL(receive_reply(reader, OPEN_SELF, 6, UNSUPPORTED), HEADER);
            write_file(writer, 7, APPEND_OFFSET, "ok");
            break;
        case 3:
            KTEST_REQUIRE_EQUAL(receive_reply(writer, WRITE, 7, 0), HEADER);
            KTEST_REQUIRE_EQUAL(sys_handle_close(parent), 0u);
            break;
        default: KTEST_REQUIRE_TRUE(false);
    }
}

void drive_namespace_validation() {
    constexpr char boot[]   = {0, 0, 0, 0, 0, 0, 0, 0, 'b', 'o', 'o', 't'};
    constexpr char nested[] = {0, 0, 0, 0, 0, 0, 0, 0, 'b', 'o', 'o', 't', '/', 'x'};
    switch (phase++) {
        case 0:
            send(parent, {ABI_COORD_OP_REGISTER, 0, 2});
            ram_client = connect_client();
            send(ram_client, {CREATE, 0, 1}, boot, sizeof(boot));
            send(ram_client, {CREATE, 0, 2}, nested, sizeof(nested));
            send(ram_client, {LIST_PAGE, 0, 3});
            break;
        case 1:
            KTEST_REQUIRE_EQUAL(receive_reply(ram_client, CREATE, 1, ALREADY_EXISTS), HEADER);
            KTEST_REQUIRE_EQUAL(receive_reply(ram_client, CREATE, 2, INVALID_PATH), HEADER);
            KTEST_REQUIRE_EQUAL(receive_reply(ram_client, LIST_PAGE, 3, UNSUPPORTED), HEADER);
            KTEST_REQUIRE_FALSE(channel(archive)->signals() & Channel::SIGNAL_READABLE);
            write_file(ram_client, 4, APPEND_OFFSET, "ok");
            break;
        case 2: {
            KTEST_REQUIRE_EQUAL(receive_reply(ram, WRITE, 4, 0, 1), HEADER + sizeof(uint64_t) + 2);
            KTEST_REQUIRE_EQUAL(reply_field<uint64_t>(0), APPEND_OFFSET);
            KTEST_REQUIRE_EQUAL(__builtin_memcmp(ipc + HEADER + sizeof(uint64_t), "ok", 2), 0);
            uint64_t reply;
            sys_copy_in(&reply, MESSAGE_BYTES, sizeof(reply));
            // A stale transaction carrying a capability must close both the capability and the client.
            const auto cargo = pair();
            held_reply       = cargo.first;
            send(reply, {WRITE, 0, 99}, nullptr, 0, &cargo.second, 1);
            KTEST_REQUIRE_EQUAL(sys_handle_close(reply), 0u);
            break;
        }
        case 3:
            KTEST_REQUIRE_TRUE(channel(held_reply)->signals() & Channel::SIGNAL_PEER_CLOSED);
            KTEST_REQUIRE_TRUE(channel(ram_client)->signals() & Channel::SIGNAL_PEER_CLOSED);
            reader = connect_client();
            send(reader, {READ, 0, 5});
            break;
        case 4:
            KTEST_REQUIRE_TRUE(channel(reader)->signals() & Channel::SIGNAL_PEER_CLOSED);
            KTEST_REQUIRE_EQUAL(sys_handle_close(parent), 0u);
            break;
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

void send_provider_roots() {
    const auto retained = pair(), mount = pair();
    root                   = retained.first;
    ram                    = mount.first;
    const uint64_t roots[] = {retained.second, mount.second};
    send(parent, {PROVIDER_ROOT, 0, 1}, nullptr, 0, roots, 2);
}

void run_provider(void (*driver)(), unsigned expected_phases) {
    bootstrap(driver);
    send_provider_roots();
    KTEST_EXPECT_EQUAL(ram_provider_main(), 0);
    KTEST_EXPECT_EQUAL(phase, expected_phases);
    handles.clear();
}
// Two zero-filled tar blocks form a valid empty archive.
alignas(ABI_VM_PAGE_SIZE) char empty_archive[ABI_VM_PAGE_SIZE];
uint64_t archive_peer;

void drive_readonly_provider() {
    switch (phase++) {
        case 0:
            KTEST_REQUIRE_EQUAL(receive_reply(parent, PROVIDER_READY, 1, 0), HEADER);
            KTEST_REQUIRE_TRUE(channel(archive_peer)->signals() & Channel::SIGNAL_PEER_CLOSED);
            request_file(CREATE, 1, READ_WRITE);
            write_file(root, 2, APPEND_OFFSET, "x");
            reader = root;
            read_file(3, 0, 1);
            send(root, {SNAPSHOT, 0, 4});
            break;
        case 1:
            KTEST_REQUIRE_EQUAL(receive_reply(root, CREATE, 1, READ_ONLY), HEADER);
            KTEST_REQUIRE_EQUAL(receive_reply(root, WRITE, 2, READ_ONLY), HEADER);
            KTEST_REQUIRE_EQUAL(receive_reply(root, READ, 3, WRONG_KIND), HEADER);
            KTEST_REQUIRE_EQUAL(receive_reply(root, SNAPSHOT, 4, WRONG_KIND), HEADER);
            KTEST_REQUIRE_EQUAL(sys_handle_close(parent), 0u);
            break;
        default: KTEST_REQUIRE_TRUE(false);
    }
}

void run_daemon(void (*driver)(), unsigned expected_phases, bool fill_ram = false) {
    bootstrap(driver);
    const auto ram_pair = pair(), archive_pair = pair();
    ram     = ram_pair.first;
    archive = archive_pair.first;
    if (fill_ram) {
        for (size_t i = 0; i < Channel::QUEUE_DEPTH; ++i) {
            KTEST_REQUIRE_EQUAL(sys_channel_send(ram_pair.second, 0, 0, 0, 0), 0u);
        }
    }
    const uint64_t roots[] = {ram_pair.second, archive_pair.second};
    send(parent, {NAMESPACE_ROOTS, 0, 1}, nullptr, 0, roots, 2);
    KTEST_EXPECT_EQUAL(files_daemon_main(), 0);
    KTEST_EXPECT_EQUAL(phase, expected_phases);
    handles.clear();
}
}  // namespace

KTEST(files_namespace_isolates_provider_replies, "files/namespace") { run_daemon(drive_daemon, 7); }

KTEST(files_namespace_lists_boot_once_across_pages, "files/namespace") { run_daemon(drive_pagination, 8); }

KTEST(files_namespace_resumes_forwarding_after_backpressure, "files/namespace") {
    run_daemon(drive_backpressure, 5, true);
}

KTEST(files_provider_survives_reply_oom, "files/provider") { run_provider(drive_provider, 3); }

KTEST(files_provider_serves_file_operations, "files/provider") {
    run_provider(drive_file_operations, FILE_OPERATION_PHASES);
}

KTEST(files_provider_legacy_open_obeys_ceiling, "files/provider") { run_provider(drive_open_permissions, 4); }

KTEST(files_provider_preserves_handles_at_capacity, "files/provider") {
    run_provider(drive_capacity, ENDPOINT_LIMIT + 2);
}

KTEST(files_provider_exports_independent_read_only_snapshots, "files/provider") {
    kernel::testing::expect_registered(g_type_registry.register_type(type_ids::VMO, "vmo", RIGHT_READ | RIGHT_WRITE),
                                       "snapshot registration");
    run_provider(drive_snapshots, 9);
}

KTEST(files_namespace_validates_mount_and_provider_messages, "files/namespace") {
    run_daemon(drive_namespace_validation, 5);
}

KTEST(files_namespace_rejects_wrong_root_endowment, "files/namespace") {
    bootstrap(nullptr);
    const auto ends = pair();
    send(parent, {PROVIDER_ROOT, 0, 1}, nullptr, 0, &ends.second, 1);
    KTEST_EXPECT_EQUAL(files_daemon_main(), 1);
    KTEST_EXPECT_TRUE(channel(ends.first)->signals() & Channel::SIGNAL_PEER_CLOSED);
    handles.clear();
}

KTEST(files_provider_rejects_invalid_instance_id, "files/provider") {
    bootstrap(nullptr);
    const auto retained = pair(), mount = pair();
    const uint64_t roots[] = {retained.second, mount.second};
    send(parent, {PROVIDER_ROOT, 0, 0}, nullptr, 0, roots, 2);
    KTEST_EXPECT_EQUAL(ram_provider_main(), 1);
    KTEST_EXPECT_TRUE(channel(retained.first)->signals() & Channel::SIGNAL_PEER_CLOSED);
    KTEST_EXPECT_TRUE(channel(mount.first)->signals() & Channel::SIGNAL_PEER_CLOSED);
    handles.clear();
}

KTEST(files_initrd_provider_mounts_archive_read_only, "files/provider") {
    bootstrap(drive_readonly_provider);
    const auto ends = pair();
    archive_peer    = ends.first;
    const abi_image_payload image{1024};
    send(parent, {ARCHIVE, 0, ARCHIVE_TXID}, &image, sizeof(image), &ends.second, 1);
    send_provider_roots();
    KTEST_EXPECT_EQUAL(initrd_provider_main(), 0);
    KTEST_EXPECT_EQUAL(phase, 2u);
    handles.clear();
}

KTEST(files_initrd_provider_rejects_missing_size, "files/provider") {
    bootstrap(nullptr);
    const auto ends = pair();
    send(parent, {ARCHIVE, 0, ARCHIVE_TXID}, nullptr, 0, &ends.second, 1);
    KTEST_EXPECT_EQUAL(initrd_provider_main(), 1);
    KTEST_EXPECT_TRUE(channel(ends.first)->signals() & Channel::SIGNAL_PEER_CLOSED);
    handles.clear();
}

uint64_t sys_vmo_create(uint64_t size) {
    KTEST_REQUIRE_EQUAL(size, ABI_VM_PAGE_SIZE);
    if (fail_create) {
        fail_create = false;
        return static_cast<uint64_t>(ktl::errc::oom);
    }
    return pack_handle(handles.emplace<SnapshotPage>(RIGHT_READ | RIGHT_WRITE).unwrap());
}

uint64_t sys_vmo_map(uint64_t h, uint64_t address, uint64_t offset, uint64_t length, uint64_t prot) {
    KTEST_REQUIRE_EQUAL(address, 0u);
    KTEST_REQUIRE_EQUAL(offset, 0u);
    KTEST_REQUIRE_EQUAL(length, sizeof(empty_archive));
    if (prot == (ABI_VM_PROT_READ | ABI_VM_PROT_WRITE)) {
        auto page = handles.get<SnapshotPage>(unpack_handle(h), RIGHT_READ | RIGHT_WRITE).unwrap();
        if (fail_map) {
            fail_map = false;
            return static_cast<uint64_t>(ktl::errc::oom);
        }
        KTEST_REQUIRE_EQUAL(writable_mapping, 0u);
        writable_mapping = reinterpret_cast<uint64_t>(page->bytes);
        return writable_mapping;
    }
    KTEST_REQUIRE_TRUE(handles.get<Channel>(unpack_handle(h)).is_ok());
    KTEST_REQUIRE_EQUAL(prot, static_cast<uint64_t>(ABI_VM_PROT_READ));
    return reinterpret_cast<uint64_t>(empty_archive);
}

uint64_t sys_vmo_unmap(uint64_t address) {
    KTEST_REQUIRE_EQUAL(address, writable_mapping);
    writable_mapping = 0;
    return 0;
}

uint64_t sys_handle_restrict(uint64_t handle, uint64_t rights) {
    auto result = handles.restrict_rights(unpack_handle(handle), rights);
    return result.is_ok() ? 0 : static_cast<uint64_t>(result.unwrap_err());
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
