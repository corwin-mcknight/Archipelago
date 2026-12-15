#include <abi/message.h>
#include <abi/syscall.h>
#include <fileservice/protocol.h>
#include <snapshot.h>
#include <sys.h>

#include "../access.h"
#include "../archive.h"
#include "../endpoint.h"

namespace {
using namespace fileservice;

struct OpenFnode {
    NodeId node;
    Access access;
    bool control;
};

[[clang::no_destroy]] NodeStore store;
EndpointServer server;
OpenFnode fnodes[ENDPOINT_LIMIT];
uint64_t provider_id;  // Assigned by init in the root endowment.

template <typename T> void put(Reply& reply, T value) {
    copy_bytes(reply.bytes + reply.size, &value, sizeof(value));
    reply.size += sizeof(value);
}

size_t attach(uint64_t handle, NodeId node, Access access, bool control = false) {
    const size_t slot = server.attach(handle);
    if (slot != ENDPOINT_LIMIT) { fnodes[slot] = {node, access, control}; }
    return slot;
}

uint32_t open_node(const OpenFnode& endpoint, uint32_t opcode, size_t length, Reply& reply) {
    const bool create      = opcode == CREATE;
    const bool legacy      = opcode == OPEN;
    const size_t prefix    = legacy ? sizeof(uint32_t) : 2 * sizeof(uint32_t);
    const char* path       = sys_ipc_base() + RECEIVE_AT + DATA_AT + prefix;
    const size_t path_size = length - prefix;
    if (create && !store.writable()) { return READ_ONLY; }
    if (!endpoint.access.allows(create ? CREATE_CHILD : LOOKUP)) { return ACCESS_DENIED; }

    constexpr uint32_t browse = READ_BYTES | LIST | LOOKUP;
    Access child{};
    const uint32_t first = get<uint32_t>(0);
    if (legacy) {
        if (first & ~WRITE_ACCESS) { return UNSUPPORTED; }
        child.rights = READ_BYTES | (browse & endpoint.access.ceiling);
        if (first & WRITE_ACCESS) { child.rights |= READ_WRITE; }
        child.ceiling = child.rights;
    } else {
        child = {first, get<uint32_t>(sizeof(uint32_t))};
    }

    NodeId found = endpoint.node;
    if (!create) {
        // Every intermediate component needs lookup authority as well.
        if (opcode != OPEN_SELF && !(endpoint.access.ceiling & LOOKUP)) {
            for (size_t i = 0; i < path_size; ++i) {
                if (path[i] == '/') { return ACCESS_DENIED; }
            }
        }
        if (opcode != OPEN_SELF) {
            if (const auto status = store.lookup(endpoint.node, path, path_size, found)) { return status; }
        }
        constexpr uint32_t mutation = APPEND_BYTES | OVERWRITE_BYTES | CREATE_CHILD;
        if (!store.writable() && ((child.rights | child.ceiling) & mutation)) { return READ_ONLY; }
    }
    if (const auto status = endpoint.access.grant(child)) { return status; }

    if (sys_is_error(sys_channel_create(HANDLES_AT))) { return RESOURCE_EXHAUSTED; }
    uint64_t handles[2];
    sys_copy_in(handles, HANDLES_AT, sizeof(handles));
    const size_t slot = attach(handles[0], found, child);
    if (slot == ENDPOINT_LIMIT) {
        (void)sys_handle_close(handles[0]);
        (void)sys_handle_close(handles[1]);
        return RESOURCE_EXHAUSTED;
    }
    if (create) {
        // Reserve the complete reply channel before publishing the new name.
        if (const auto status = store.create(endpoint.node, path, path_size, found)) {
            server.close_endpoint(slot);
            (void)sys_handle_close(handles[1]);
            return status;
        }
        fnodes[slot].node = found;
    }
    reply.handle = handles[1];
    return 0;
}

uint32_t read_file(const OpenFnode& endpoint, Reply& reply) {
    if (!endpoint.access.allows(READ_BYTES)) { return ACCESS_DENIED; }
    const auto& node = store.node(endpoint.node);
    if (!store.writable() && node.entry.directory) { return WRONG_KIND; }
    const auto offset    = get<uint64_t>(0);
    const auto requested = get<uint32_t>(sizeof(offset));
    if (offset >= node.entry.size) { return 0; }
    size_t size = node.entry.size - offset;
    if (size > requested) { size = requested; }
    if (size > MESSAGE_BYTES - DATA_AT) { size = MESSAGE_BYTES - DATA_AT; }
    copy_bytes(reply.bytes + reply.size, node.entry.data + offset, size);
    reply.size += size;
    return 0;
}

uint32_t write_node(const OpenFnode& endpoint, size_t length) {
    if (!store.writable()) { return READ_ONLY; }
    uint64_t offset   = get<uint64_t>(0);
    const bool append = offset == APPEND_OFFSET;
    if (!endpoint.access.allows(append ? APPEND_BYTES : OVERWRITE_BYTES)) { return ACCESS_DENIED; }
    if (append) { offset = store.node(endpoint.node).entry.size; }
    const char* bytes = sys_ipc_base() + RECEIVE_AT + DATA_AT + sizeof(offset);
    return store.write(endpoint.node, offset, bytes, length - sizeof(offset));
}

uint32_t list_directory(const OpenFnode& endpoint, size_t budget, Reply& reply) {
    if (budget < DATA_AT + sizeof(uint64_t) + sizeof(uint32_t) || budget > MESSAGE_BYTES) { return UNSUPPORTED; }
    if (!endpoint.access.allows(LIST)) { return ACCESS_DENIED; }
    const NodeId id       = endpoint.node;
    const auto& directory = store.node(id);
    if (!store.writable() && !directory.entry.directory) { return WRONG_KIND; }
    const auto cursor   = get<uint64_t>(0);
    const auto child_id = static_cast<NodeId>(cursor);
    if (cursor != 0 &&
        ((cursor >> 32) != provider_id || !store.contains(child_id) || store.node(child_id).parent != id)) {
        return INVALID_CURSOR;
    }
    NodeId next = cursor == 0 ? directory.first_child : child_id;
    reply.size += sizeof(uint64_t) + sizeof(uint32_t);
    const NodeId first = next;
    while (next != 0) {
        const auto& child = store.node(next);
        const char* name  = child.entry.path + child.name_offset;
        uint16_t length   = 0;
        while (name[length] != '\0') { ++length; }
        if (reply.size + sizeof(length) + sizeof(uint8_t) + length > budget) { break; }
        put(reply, length);
        put(reply, static_cast<uint8_t>(child.entry.directory ? DIRECTORY : FILE));
        copy_bytes(reply.bytes + reply.size, name, length);
        reply.size += length;
        next = child.next;
    }
    if (first != 0 && next == first) {
        reply.size = DATA_AT;
        return UNSUPPORTED;
    }
    const uint64_t continuation = next == 0 ? 0 : (provider_id << 32) | next;
    const uint32_t end          = next == 0;
    copy_bytes(reply.bytes + DATA_AT, &continuation, sizeof(continuation));
    copy_bytes(reply.bytes + DATA_AT + sizeof(continuation), &end, sizeof(end));
    return 0;
}

bool prepare(const OpenFnode& endpoint, Reply& reply, size_t size) {
    if (size < DATA_AT) { return false; }
    abi_message_header header;
    sys_copy_in(&header, RECEIVE_AT, sizeof(header));
    if (header.status != 0 || header.txid == 0) { return false; }

    const size_t payload = size - DATA_AT;
    const Node& node     = store.node(endpoint.node);
    reply.size           = DATA_AT;
    switch (header.opcode) {
        case OPEN:
            if (payload < sizeof(uint32_t)) { return false; }
            header.status = open_node(endpoint, OPEN, payload, reply);
            break;
        case OPEN_SELF:
            if (!endpoint.control) {
                header.status = UNSUPPORTED;
                break;
            }
            if (payload != 2 * sizeof(uint32_t)) { return false; }
            header.status = open_node(endpoint, OPEN_SELF, payload, reply);
            break;
        case OPEN_RIGHTS:
        case CREATE:
            if (payload < 2 * sizeof(uint32_t)) { return false; }
            header.status = open_node(endpoint, header.opcode, payload, reply);
            break;
        case WRITE:
            if (payload < sizeof(uint64_t)) { return false; }
            header.status = write_node(endpoint, payload);
            break;
        case STAT:
            if (payload != 0) { return false; }
            put(reply, static_cast<uint64_t>(node.entry.size));
            put(reply, node.entry.directory ? DIRECTORY : FILE);
            put(reply, uint32_t{0});
            break;
        case SNAPSHOT: {
            if (payload != 0) { return false; }
            if (!endpoint.access.allows(READ_BYTES)) {
                header.status = ACCESS_DENIED;
            } else if (!store.writable() && node.entry.directory) {
                header.status = WRONG_KIND;
            } else {
                const auto image = sys_snapshot(node.entry.data, node.entry.size);
                if (sys_is_error(image)) {
                    header.status = RESOURCE_EXHAUSTED;
                } else {
                    reply.handle = image;
                    put(reply, static_cast<uint64_t>(node.entry.size));
                }
            }
            break;
        }
        case READ:
            if (payload != sizeof(uint64_t) + sizeof(uint32_t)) { return false; }
            header.status = read_file(endpoint, reply);
            break;
        case READ_DIR:
            if (payload != sizeof(uint64_t)) { return false; }
            header.status = list_directory(endpoint, MESSAGE_BYTES, reply);
            break;
        case LIST_PAGE:
            if (!endpoint.control) {
                header.status = UNSUPPORTED;
                break;
            }
            if (payload != sizeof(uint64_t) + sizeof(uint32_t)) { return false; }
            header.status = list_directory(endpoint, get<uint32_t>(sizeof(uint64_t)), reply);
            break;
        default: header.status = UNSUPPORTED; break;
    }
    copy_bytes(reply.bytes, &header, DATA_AT);
    return true;
}

bool prepare_reply(size_t slot, Reply& reply, size_t size) { return prepare(fnodes[slot], reply, size); }

uint64_t mount_channel;

// Only the daemon holds the sending end. Each message brings a fresh reply channel,
// so an allocation or handle-transfer failure cannot close the mount connection.
void serve_mount() {
    constexpr OpenFnode root{ROOT, {ALL_RIGHTS, ALL_RIGHTS}, true};
    for (;;) {
        const auto got = sys_channel_recv(mount_channel, RECEIVE_AT, MESSAGE_BYTES, HANDLES_AT, 1);
        if (got == static_cast<uint64_t>(ABI_ERR_PEER_CLOSED)) {
            server.unbind(EndpointServer::MOUNT_KEY);
            (void)sys_handle_close(mount_channel);
            return;
        }
        if (sys_is_error(got)) { return; }
        if ((got >> 32) != 1) { continue; }
        uint64_t channel;
        sys_copy_in(&channel, HANDLES_AT, sizeof(channel));
        Reply reply;
        reply.handle = NONE;
        if (prepare(root, reply, static_cast<uint32_t>(got))) { (void)transmit(channel, reply); }
        if (reply.handle != NONE) { (void)sys_handle_close(reply.handle); }
        (void)sys_handle_close(channel);
    }
}

bool receive_archive() {
    const uint64_t signals = sys_object_wait(PARENT, READABLE | CLOSED, 0);
    if (sys_is_error(signals) || (signals & CLOSED)) { return false; }
    const uint64_t got = sys_channel_recv(PARENT, RECEIVE_AT, MESSAGE_BYTES, HANDLES_AT, 4);
    if (sys_is_error(got)) { return false; }
    if ((got >> 32) != 1 || static_cast<uint32_t>(got) != DATA_AT + sizeof(abi_image_payload)) {
        sys_close_arrived(got, HANDLES_AT);
        return false;
    }
    abi_message_header header;
    sys_copy_in(&header, RECEIVE_AT, DATA_AT);
    const auto payload = get<abi_image_payload>(0);
    uint64_t vmo;
    sys_copy_in(&vmo, HANDLES_AT, sizeof(vmo));
    uint64_t mapping = NONE;
    if (header.opcode == ARCHIVE && header.status == 0 && header.txid == ARCHIVE_TXID && payload.size_bytes != 0 &&
        payload.size_bytes <= initrd::MAX_ARCHIVE_BYTES) {
        const uint64_t rounded = (payload.size_bytes + ABI_VM_PAGE_SIZE - 1) & ~(ABI_VM_PAGE_SIZE - 1);
        mapping                = sys_vmo_map(vmo, 0, 0, rounded, ABI_VM_PROT_READ);
    }
    // A successful mapping retains its own reference for the lifetime of the service.
    (void)sys_handle_close(vmo);
    return !sys_is_error(mapping) && store.load(reinterpret_cast<const void*>(mapping), payload.size_bytes);
}

bool attach_roots() {
    const uint64_t signals = sys_object_wait(PARENT, READABLE | CLOSED, 0);
    if (sys_is_error(signals) || (signals & CLOSED)) { return false; }
    const uint64_t got = sys_channel_recv(PARENT, RECEIVE_AT, MESSAGE_BYTES, HANDLES_AT, 2);
    if (sys_is_error(got)) { return false; }
    if ((got >> 32) != 2 || static_cast<uint32_t>(got) != DATA_AT) {
        sys_close_arrived(got, HANDLES_AT);
        return false;
    }
    abi_message_header header;
    sys_copy_in(&header, RECEIVE_AT, DATA_AT);
    if (header.opcode != PROVIDER_ROOT || header.txid == 0 || header.txid > INT32_MAX || header.status != 0) {
        sys_close_arrived(got, HANDLES_AT);
        return false;
    }
    provider_id = header.txid;
    uint64_t roots[2];
    sys_copy_in(roots, HANDLES_AT, sizeof(roots));
    mount_channel = roots[1];
    return attach(roots[0], ROOT, {ALL_RIGHTS, ALL_RIGHTS}, true) != ENDPOINT_LIMIT &&
           server.bind(mount_channel, EndpointServer::MOUNT_KEY, READABLE | CLOSED);
}

bool startup() {
    const uint64_t got = sys_channel_recv(PARENT, RECEIVE_AT, MESSAGE_BYTES, HANDLES_AT, 4);
    if (sys_is_error(got)) { return false; }
    sys_close_arrived(got, HANDLES_AT);
    if (got != (uint64_t{3} << 32)) { return false; }
    if (INITRD_PROVIDER) {
        if (!receive_archive()) {
            sys_print("initrd_fs: cannot receive or index initrd\n");
            return false;
        }
    } else if (!store.initialize_ram()) {
        sys_print("ramfs: cannot allocate root\n");
        return false;
    }
    if (!server.start(CLOSED) || !attach_roots()) {
        sys_print("filesystem provider: cannot bind bootstrap roots\n");
        return false;
    }
    const abi_message_header ready{PROVIDER_READY, 0, provider_id};
    sys_copy_out(0, &ready, DATA_AT);
    return !sys_is_error(sys_channel_send(PARENT, 0, DATA_AT, 0, 0));
}

}  // namespace

extern "C" int main() {
    if (!startup()) { return 1; }
    return server.run(prepare_reply, nullptr, nullptr, serve_mount);
}
