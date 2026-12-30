#include <abi/message.h>
#include <abi/syscall.h>
#include <fileservice/protocol.h>
#include <sys.h>

#include "access.h"
#include "endpoint.h"

namespace {
using namespace fileservice;

constexpr uint64_t REGISTER_TXID = 2;
EndpointServer server;
uint64_t ram_root;
uint64_t boot_root;

constexpr char BOOT_NAME[]      = "boot";
constexpr size_t BOOT_LENGTH    = sizeof(BOOT_NAME) - 1;
constexpr size_t ENTRY_HEADER   = sizeof(uint16_t) + sizeof(uint8_t);
constexpr size_t PAGE_HEADER    = sizeof(uint64_t) + sizeof(uint32_t);
constexpr uint32_t PAGE_BUDGET  = MESSAGE_BYTES - ENTRY_HEADER - BOOT_LENGTH;
constexpr uint64_t MOUNT_LISTED = uint64_t{1} << 63;

int compare_boot(const char* name, size_t length) {
    for (size_t i = 0; i < length && i < BOOT_LENGTH; ++i) {
        if (name[i] != BOOT_NAME[i]) { return static_cast<unsigned char>(name[i]) - BOOT_NAME[i]; }
    }
    if (length == BOOT_LENGTH) { return 0; }
    return length < BOOT_LENGTH ? -1 : 1;
}

bool error_reply(Reply& reply, abi_message_header header, uint32_t status) {
    header.status = status;
    reply.size    = DATA_AT;
    copy_bytes(reply.bytes, &header, DATA_AT);
    return true;
}

struct Pending {
    abi_message_header client;
    uint32_t opcode;
    size_t request_size;
    bool mount_listed;
    bool waiting_to_send;
};
Pending pending[ENDPOINT_LIMIT];

// One private reply channel per request keeps reply failures local to that client.
bool dispatch(size_t slot, uint64_t provider, Reply& reply) {
    auto& request      = pending[slot];
    const auto signals = sys_object_wait(provider, 0, 0);
    if (sys_is_error(signals) || (signals & CLOSED)) { return false; }
    if (!(signals & WRITABLE)) {
        request.waiting_to_send = true;
        return server.await(slot, provider, WRITABLE, false);
    }

    uint64_t pair[2];
    if (sys_is_error(sys_channel_create(HANDLES_AT))) { return error_reply(reply, request.client, RESOURCE_EXHAUSTED); }
    sys_copy_in(pair, HANDLES_AT, sizeof(pair));
    if (!server.await(slot, pair[0], READABLE, true)) {
        (void)sys_handle_close(pair[0]);
        (void)sys_handle_close(pair[1]);
        return error_reply(reply, request.client, RESOURCE_EXHAUSTED);
    }
    sys_copy_out(RECEIVE_AT, reply.bytes, request.request_size);
    sys_copy_out(HANDLES_AT, &pair[1], sizeof(pair[1]));
    request.waiting_to_send = false;
    if (sys_is_error(sys_channel_send(provider, RECEIVE_AT, request.request_size, HANDLES_AT, 1))) {
        (void)sys_handle_close(pair[1]);
        return false;
    }
    return true;
}

bool forward(size_t slot, uint64_t provider, abi_message_header client, uint32_t opcode, size_t size, Reply& reply) {
    auto& request        = pending[slot];
    request.client       = client;
    request.opcode       = opcode;
    request.request_size = size;
    sys_copy_in(reply.bytes, RECEIVE_AT, size);
    const abi_message_header header{opcode, 0, client.txid};
    copy_bytes(reply.bytes, &header, DATA_AT);
    return dispatch(slot, provider, reply);
}

bool merge_listing(bool listed, Reply& reply);

bool resume(size_t slot, uint64_t channel, Reply& reply) {
    const auto& request = pending[slot];
    if (request.waiting_to_send) { return dispatch(slot, channel, reply); }
    const auto client = request.client;
    const auto opcode = request.opcode;
    const auto got    = sys_channel_recv(channel, RECEIVE_AT, MESSAGE_BYTES, HANDLES_AT, 1);
    if (sys_is_error(got)) { return false; }
    abi_message_header result{};
    reply.size = static_cast<uint32_t>(got);
    if (reply.size >= DATA_AT) { sys_copy_in(&result, RECEIVE_AT, DATA_AT); }
    const bool opened   = client.opcode == OPEN || client.opcode == OPEN_RIGHTS || client.opcode == CREATE;
    const bool snapshot = client.opcode == SNAPSHOT && !result.status;
    const bool attached = (opened && !result.status) || snapshot;
    if (result.opcode != opcode || result.txid != client.txid || (got >> 32) != (attached ? 1u : 0u) ||
        (snapshot && reply.size != DATA_AT + sizeof(uint64_t)) ||
        ((result.status || opened) && reply.size != DATA_AT)) {
        sys_close_arrived(got, HANDLES_AT);
        return false;
    }
    sys_copy_in(reply.bytes, RECEIVE_AT, reply.size);
    result.opcode = client.opcode;
    copy_bytes(reply.bytes, &result, DATA_AT);
    if (got >> 32) { sys_copy_in(&reply.handle, HANDLES_AT, sizeof(reply.handle)); }
    if (opcode == LIST_PAGE) { return merge_listing(request.mount_listed, reply); }
    if (opcode == STAT && reply.size == DATA_AT + 16) {
        copy_bytes(reply.bytes + DATA_AT + sizeof(uint64_t), &DIRECTORY, sizeof(DIRECTORY));
    }
    return true;
}

bool open_node(size_t slot, abi_message_header header, size_t size, Reply& reply) {
    const bool legacy   = header.opcode == OPEN;
    const size_t prefix = DATA_AT + (legacy ? 1 : 2) * sizeof(uint32_t);
    if (size < prefix) { return false; }
    const char* path    = sys_ipc_base() + RECEIVE_AT + prefix;
    const size_t length = size - prefix;
    if (length == 0 || length > MAX_PATH_BYTES) { return error_reply(reply, header, INVALID_PATH); }
    size_t first = 0;
    while (first < length && path[first] != '/') { ++first; }
    if (compare_boot(path, first) != 0) { return forward(slot, ram_root, header, header.opcode, size, reply); }
    if (header.opcode == CREATE) {
        if (first != length) { return error_reply(reply, header, INVALID_PATH); }
        const Access root{ALL_RIGHTS, ALL_RIGHTS};
        const auto status = root.grant({get<uint32_t>(0), get<uint32_t>(4)});
        return error_reply(reply, header, status ? status : ALREADY_EXISTS);
    }
    if (first < length) {
        const size_t skip = first + 1;
        if (skip == length) { return error_reply(reply, header, INVALID_PATH); }
        sys_copy_out(RECEIVE_AT + prefix, path + skip, length - skip);
        return forward(slot, boot_root, header, header.opcode, size - skip, reply);
    }
    if (legacy) {
        const auto flags = get<uint32_t>(0);
        if (flags & ~WRITE_ACCESS) { return error_reply(reply, header, UNSUPPORTED); }
        uint32_t mask = READ_BYTES | LOOKUP | LIST;
        if (flags & WRITE_ACCESS) { mask |= READ_WRITE; }
        sys_copy_out(RECEIVE_AT + DATA_AT, &mask, sizeof(mask));
        sys_copy_out(RECEIVE_AT + DATA_AT + sizeof(mask), &mask, sizeof(mask));
    }
    return forward(slot, boot_root, header, OPEN_SELF, DATA_AT + 2 * sizeof(uint32_t), reply);
}

bool list_root(size_t slot, abi_message_header header, Reply& reply) {
    const auto cursor         = get<uint64_t>(0);
    const uint64_t ram_cursor = cursor & ~MOUNT_LISTED;
    if (cursor == MOUNT_LISTED) { return error_reply(reply, header, INVALID_CURSOR); }
    sys_copy_out(RECEIVE_AT + DATA_AT, &ram_cursor, sizeof(ram_cursor));
    sys_copy_out(RECEIVE_AT + DATA_AT + sizeof(ram_cursor), &PAGE_BUDGET, sizeof(PAGE_BUDGET));
    pending[slot].mount_listed = (cursor & MOUNT_LISTED) != 0;
    return forward(slot, ram_root, header, LIST_PAGE, DATA_AT + PAGE_HEADER, reply);
}

bool merge_listing(bool listed, Reply& reply) {
    if (reply.size == DATA_AT) { return true; }  // Provider error.
    if (reply.size < DATA_AT + PAGE_HEADER || reply.size > PAGE_BUDGET) { return false; }
    auto next      = get<uint64_t>(0);
    const auto end = get<uint32_t>(sizeof(next));
    if (!listed) {
        size_t at = DATA_AT + PAGE_HEADER;
        while (at < reply.size) {
            if (reply.size - at < ENTRY_HEADER) { return false; }
            uint16_t length;
            sys_copy_in(&length, RECEIVE_AT + at, sizeof(length));
            if (length > reply.size - at - ENTRY_HEADER) { return false; }
            if (compare_boot(reply.bytes + at + ENTRY_HEADER, length) >= 0) { break; }
            at += ENTRY_HEADER + length;
        }
        if (at < reply.size || end) {
            // The provider page leaves room for one mount entry. The IPC buffer
            // still holds the original page, so the tail can be copied directly.
            sys_copy_in(reply.bytes + at + ENTRY_HEADER + BOOT_LENGTH, RECEIVE_AT + at, reply.size - at);
            const uint16_t length = BOOT_LENGTH;
            copy_bytes(reply.bytes + at, &length, sizeof(length));
            reply.bytes[at + sizeof(length)] = DIRECTORY;
            copy_bytes(reply.bytes + at + ENTRY_HEADER, BOOT_NAME, BOOT_LENGTH);
            reply.size += ENTRY_HEADER + BOOT_LENGTH;
            listed = true;
        }
    }
    if (next && listed) { next |= MOUNT_LISTED; }
    copy_bytes(reply.bytes + DATA_AT, &next, sizeof(next));
    return true;
}

bool prepare_reply(size_t slot, Reply& reply, size_t size) {
    if (size < DATA_AT) { return false; }
    abi_message_header header;
    sys_copy_in(&header, RECEIVE_AT, DATA_AT);
    if (header.status || !header.txid) { return false; }
    const size_t payload = size - DATA_AT;
    switch (header.opcode) {
        case OPEN:
        case OPEN_RIGHTS:
        case CREATE: return open_node(slot, header, size, reply);
        case READ_DIR: return payload == sizeof(uint64_t) && list_root(slot, header, reply);
        case SNAPSHOT:
        case STAT:
            if (payload != 0) { return false; }
            break;
        case READ:
            if (payload != sizeof(uint64_t) + sizeof(uint32_t)) { return false; }
            break;
        case WRITE:
            if (payload < sizeof(uint64_t)) { return false; }
            break;
        default: return error_reply(reply, header, UNSUPPORTED);
    }
    return forward(slot, ram_root, header, header.opcode, size, reply);
}

bool name_matches(size_t size) {
    if (size != sizeof(NAME) - 1) { return false; }
    const char* name = sys_ipc_base() + RECEIVE_AT + DATA_AT;
    for (size_t i = 0; i < size; ++i) {
        if (name[i] != NAME[i]) { return false; }
    }
    return true;
}

bool serve_parent() {
    for (;;) {
        const uint64_t got = sys_channel_recv(PARENT, RECEIVE_AT, MESSAGE_BYTES, HANDLES_AT, 4);
        if (got == static_cast<uint64_t>(ABI_ERR_WOULD_BLOCK)) { return true; }
        if (sys_is_error(got)) { return false; }
        abi_message_header header{};
        const size_t size    = static_cast<uint32_t>(got);
        const uint64_t count = got >> 32;
        if (size >= DATA_AT) { sys_copy_in(&header, RECEIVE_AT, DATA_AT); }

        if (header.opcode == ABI_COORD_OP_REGISTER && header.txid == REGISTER_TXID && size == DATA_AT && count == 0 &&
            header.status == 0) {
            const abi_message_header ready{ABI_COORD_OP_READY, 0, 0};
            sys_copy_out(0, &ready, sizeof(ready));
            if (sys_is_error(sys_channel_send(PARENT, 0, sizeof(ready), 0, 0))) { return false; }
            continue;
        }
        if (header.opcode != ABI_COORD_OP_CONNECTION || header.status != 0 || header.txid != 0 || count != 1 ||
            size < DATA_AT || !name_matches(size - DATA_AT)) {
            sys_close_arrived(got, HANDLES_AT);
            return false;
        }
        uint64_t handle;
        sys_copy_in(&handle, HANDLES_AT, sizeof(handle));
        if (server.attach(handle) == ENDPOINT_LIMIT) { (void)sys_handle_close(handle); }
    }
}

bool receive_roots() {
    const auto signals = sys_object_wait(PARENT, READABLE | CLOSED, 0);
    if (sys_is_error(signals) || !(signals & READABLE)) { return false; }
    const auto got = sys_channel_recv(PARENT, RECEIVE_AT, MESSAGE_BYTES, HANDLES_AT, 2);
    if (sys_is_error(got)) { return false; }
    abi_message_header header{};
    sys_copy_in(&header, RECEIVE_AT, DATA_AT);
    if ((got >> 32) != 2 || static_cast<uint32_t>(got) != DATA_AT || header.opcode != NAMESPACE_ROOTS ||
        header.status || header.txid != 1) {
        sys_close_arrived(got, HANDLES_AT);
        return false;
    }
    sys_copy_in(&ram_root, HANDLES_AT, sizeof(ram_root));
    sys_copy_in(&boot_root, HANDLES_AT + sizeof(ram_root), sizeof(boot_root));
    return true;
}

bool startup() {
    const uint64_t got = sys_channel_recv(PARENT, RECEIVE_AT, MESSAGE_BYTES, HANDLES_AT, 4);
    if (sys_is_error(got)) { return false; }
    sys_close_arrived(got, HANDLES_AT);
    if ((got >> 32) != 3 || !receive_roots()) {
        sys_print("files: cannot receive filesystem roots\n");
        return false;
    }
    if (!server.start(READABLE | CLOSED)) {
        sys_print("files: cannot bind parent mailbox\n");
        return false;
    }
    // Signal readiness separately after init acknowledges registration.
    const abi_message_header registration{ABI_COORD_OP_REGISTER, 0, REGISTER_TXID};
    sys_copy_out(0, &registration, DATA_AT);
    sys_copy_out(DATA_AT, NAME, sizeof(NAME) - 1);
    return !sys_is_error(sys_channel_send(PARENT, 0, DATA_AT + sizeof(NAME) - 1, 0, 0));
}

}  // namespace

extern "C" int main() {
    if (!startup()) { return 1; }
    return server.run(prepare_reply, serve_parent, resume);
}
