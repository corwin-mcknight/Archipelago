#include <streams.h>

uint64_t stream_input = STARTUP_NONE, stream_output = STARTUP_NONE, stream_diagnostic = STARTUP_NONE;

void stream_use(const startup* s) {
    stream_input      = startup_handle(s, s->record.input);
    stream_output     = startup_handle(s, s->record.output);
    stream_diagnostic = startup_handle(s, s->record.diagnostic);
}

int stream_read_char(void) {
    if (stream_input == STARTUP_NONE) { return -1; }
    const size_t at = sys_ipc_size() - 1;
    for (;;) {
        const uint64_t ready =
            sys_object_wait(stream_input, ABI_SOCKET_SIGNAL_READABLE | ABI_SOCKET_SIGNAL_PEER_CLOSED, 0);
        if (sys_is_error(ready) || !(ready & ABI_SOCKET_SIGNAL_READABLE)) { return -1; }
        const uint64_t got = sys_socket_read(stream_input, at, 1);
        if ((int64_t)got == ABI_ERR_WOULD_BLOCK) { continue; }
        return got == 1 ? (unsigned char)sys_ipc_base()[at] : -1;
    }
}

static int send_bytes(uint64_t handle, size_t at, size_t length) {
    if (handle == STARTUP_NONE) { return sys_write(at, length) == length; }
    while (length) {
        const uint64_t ready = sys_object_wait(handle, ABI_SOCKET_SIGNAL_WRITABLE | ABI_SOCKET_SIGNAL_PEER_CLOSED, 0);
        if (sys_is_error(ready) || (ready & ABI_SOCKET_SIGNAL_PEER_CLOSED)) { return 0; }
        const uint64_t sent = sys_socket_write(handle, at, length);
        // Another holder may have used the last free byte since the wait.
        if ((int64_t)sent == ABI_ERR_CAPACITY_EXHAUSTED) { continue; }
        if (!sent || sys_is_error(sent)) { return 0; }
        at += sent;
        length -= sent;
    }
    return 1;
}

int stream_write(uint64_t handle, const char* bytes, size_t length) {
    const uintptr_t offset = (uintptr_t)bytes - (uintptr_t)sys_ipc_base();
    if (offset < sys_ipc_size()) { return length <= sys_ipc_size() - offset && send_bytes(handle, offset, length); }
    // A live directory page may occupy the IPC window while a program prints a name.
    char saved[256];
    while (length) {
        const size_t n = length < sizeof(saved) ? length : sizeof(saved);
        sys_copy_in(saved, 0, n);
        sys_copy_out(0, bytes, n);
        int ok = send_bytes(handle, 0, n);
        sys_copy_out(0, saved, n);
        if (!ok) { return 0; }
        bytes += n;
        length -= n;
    }
    return 1;
}
