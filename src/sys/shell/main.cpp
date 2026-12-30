#include <abi/message.h>
#include <abi/syscall.h>
#include <elf/run.h>
#include <fileservice/protocol.h>
#include <streams.h>
#include <sys.h>

#include "path.h"

namespace {
using namespace fileservice;
constexpr size_t HEADER = sizeof(abi_message_header);
static_assert(executor::MAX_PATH == MAX_PATH_BYTES + 1 && sizeof(shell::Path::text) == executor::MAX_PATH + 1);
constexpr size_t HANDLES = MESSAGE_BYTES;
constexpr uint32_t CHUNK = MESSAGE_BYTES - HEADER;

struct Endpoint {
    uint64_t handle = UINT64_MAX;
    ~Endpoint() {
        if (!sys_is_error(handle)) { (void)sys_handle_close(handle); }
    }
};

template <typename T> T field(size_t at) {
    T value;
    sys_copy_in(&value, at, sizeof(value));
    return value;
}

enum class Result { OK, COMMAND_ERROR, FATAL, EXIT };

// Keep recoverable feedback in order with the echo and next prompt, even on paste.
Result error(const char* text) {
    bool ok = streams::interactive() ? streams::print(text) : streams::error(text);
    return ok ? Result::COMMAND_ERROR : Result::FATAL;
}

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
    switch (reply.status) {
        case 0: break;
        case NOT_FOUND: return error("shell: not found\n");
        case INVALID_PATH: return error("shell: invalid path\n");
        case READ_ONLY: return error("shell: read-only filesystem\n");
        case ALREADY_EXISTS: return error("shell: already exists\n");
        case WRONG_KIND: return error("shell: wrong file type\n");
        default: return error("shell: request failed\n");
    }
    if (opened) { opened->handle = field<uint64_t>(HANDLES); }
    return Result::OK;
}

Result open_node(uint64_t root, const char* path, uint32_t right, Endpoint& node, uint32_t ceiling = 0,
                 uint32_t op = OPEN_RIGHTS) {
    const uint32_t masks[] = {right, ceiling};
    sys_copy_out(HEADER, masks, sizeof(masks));
    size_t size;
    return request(root, op, sizeof(masks) + sys_stage(HEADER + sizeof(masks), path), size, &node);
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
            if (!streams::write(bytes, length + suffix)) { return Result::FATAL; }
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
        // Never feed an executable or terminal escape sequence to the console.
        const char* data = sys_ipc_base() + HEADER;
        for (size_t i = 0; i < length; ++i) {
            const auto c = static_cast<unsigned char>(data[i]);
            if ((c < 32 && c != '\n' && c != '\r' && c != '\t') || (c >= 127 && c < 160)) {
                return error("shell: binary data\n");
            }
        }
        if (!streams::write(data, length)) { return Result::FATAL; }
        offset += length;
    }
}

