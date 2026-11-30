#pragma once

#include <abi/message.h>
#include <abi/syscall.h>
#include <fileservice/protocol.h>
#include <sys.h>

namespace fileservice {

constexpr size_t ENDPOINT_LIMIT = 64;
constexpr uint64_t NONE         = UINT64_MAX;
constexpr uint64_t PARENT       = ABI_BOOTSTRAP_HANDLE;
constexpr uint64_t PARENT_KEY   = ENDPOINT_LIMIT;
constexpr uint64_t CLOSED       = ABI_CHANNEL_SIGNAL_PEER_CLOSED;
constexpr uint64_t READABLE     = ABI_CHANNEL_SIGNAL_READABLE;
constexpr uint64_t WRITABLE     = ABI_CHANNEL_SIGNAL_WRITABLE;
constexpr size_t RECEIVE_AT     = MESSAGE_BYTES;
constexpr size_t HANDLES_AT     = 0;
constexpr size_t SEND_HANDLE_AT = RECEIVE_AT;
constexpr size_t DATA_AT        = sizeof(abi_message_header);

struct Reply {
    char bytes[MESSAGE_BYTES];
    size_t size;
    uint64_t handle;
};
struct Endpoint {
    uint64_t handle;
    bool active;
    Reply reply;
    uint64_t awaited;
    bool owns_awaited;
};

inline void copy_bytes(char* out, const void* source, size_t size) {
    const auto* in = static_cast<const char*>(source);
    for (size_t i = 0; i < size; ++i) { out[i] = in[i]; }
}

template <typename T> T get(size_t offset) {
    T value;
    sys_copy_in(&value, RECEIVE_AT + DATA_AT + offset, sizeof(value));
    return value;
}

// Transfers the optional handle exactly once. The caller owns cleanup on error.
inline bool transmit(uint64_t target, Reply& reply) {
    sys_copy_out(0, reply.bytes, reply.size);
    const bool attached = reply.handle != NONE;
    if (attached) { sys_copy_out(SEND_HANDLE_AT, &reply.handle, sizeof(reply.handle)); }
    if (sys_is_error(sys_channel_send(target, 0, reply.size, SEND_HANDLE_AT, attached ? 1 : 0))) { return false; }
    reply.handle = NONE;
    reply.size   = 0;
    return true;
}

// Each process owns a port and an endpoint table. A full reply queue pauses
// only its own endpoint, retaining at most one reply and its attached handle.
class EndpointServer {
   public:
    static constexpr size_t MOUNT_KEY = PARENT_KEY + 1 + ENDPOINT_LIMIT;
    using Handler                     = bool (*)(size_t slot, Reply& reply, size_t message_size);
    bool start(uint64_t parent_mask) {
        port = sys_port_create();
        return !sys_is_error(port) && !sys_is_error(sys_port_bind(port, PARENT, PARENT_KEY, parent_mask));
    }

    bool bind(uint64_t handle, uint64_t key, uint64_t mask) {
        return !sys_is_error(sys_port_bind(port, handle, key, mask));
    }

    void unbind(uint64_t key) { (void)sys_port_unbind(port, key); }

    // Keep watching the public client for closure while another channel makes progress.
    bool await(size_t slot, uint64_t handle, uint64_t mask, bool take_ownership) {
        if (!bind(handle, PARENT_KEY + 1 + slot, mask | CLOSED)) { return false; }
        endpoints[slot].awaited      = handle;
        endpoints[slot].owns_awaited = take_ownership;
        return true;
    }

    size_t attach(uint64_t handle) {
        for (size_t i = 0; i < ENDPOINT_LIMIT; ++i) {
            if (endpoints[i].active) { continue; }
            if (sys_is_error(sys_port_bind(port, handle, i, READABLE | CLOSED))) { break; }
            endpoints[i].handle       = handle;
            endpoints[i].active       = true;
            endpoints[i].awaited      = NONE;
            endpoints[i].reply.size   = 0;
            endpoints[i].reply.handle = NONE;
            return i;
        }
        return ENDPOINT_LIMIT;
    }

