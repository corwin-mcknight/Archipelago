#pragma once

#include <abi/message.h>
#include <abi/syscall.h>
#include <startup.h>
#include <sys.h>

// Opt-in startup for programs that receive a STDIO message after their self handles.
// Bootstrap servers have distinct mailbox protocols and do not consume this message.
namespace streams {
constexpr uint64_t NONE = UINT64_MAX;
inline uint64_t input = NONE, output = NONE, diagnostic = NONE;

inline void use(const startup* packet) {
    input      = startup_handle(packet, packet->record.input);
    output     = startup_handle(packet, packet->record.output);
    diagnostic = startup_handle(packet, packet->record.diagnostic);
}

inline bool bootstrap() {
    constexpr size_t at   = sizeof(abi_message_header);
    constexpr auto parent = ABI_BOOTSTRAP_HANDLE;
    auto got              = sys_channel_recv(parent, 0, at, at, ABI_CHANNEL_MAX_MESSAGE_HANDLES);
    if (sys_is_error(got)) { return false; }
    sys_close_arrived(got, at);
    if (got != (uint64_t{3} << 32)) { return false; }
    const auto signals = sys_object_wait(parent, ABI_CHANNEL_SIGNAL_READABLE | ABI_CHANNEL_SIGNAL_PEER_CLOSED, 0);
    if (sys_is_error(signals) || !(signals & ABI_CHANNEL_SIGNAL_READABLE)) { return false; }
    got = sys_channel_recv(parent, 0, at, at, ABI_CHANNEL_MAX_MESSAGE_HANDLES);
    if (sys_is_error(got)) { return false; }
    abi_message_header header{};
    const size_t count = got >> 32;
    if (static_cast<uint32_t>(got) == at) { sys_copy_in(&header, 0, at); }
    if (header.opcode != ABI_COORD_OP_STDIO || header.status || header.txid ||
        (count != 0 && count != 2 && count != 3)) {
        sys_close_arrived(got, at);
        return false;
    }
    uint64_t ends[3] = {NONE, NONE, NONE};
    sys_copy_in(ends + (3 - count), at, count * sizeof(uint64_t));
    for (size_t i = 3 - count; i < 3; ++i) {
        const auto rights = ABI_RIGHT_WAIT | (i ? ABI_RIGHT_WRITE : ABI_RIGHT_READ);
        if ((sys_obj_info(ends[i]) >> 32) != rights) {
            sys_close_arrived(got, at);
            return false;
        }
    }
    input      = ends[0];
    output     = ends[1];
    diagnostic = ends[2];
    return true;
}

inline bool interactive() { return input != NONE; }

inline int read_char() {
    if (!interactive()) { return -1; }
    const auto signals = sys_object_wait(input, ABI_SOCKET_SIGNAL_READABLE | ABI_SOCKET_SIGNAL_PEER_CLOSED, 0);
    if (sys_is_error(signals) || !(signals & ABI_SOCKET_SIGNAL_READABLE)) { return -1; }
    const size_t at = sys_ipc_size() - 1;
    if (sys_socket_read(input, at, 1) != 1) { return -1; }
    return static_cast<unsigned char>(sys_ipc_base()[at]);
}

inline bool send_bytes(uint64_t handle, size_t at, size_t length) {
    if (handle == NONE) { return sys_write(at, length) == length; }
    while (length) {
        const auto ready = sys_object_wait(handle, ABI_SOCKET_SIGNAL_WRITABLE | ABI_SOCKET_SIGNAL_PEER_CLOSED, 0);
        if (sys_is_error(ready) || (ready & ABI_SOCKET_SIGNAL_PEER_CLOSED)) { return false; }
        const auto sent = sys_socket_write(handle, at, length);
        if (!sent || sys_is_error(sent)) { return false; }
        at += sent;
        length -= sent;
    }
    return true;
}

// A directory page may still be live in the IPC buffer while a name is printed.
inline bool write(const char* bytes, size_t length, uint64_t handle = output) {
    const auto offset = reinterpret_cast<uintptr_t>(bytes) - reinterpret_cast<uintptr_t>(sys_ipc_base());
    if (offset < sys_ipc_size()) { return length <= sys_ipc_size() - offset && send_bytes(handle, offset, length); }
    char saved[256];
    while (length) {
        const size_t n = length < sizeof(saved) ? length : sizeof(saved);
        sys_copy_in(saved, 0, n);
        sys_copy_out(0, bytes, n);
        const bool ok = send_bytes(handle, 0, n);
        sys_copy_out(0, saved, n);
        if (!ok) { return false; }
        bytes += n;
        length -= n;
    }
    return true;
}

inline bool print(const char* text, uint64_t handle = output) {
    size_t length = 0;
    while (text[length]) { ++length; }
    return write(text, length, handle);
}
inline bool error(const char* text) { return print(text, diagnostic); }
}  // namespace streams