bool same(const char* a, const char* b) {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

char* spaces(char* text) {
    while (*text == ' ' || *text == '\t') { ++text; }
    return text;
}

// Split a token in place. The final argument (including any spaces) is left intact.
char* token(char*& text) {
    char* start = spaces(text);
    text        = start;
    while (*text && *text != ' ' && *text != '\t') { ++text; }
    if (*text) { *text++ = '\0'; }
    text = spaces(text);
    return start;
}

Result write_line(uint64_t root, char* path, const char* text, bool create) {
    if (*path != '/' || !path[1] || !*text) { return error("shell: expected path text\n"); }
    ++path;
    Endpoint parent, file;
    uint64_t directory = root;
    if (create) {
        // CREATE takes a single component and attenuates the new file's rights.
        char* slash = nullptr;
        for (char* p = path; *p; ++p) {
            if (*p == '/') { slash = p; }
        }
        if (slash) {
            if (slash == path || !slash[1]) { return error("shell: invalid path\n"); }
            *slash      = '\0';
            auto result = open_node(root, path, CREATE_CHILD, parent, APPEND_BYTES);
            if (result != Result::OK) { return result; }
            directory = parent.handle;
            path      = slash + 1;
        }
    }
    auto result = open_node(directory, path, APPEND_BYTES, file, 0, create ? CREATE : OPEN_RIGHTS);
    if (result != Result::OK) { return result; }
    sys_copy_out(HEADER, &APPEND_OFFSET, sizeof(APPEND_OFFSET));
    const size_t length                                     = sys_stage(HEADER + sizeof(APPEND_OFFSET), text);
    sys_ipc_base()[HEADER + sizeof(APPEND_OFFSET) + length] = '\n';
    size_t size;
    result = request(file.handle, WRITE, sizeof(APPEND_OFFSET) + length + 1, size);
    return result == Result::OK && size != HEADER ? Result::FATAL : result;
}

struct Session {
    uint64_t root;
    uint64_t view;
    shell::Path cwd;
    uint64_t control    = STARTUP_NONE;
    uint64_t generation = 0;
};

Result change_directory(Session& session, const char* input) {
    shell::Path next;
    if (!next.resolve(session.cwd.text, *input ? input : "/")) { return error("shell: invalid path\n"); }
    if (next.text[1]) {
        Endpoint candidate;
        auto result = open_node(session.root, next.text + 1, LIST | LOOKUP, candidate);
        if (result != Result::OK) { return result; }
        // A writable node can have children even if STAT currently calls it
        // a file. Ask the provider whether it actually supports listing.
        const uint64_t cursor = 0;
        sys_copy_out(HEADER, &cursor, sizeof(cursor));
        size_t size;
        result = request(candidate.handle, READ_DIR, sizeof(cursor), size);
        if (result != Result::OK) { return result; }
        if (size < HEADER + sizeof(cursor) + sizeof(uint32_t)) { return Result::FATAL; }
    }
    session.cwd = next;
    return Result::OK;
}

struct Arguments {
    startup packet;
    Arguments() { startup_init(&packet); }
    ~Arguments() { startup_close(&packet); }
};

Result launch_error(executor::Status status) {
    switch (status) {
        case executor::Status::MISSING: return error("shell: executable not found\n");
        case executor::Status::INVALID_PATH: return error("shell: invalid path\n");
        case executor::Status::DENIED: return error("shell: launch denied\n");
        case executor::Status::INVALID_ELF: return error("shell: invalid executable\n");
        case executor::Status::INVALID_MANIFEST: return error("shell: invalid manifest\n");
        case executor::Status::MISSING_SERVICE: return error("shell: missing service\n");
        default: return error("shell: launch failed\n");
    }
}

// Each launch has a private port. The terminal echoes the current generation
// for Ctrl-C, so a delayed notification can never target the next command.
struct Foreground {
    static constexpr uint64_t INTERRUPT = 1, DONE = 2;
    uint64_t control    = STARTUP_NONE;
    uint64_t generation = 0;
    Endpoint port;

    bool notify(uint64_t value) const {
        return streams::write(reinterpret_cast<const char*>(&value), sizeof(value), control);
    }

    bool begin(Session& session) {
        if (session.control == STARTUP_NONE) { return true; }
        port.handle = sys_port_create();
        if (sys_is_error(port.handle) ||
            sys_port_bind(port.handle, session.control, INTERRUPT, ABI_SOCKET_SIGNAL_READABLE)) {
            return false;
        }
        control = session.control;
        if (!++session.generation) { ++session.generation; }
        generation = session.generation;
        return notify(generation);
    }

    bool interrupted() const {
        // Drain stale notifications completely so the next readable edge wakes us.
        while (sys_socket_read(control, 0, sizeof(generation)) == sizeof(generation)) {
            if (field<uint64_t>(0) == generation) { return true; }
        }
        return false;
    }

    bool wait(uint64_t task) {
        if (control != STARTUP_NONE && !sys_port_bind(port.handle, task, DONE, ABI_TASK_SIGNAL_TERMINATED)) {
            while (!sys_port_wait(port.handle, 0, 0)) {
                if (field<uint64_t>(0) == DONE) { return true; }
                if (interrupted()) {
                    (void)sys_task_kill(task);
                    break;
                }
            }
        }
        // Kill is asynchronous. A detached launch or an unavailable port also
        // uses the direct wait before the shell can resume consuming input.
        return !sys_is_error(sys_object_wait(task, ABI_TASK_SIGNAL_TERMINATED, 0));
    }

    ~Foreground() {
        if (control != STARTUP_NONE) { (void)notify(0); }
    }
};

Result wait_foreground(uint64_t task, Foreground& foreground) {
    constexpr uint64_t rights = ABI_RIGHT_READ | ABI_RIGHT_WRITE | ABI_RIGHT_WAIT;
    if ((sys_obj_info(task) >> 32) != rights) { return error("shell: invalid task handle\n"); }
    SysTaskResult result{};
    if (!foreground.wait(task) || sys_task_result(task, &result)) { return error("shell: cannot observe program\n"); }
    if (result.cause == ABI_TASK_EXIT_KILLED) { return error("shell: program stopped\n"); }
    if (result.cause != ABI_TASK_EXIT_EXITED) { return error("shell: program faulted\n"); }
    if (!result.status) { return Result::OK; }
    char number[12];
    size_t pos    = sizeof(number);
    number[--pos] = 0;
    number[--pos] = '\n';
    while (result.status) {
        number[--pos] = static_cast<char>('0' + result.status % 10);
        result.status /= 10;
    }
    if (error("shell: program exited ") == Result::FATAL) { return Result::FATAL; }
    return error(number + pos);
}

Result external(Session& session, const char* command, char* line) {
    bool explicit_path = false;
    for (auto* p = command; *p; ++p) {
        if (*p == '/') { explicit_path = true; }
    }
    shell::Path path;
    if ((!explicit_path && (same(command, ".") || same(command, ".."))) ||
        !path.resolve(explicit_path ? session.cwd.text : "/boot/bin", command) || !path.text[1]) {
        return error("shell: invalid path\n");
    }
    size_t length = 0;
    while (path.text[length]) { ++length; }
    Arguments args;
    auto& packet = args.packet;
    while (*line) {
        if (!startup_add_string(&packet, token(line))) { return error("shell: too many arguments\n"); }
    }
    // Every launch moves a new connection. The shell keeps its own root.
    Endpoint directory;
    if (session.cwd.text[1]) {
        auto result = open_node(session.root, session.cwd.text + 1, LIST | LOOKUP, directory);
        if (result != Result::OK) { return result; }
    } else {
        directory.handle = sys_registry_acquire(session.view, "files");
    }
    if (sys_is_error(directory.handle) || !startup_directory(&packet, session.cwd.text, directory.handle)) {
        return error("shell: cannot share directory\n");
    }
    directory.handle = STARTUP_NONE;
    if (!streams::share(packet)) { return error("shell: cannot share streams\n"); }
    Endpoint client{sys_registry_acquire(session.view, "run")};
    if (sys_is_error(client.handle)) { return error("shell: executor unavailable\n"); }
    Foreground foreground;
    if (!foreground.begin(session)) { return error("shell: terminal unavailable\n"); }
    const abi_message_header header{executor::RUN, 0, 1};
    const auto& r = packet.record;
    sys_copy_out(0, &header, HEADER);
    sys_copy_out(HEADER, &r, r.size);
    sys_copy_out(HEADER + r.size, path.text, length);
    sys_copy_out(executor::CARGO, packet.handles, r.handle_count * sizeof(uint64_t));
    if (sys_channel_send(client.handle, 0, HEADER + r.size + length, executor::CARGO, r.handle_count)) {
        return error("shell: launch failed\n");
    }
    packet.record.handle_count = 0;  // The request owns the moved copies.
    auto ready = sys_object_wait(client.handle, ABI_CHANNEL_SIGNAL_READABLE | ABI_CHANNEL_SIGNAL_PEER_CLOSED,
                                 STARTUP_TIMEOUT_NS);
    if (sys_is_error(ready) || !(ready & ABI_CHANNEL_SIGNAL_READABLE)) { return error("shell: launch unavailable\n"); }
    auto got = sys_channel_recv(client.handle, 0, HEADER, HANDLES, 1);
    if (sys_is_error(got)) { return error("shell: launch failed\n"); }
    auto reply = field<abi_message_header>(0);
    if (static_cast<uint32_t>(got) != HEADER || reply.opcode != header.opcode || reply.txid != header.txid ||
        (got >> 32) != (reply.status ? 0u : 1u)) {
        sys_close_arrived(got, HANDLES);
        return error("shell: invalid launch reply\n");
    }
    if (reply.status) { return launch_error(static_cast<executor::Status>(reply.status)); }
    Endpoint task{field<uint64_t>(HANDLES)};
    return wait_foreground(task.handle, foreground);
}

Result execute(Session& session, char* line) {
    char* command = token(line);
    if (!*command) { return Result::OK; }
    if (same(command, "exit")) { return Result::EXIT; }
    if (same(command, "help")) {
        return streams::print(
                   "cd [path]           Change directory, or return to /\n"
                   "ls [path]           List a directory\n"
                   "cat path            Print a file\n"
                   "write path text     Create a file with one line\n"
                   "append path text    Add a line to an existing file\n"
                   "pwd                 Print the current directory\n"
                   "name [arguments]    Run a program from /boot/bin or by path\n"
                   "exit                Leave the shell\n")
                   ? Result::OK
                   : Result::FATAL;
    }
    if (same(command, "cd")) { return change_directory(session, line); }
    const bool ls     = same(command, "ls");
    const bool write  = same(command, "write");
    const bool append = same(command, "append");
    if (!ls && !write && !append && !same(command, "cat")) { return external(session, command, line); }
    const char* input = write || append ? token(line) : (ls && !*line ? "." : line);
    shell::Path path;
    if (!path.resolve(session.cwd.text, input)) { return error("shell: invalid path\n"); }
    if (write || append) { return write_line(session.root, path.text, line, write); }
    Endpoint node;
    if (path.text[1]) {
        auto result = open_node(session.root, path.text + 1, ls ? LIST : READ_BYTES, node);
        if (result != Result::OK) { return result; }
    }
    const auto target = path.text[1] ? node.handle : session.root;
    return ls ? list(target) : cat(target);
}

// Once a line overflows, consume its tail without dispatching a partial command.
constexpr size_t LINE_BYTES = 512;
static_assert(LINE_BYTES + sizeof(APPEND_OFFSET) <= CHUNK);

bool prompt(Session& session) {
    bool after_cr = false;
    if (!streams::print("Archipelago userspace shell. Type help for commands.\n")) { return false; }
    for (;;) {
        if (!streams::print("archipelago> ")) { return false; }
        char line[LINE_BYTES];
        size_t used   = 0;
        bool overflow = false;
        for (;;) {
            const int input = streams::read_char();
            if (input < 0 || input == 4) { return streams::print("\n"); }
            if (after_cr && input == '\n') {
                after_cr = false;
                continue;
            }
            after_cr = input == '\r';
            if (after_cr || input == '\n') {
                if (!streams::print("\n")) { return false; }
                break;
            }
            if (input == 3 || input == 21) {
                while (used) {
                    --used;
                    if (!streams::print("\b \b")) { return false; }
                }
                overflow = false;
                if (input == 3) {
                    if (!streams::print("^C\n")) { return false; }
                    break;
                }
                continue;
            }
            if (overflow) { continue; }
            if (input == '\b' || input == 127) {
                if (used) {
                    --used;
                    if (!streams::print("\b \b")) { return false; }
                }
                continue;
            }
            if (input < 32 || input > 126) { continue; }
            if (used == sizeof(line) - 1) {
                overflow = true;
                continue;
            }
            line[used++] = static_cast<char>(input);
            if (!streams::write(&line[used - 1], 1)) { return false; }
        }
        line[used]        = '\0';
        const auto result = overflow ? error("shell: line too long\n") : execute(session, line);
        if (result == Result::EXIT) { return true; }
        if (result == Result::FATAL) { return false; }
    }
}

bool run(Session& session, uint64_t script) {
    // Commands also use the IPC buffer. Preserve the unread script bytes across them.
    char chunk[CHUNK];
    char line[LINE_BYTES];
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
                    streams::error("shell: invalid command line\n");
                } else if (used) {
                    const auto result = execute(session, line);
                    if (result == Result::EXIT) { return true; }
                    if (result == Result::FATAL) { return false; }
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

int shell_main(const startup* packet) {
    Session session{startup_handle(packet, packet->record.directory), startup_handle(packet, packet->record.view), {}};
    const auto* cwd = packet->record.text + packet->record.cwd.offset;
    if (!same(cwd, "/")) { return 1; }
    if (streams::interactive()) {
        session.control = startup_named(packet, streams::TERMINAL_CONTROL);
        return prompt(session) ? 0 : 1;
    }
    const auto* path = startup_argument(packet, 0);
    Endpoint script;
    if (!path || path[0] != '/' || !path[1] || open_node(session.root, path + 1, READ_BYTES, script) != Result::OK) {
        streams::error("shell: startup failed\n");
        return 1;
    }
    streams::print("shell: reading ");
    streams::print(path);
    streams::print("\n");
    if (!run(session, script.handle)) {
        streams::error("shell: batch failed\n");
        return 1;
    }
    streams::print("shell: batch complete\n");
    return 0;
}
