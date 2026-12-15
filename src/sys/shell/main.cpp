#include <abi/message.h>
#include <abi/syscall.h>
#include <fileservice/protocol.h>
#include <sys.h>

namespace {
using namespace fileservice;
constexpr size_t HEADER  = sizeof(abi_message_header);
constexpr size_t HANDLES = MESSAGE_BYTES;
constexpr uint32_t CHUNK = MESSAGE_BYTES - HEADER;

struct Endpoint {
    uint64_t handle = UINT64_MAX;
    ~Endpoint() {
        if (handle != UINT64_MAX) { (void)sys_handle_close(handle); }
    }
};

template <typename T> T field(size_t at) {
    T value;
    sys_copy_in(&value, at, sizeof(value));
    return value;
}

enum class Result { OK, COMMAND_ERROR, FATAL };

// One synchronous request at a time. A timeout ends the session, so no late
// reply can be mistaken for the result of another command.
Result request(uint64_t channel, uint32_t opcode, size_t payload, size_t& size, Endpoint* opened = nullptr) {
    static uint64_t txid = 0;
    const abi_message_header header{opcode, 0, ++txid};
    sys_copy_out(0, &header, HEADER);
    if (sys_is_error(sys_channel_send(channel, 0, HEADER + payload, 0, 0))) { return Result::FATAL; }
    const auto signals =
        sys_object_wait(channel, ABI_CHANNEL_SIGNAL_READABLE | ABI_CHANNEL_SIGNAL_PEER_CLOSED, STARTUP_TIMEOUT_NS);
    if (sys_is_error(signals) || !(signals & ABI_CHANNEL_SIGNAL_READABLE)) { return Result::FATAL; }
    const auto got = sys_channel_recv(channel, 0, MESSAGE_BYTES, HANDLES, ABI_CHANNEL_MAX_MESSAGE_HANDLES);
    if (sys_is_error(got)) { return Result::FATAL; }
    size             = static_cast<uint32_t>(got);
    const auto reply = size >= HEADER ? field<abi_message_header>(0) : abi_message_header{};
    if (reply.txid != txid || reply.opcode != opcode || (got >> 32) != (opened && !reply.status ? 1u : 0u) ||
        ((opened || reply.status) && size != HEADER)) {
        sys_close_arrived(got, HANDLES);
        return Result::FATAL;
    }
    if (reply.status) {
        sys_print(reply.status == NOT_FOUND ? "shell: not found\n" : "shell: request failed\n");
        return Result::COMMAND_ERROR;
    }
    if (opened) { opened->handle = field<uint64_t>(HANDLES); }
    return Result::OK;
}

Result open_node(uint64_t root, const char* path, uint32_t right, Endpoint& node) {
    const uint32_t masks[] = {right, 0};
    sys_copy_out(HEADER, masks, sizeof(masks));
    size_t size;
    return request(root, OPEN_RIGHTS, sizeof(masks) + sys_stage(HEADER + sizeof(masks), path), size, &node);
}

Result list(uint64_t directory) {
    uint64_t cursor = 0;
    do {
        sys_copy_out(HEADER, &cursor, sizeof(cursor));
        size_t size;
        auto result = request(directory, READ_DIR, sizeof(cursor), size);
        if (result != Result::OK) { return result; }
        size_t at = HEADER + sizeof(cursor) + sizeof(uint32_t);
        if (size < at) { return Result::FATAL; }
        const auto next = field<uint64_t>(HEADER);
        const auto end  = field<uint32_t>(HEADER + sizeof(cursor));
        if (end != (next == 0 ? 1u : 0u) || (next && (next == cursor || size == at))) { return Result::FATAL; }
        cursor = next;
        while (at < size) {
            if (size - at < 3) { return Result::FATAL; }
            const size_t length = field<uint16_t>(at);
            const auto kind     = field<uint8_t>(at + 2);
            at += 3;
            if (!length || length > size - at || (kind != FILE && kind != DIRECTORY)) { return Result::FATAL; }
            // Reuse the consumed message prefix to print each complete line in one write.
            char* bytes = sys_ipc_base();
            for (size_t i = 0; i < length; ++i) { bytes[i] = bytes[at + i]; }
            const auto suffix = sys_stage(length, kind == DIRECTORY ? "/\n" : "\n");
            if (sys_write(0, length + suffix) != length + suffix) { return Result::FATAL; }
            at += length;
        }
    } while (cursor);
    return Result::OK;
}

Result read_chunk(uint64_t file, uint64_t offset, size_t& length) {
    sys_copy_out(HEADER, &offset, sizeof(offset));
    sys_copy_out(HEADER + sizeof(offset), &CHUNK, sizeof(CHUNK));
    size_t size;
    auto result = request(file, READ, sizeof(offset) + sizeof(CHUNK), size);
    if (result == Result::OK) { length = size - HEADER; }
    return result;
}

Result cat(uint64_t file) {
    uint64_t offset = 0;
    for (;;) {
        size_t length;
        auto result = read_chunk(file, offset, length);
        if (result != Result::OK || !length) { return result; }
        if (sys_write(HEADER, length) != length) { return Result::FATAL; }
        offset += length;
    }
}

Result execute(uint64_t root, const char* line) {
    const bool ls   = line[0] == 'l' && line[1] == 's' && line[2] == ' ';
    const bool show = line[0] == 'c' && line[1] == 'a' && line[2] == 't' && line[3] == ' ';
    if (!ls && !show) {
        sys_print("shell: expected ls or cat\n");
        return Result::COMMAND_ERROR;
    }
    const char* path = line + (ls ? 3 : 4);
    if (*path != '/') {
        sys_print("shell: expected absolute path\n");
        return Result::COMMAND_ERROR;
    }
    Endpoint node;
    if (path[1]) {
        auto result = open_node(root, path + 1, ls ? LIST : READ_BYTES, node);
        if (result != Result::OK) { return result; }
    }
    const auto target = path[1] ? node.handle : root;
    return ls ? list(target) : cat(target);
}

bool run(uint64_t root, uint64_t script) {
    // Commands also use the IPC buffer. Preserve the unread script bytes across them.
    char chunk[CHUNK];
    char line[sizeof("cat /") + MAX_PATH_BYTES];
    size_t used     = 0;
    bool invalid    = false;
    uint64_t offset = 0;
    for (;;) {
        size_t length;
        if (read_chunk(script, offset, length) != Result::OK) { return false; }
        // Treat EOF as a final newline for unterminated scripts.
        if (length) {
            sys_copy_in(chunk, HEADER, length);
        } else {
            chunk[0] = '\n';
        }
        for (size_t i = 0; i < (length ? length : 1); ++i) {
            const char c = chunk[i];
            if (c == '\n') {
                if (used && line[used - 1] == '\r') { --used; }
                line[used] = '\0';
                if (invalid) {
                    sys_print("shell: invalid command line\n");
                } else if (used && execute(root, line) == Result::FATAL) {
                    return false;
                }
                used    = 0;
                invalid = false;
            } else if (c == '\0' || used == sizeof(line) - 1) {
                invalid = true;
            } else {
                line[used++] = c;
            }
        }
        if (!length) { return true; }
        offset += length;
    }
}
}  // namespace

extern "C" int main() {
    const auto got = sys_channel_recv(ABI_BOOTSTRAP_HANDLE, 0, HEADER, HANDLES, 3);
    if (sys_is_error(got)) { return 1; }
    sys_close_arrived(got, HANDLES);
    if (got != (uint64_t{3} << 32)) { return 1; }

    Endpoint root, script;
    size_t size;
    if (request(ABI_BOOTSTRAP_HANDLE, ABI_COORD_OP_CONNECT, sys_stage(HEADER, NAME), size, &root) != Result::OK ||
        open_node(root.handle, "boot/etc/shell.rc", READ_BYTES, script) != Result::OK) {
        sys_print("shell: startup failed\n");
        return 1;
    }
    sys_print("shell: reading /boot/etc/shell.rc\n");
    if (!run(root.handle, script.handle)) {
        sys_print("shell: batch failed\n");
        return 1;
    }
    sys_print("shell: batch complete\n");
    return 0;
}
