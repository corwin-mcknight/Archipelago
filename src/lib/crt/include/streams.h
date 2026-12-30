#pragma once

#include <abi/message.h>
#include <abi/syscall.h>
#include <startup.h>
#include <sys.h>

#ifdef __cplusplus
extern "C" {
#endif

// Borrow the validated handles for the lifetime of the startup record.
extern uint64_t stream_input, stream_output, stream_diagnostic;
void stream_use(const startup* packet);
int stream_write(uint64_t handle, const char* bytes, size_t length);
int stream_read_char(void);

#ifdef __cplusplus
}

namespace streams {
inline constexpr char TERMINAL_CONTROL[] = "terminal.interrupt";
constexpr uint64_t NONE     = STARTUP_NONE;
inline uint64_t& input      = stream_input;
inline uint64_t& output     = stream_output;
inline uint64_t& diagnostic = stream_diagnostic;

// For legacy bootstrap programs using STDIO. Native applications, including
// the shell, already have their streams when the CRT enters app_main.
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
        const auto rights = ABI_RIGHT_DUPLICATE | ABI_RIGHT_WAIT | (i ? ABI_RIGHT_WRITE : ABI_RIGHT_READ);
        const auto info   = sys_obj_info(ends[i]);
        if (static_cast<uint32_t>(info) != ABI_TYPE_SOCKET || (info >> 32) != rights) {
            sys_close_arrived(got, at);
            return false;
        }
    }
    input      = ends[0];
    output     = ends[1];
    diagnostic = ends[2];
    return true;
}

// Give the child only the requested direction and WAIT. Never move an original, even
// when a later duplicate fails. The caller owns the packet on both return paths.
inline bool share(startup& packet, uint64_t in = input, uint64_t out = output, uint64_t err = diagnostic) {
    auto& r = packet.record;
    if (r.input || r.output || r.diagnostic || (out == NONE) != (err == NONE) || (in != NONE && out == NONE)) {
        return false;
    }
    const uint64_t originals[] = {in, out, err};
    uint16_t* slots[]          = {&r.input, &r.output, &r.diagnostic};
    const auto before          = r.handle_count;
    for (size_t i = 0; i < 3; ++i) {
        if (originals[i] == NONE) { continue; }
        const auto rights = ABI_RIGHT_WAIT | (i ? ABI_RIGHT_WRITE : ABI_RIGHT_READ);
        const auto copy   = sys_handle_duplicate(originals[i], rights);
        const auto info   = sys_is_error(copy) ? NONE : sys_obj_info(copy);
        if (static_cast<uint32_t>(info) != ABI_TYPE_SOCKET || (info >> 32) != rights ||
            !startup_attach(&packet, slots[i], copy)) {
            if (!sys_is_error(copy)) { sys_handle_close(copy); }
            while (r.handle_count > before) { sys_handle_close(packet.handles[--r.handle_count]); }
            r.input = r.output = r.diagnostic = 0;
            return false;
        }
    }
    return true;
}

inline bool interactive() { return input != NONE; }

inline int read_char() { return stream_read_char(); }
inline bool write(const char* bytes, size_t length, uint64_t handle = output) {
    return stream_write(handle, bytes, length) != 0;
}

inline bool print(const char* text, uint64_t handle = output) {
    size_t length = 0;
    while (text[length]) { ++length; }
    return write(text, length, handle);
}
inline bool error(const char* text) { return print(text, diagnostic); }
}  // namespace streams
#endif