    void close_endpoint(size_t slot) {
        auto& endpoint = endpoints[slot];
        clear_wait(slot);
        (void)sys_port_unbind(port, slot);
        if (endpoint.reply.handle != NONE) { (void)sys_handle_close(endpoint.reply.handle); }
        (void)sys_handle_close(endpoint.handle);
        endpoint.active = false;
    }

    int run(Handler prepare_reply, bool (*serve_parent)() = nullptr, bool (*resume)(size_t, uint64_t, Reply&) = nullptr,
            void (*mounted_request)() = nullptr) {
        for (;;) {
            if (sys_is_error(sys_port_wait(port, 0, 0))) { return 1; }
            uint64_t key;
            sys_copy_in(&key, 0, sizeof(key));
            if (key == PARENT_KEY) {
                if (!serve_parent || !serve_parent()) { return 0; }
            } else if (key == MOUNT_KEY && mounted_request) {
                mounted_request();
            } else if (resume && key > PARENT_KEY && key < MOUNT_KEY) {
                const size_t slot     = key - PARENT_KEY - 1;
                auto& endpoint        = endpoints[slot];
                const auto handle     = endpoint.awaited;
                const bool owned      = endpoint.owns_awaited;
                // resume can install a new wait, so detach this one before dispatch.
                endpoint.owns_awaited = false;
                clear_wait(slot);
                bool ok = resume(slot, handle, endpoint.reply);
                if (owned) { (void)sys_handle_close(handle); }
                if (ok) {
                    finish(slot);
                } else {
                    close_endpoint(slot);
                }
            } else if (key < ENDPOINT_LIMIT && endpoints[key].active) {
                serve_endpoint(key, prepare_reply);
            }
        }
    }

   private:
    uint64_t port;
    Endpoint endpoints[ENDPOINT_LIMIT];

    bool send_reply(Endpoint& endpoint) {
        const uint64_t signals = sys_object_wait(endpoint.handle, 0, 0);
        if (sys_is_error(signals) || (signals & CLOSED)) { return false; }
        if (!(signals & WRITABLE)) { return true; }

        // This single-threaded service is the only sender on this end. After WRITABLE the peer
        // can only drain the queue or close it. An attempted send failure is terminal: attached
        // handles may already have been consumed, so we never retry them.
        return transmit(endpoint.handle, endpoint.reply);
    }

    void clear_wait(size_t slot) {
        auto& endpoint = endpoints[slot];
        if (endpoint.awaited == NONE) { return; }
        (void)sys_port_unbind(port, PARENT_KEY + 1 + slot);
        if (endpoint.owns_awaited) { (void)sys_handle_close(endpoint.awaited); }
        endpoint.awaited = NONE;
    }

    void serve_endpoint(size_t slot, Handler prepare_reply) {
        auto& endpoint         = endpoints[slot];
        const uint64_t signals = sys_object_wait(endpoint.handle, 0, 0);
        if (sys_is_error(signals) || (signals & CLOSED)) {
            close_endpoint(slot);
            return;
        }
        if (endpoint.awaited == NONE && endpoint.reply.size == 0 && (signals & READABLE)) {
            // No request takes handles. A zero handle capacity makes the kernel drop any
            // attachments and report TRUNCATED, even if it could not install them for us.
            const uint64_t got = sys_channel_recv(endpoint.handle, RECEIVE_AT, MESSAGE_BYTES, 0, 0);
            if (sys_is_error(got) || !prepare_reply(slot, endpoint.reply, got)) {
                close_endpoint(slot);
                return;
            }
        }
        finish(slot);
    }

    void finish(size_t slot) {
        auto& endpoint = endpoints[slot];
        if (endpoint.reply.size != 0 && !send_reply(endpoint)) {
            close_endpoint(slot);
            return;
        }

        // Rebind to sample current readiness and yield after one request. This both preserves
        // fairness and notices requests that arrived while READABLE was masked under backpressure.
        (void)sys_port_unbind(port, slot);
        const uint64_t mask = CLOSED | (endpoint.awaited != NONE ? 0 : endpoint.reply.size != 0 ? WRITABLE : READABLE);
        if (sys_is_error(sys_port_bind(port, endpoint.handle, slot, mask))) { close_endpoint(slot); }
    }
};
}  // namespace fileservice
