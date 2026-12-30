#include <abi/entitlement.h>
#include <abi/message.h>
#include <abi/syscall.h>
#include <elf/executable.h>
#include <elf/loader.h>
#include <elf/protocol.h>
#include <elf/run.h>
#include <fileservice/protocol.h>
#include <initrd/initrd.h>
#include <snapshot.h>
#include <startup.h>
#include <stddef.h>
#include <stdint.h>
#include <streams.h>
#include <sys.h>

#include "bootstrap.h"
#include "catalog.h"

// The coordinator: the one task the kernel launches, and both process manager and service broker
// for everything else (docs/Design/Service Coordination.md). The kernel mails it one opaque
// initrd; it finds the bootstrap executables, becomes every child's parent, and
// serves the coordinator protocol on their mailboxes: REGISTER claims a name, CONNECT asks for
// one and receives an end of a freshly minted channel pair, the registrant receiving the other
// end as a CONNECTION message. Connects for absent names park until the name appears. Policy is
// open for unreserved legacy names. Configured boot services register during startup. The enforcement
// point, not the rules, is what this program establishes: every request arrives on a mailbox
// whose owner the coordinator spawned itself.

namespace {

// IPC buffer layout. Staging for sends at 0; the rest stay clear of it and each other.
constexpr size_t HANDLE_AT         = 256;   // handle value given to send
constexpr size_t PAIR_AT           = 320;   // channel_create's two minted ends
constexpr size_t SPAWN_AT          = 384;   // task_spawn's task + mailbox handles
constexpr size_t PACKET_AT         = 640;   // port packets
constexpr size_t ARRIVE_AT         = 704;   // arrived handles from recv
constexpr size_t MSG_AT            = 1024;  // recv payload landing
constexpr size_t MSG_CAP           = 2048;

constexpr uint64_t KEY_SELF        = 1;
constexpr uint64_t KEY_FILES       = 2;
constexpr uint64_t KEY_CHILD_BASE  = 0x100;
constexpr size_t MAX_BOOTSTRAP     = bootstrap::MAX_SERVICES;
constexpr size_t MAX_CHILDREN      = MAX_BOOTSTRAP + 1;  // Leave one slot for a legacy IMAGE request.
constexpr size_t MAX_REGISTRATIONS = 8;
constexpr size_t MAX_PENDING       = 8;
constexpr size_t NAME_CAP          = ABI_COORD_NAME_MAX;

struct Binding {
    char alias[NAME_CAP];
    size_t length;
    const bootstrap::Member* target;  // Owned by the parsed configuration, independent of the archive.
    int64_t status;
};
struct child_slot {
    Binding bindings[elf::Manifest::MAX_RECORDS];
    size_t binding_count;
    bool used;
    uint64_t task;
    uint64_t mailbox;
    char name[NAME_CAP];
    size_t name_len;
};
struct registration {
    bool used;
    size_t child;
    char name[NAME_CAP];
    size_t name_len;
};
struct pending_connect {
    bool used;
    size_t child;
    uint64_t txid;
    char name[NAME_CAP];
    size_t name_len;
};

child_slot g_children[MAX_CHILDREN];
registration g_names[MAX_REGISTRATIONS];
pending_connect g_pending[MAX_PENDING];
uint64_t g_port;
uint64_t g_factory;
uint64_t g_registry;
uint64_t g_grants;
uint64_t g_files_offers   = STARTUP_NONE;
size_t g_executor_slot    = MAX_CHILDREN;
size_t g_files_slot       = MAX_CHILDREN;
uint64_t g_loader_task    = UINT64_MAX;
uint64_t g_loader_mailbox = UINT64_MAX;
uint64_t g_load_txid      = 0;
// Private access to the provider instances outlives the public namespace daemon.
uint64_t g_ram_root       = UINT64_MAX;
uint64_t g_initrd_root    = UINT64_MAX;
static_assert(initrd::BOOTSTRAP_NAME_MAX == NAME_CAP);

size_t name_length(const char* name) {
    size_t n = 0;
    while (name[n]) { ++n; }
    return n;
}

bool name_equal(const char* a, size_t a_len, const char* b, size_t b_len) {
    if (a_len != b_len) { return false; }
    for (size_t i = 0; i < a_len; i++) {
        if (a[i] != b[i]) { return false; }
    }
    return true;
}

// One log line built from a prefix and a length-delimited name: "coord: spawned echo\n".
void log_name(const char* prefix, const char* name, size_t name_len) {
    size_t at = sys_stage(0, prefix);
    sys_copy_out(at, name, name_len);
    sys_ipc_base()[at + name_len] = '\n';
    sys_write(0, at + name_len + 1);
}

// Send an envelope, an optional name payload, and an optional handle on `channel`. The staged
// message starts at offset 0, so callers must be done with any staging of their own.
uint64_t send_message(uint64_t channel, uint32_t opcode, uint32_t status, uint64_t txid, const char* name,
                      size_t name_len, const uint64_t* handle) {
    abi_message_header header{opcode, status, txid};
    sys_copy_out(0, &header, sizeof(header));
    if (name_len != 0) { sys_copy_out(sizeof(header), name, name_len); }
    if (handle != nullptr) { sys_copy_out(HANDLE_AT, handle, sizeof(*handle)); }
    return sys_channel_send(channel, 0, sizeof(header) + name_len, HANDLE_AT, handle != nullptr ? 1 : 0);
}

// Mint a pair and deliver both ends: CONNECTION (with the name) to the registrant's mailbox,
// then the reply (with the request's txid) to the requester. A failure to reach the server turns
// into an error reply; a failure to reach the requester is the requester's own death, and the
// minted ends die with this function either way -- send consumes them on success, close covers
// the rest.
void serve_connect(size_t requester, uint64_t txid, const char* name, size_t name_len, size_t server) {
    uint64_t ends[2];
    if (sys_is_error(sys_channel_create(PAIR_AT))) {
        (void)send_message(g_children[requester].mailbox, ABI_COORD_OP_CONNECT, static_cast<uint32_t>(-4), txid,
                           nullptr, 0, nullptr);
        return;
    }
    sys_copy_in(ends, PAIR_AT, sizeof(ends));

    if (sys_is_error(
            send_message(g_children[server].mailbox, ABI_COORD_OP_CONNECTION, 0, 0, name, name_len, &ends[0]))) {
        (void)sys_handle_close(ends[0]);
        (void)sys_handle_close(ends[1]);
        (void)send_message(g_children[requester].mailbox, ABI_COORD_OP_CONNECT, static_cast<uint32_t>(-1), txid,
                           nullptr, 0, nullptr);
        return;
    }
    if (sys_is_error(
            send_message(g_children[requester].mailbox, ABI_COORD_OP_CONNECT, 0, txid, nullptr, 0, &ends[1]))) {
        (void)sys_handle_close(ends[1]);
    }
    log_name("coord: connected ", name, name_len);
}

// A name just appeared: serve every parked connect that was waiting for it.
void serve_pending(const char* name, size_t name_len, size_t server) {
    for (size_t i = 0; i < MAX_PENDING; i++) {
        if (!g_pending[i].used || !name_equal(g_pending[i].name, g_pending[i].name_len, name, name_len)) { continue; }
        g_pending[i].used = false;
        serve_connect(g_pending[i].child, g_pending[i].txid, name, name_len, server);
    }
}

bool register_service(size_t slot, uint64_t txid, const char* name, size_t name_len) {
    for (size_t i = 0; i < MAX_REGISTRATIONS; i++) {
        if (g_names[i].used && name_equal(g_names[i].name, g_names[i].name_len, name, name_len)) {
            log_name("coord: register refused (taken) ", name, name_len);
            (void)send_message(g_children[slot].mailbox, ABI_COORD_OP_REGISTER, static_cast<uint32_t>(-7), txid,
                               nullptr, 0, nullptr);
            return false;
        }
    }
    size_t entry = MAX_REGISTRATIONS;
    for (size_t i = 0; i < MAX_REGISTRATIONS; i++) {
        if (!g_names[i].used) {
            entry = i;
            break;
        }
    }
    if (entry == MAX_REGISTRATIONS || name_len == 0) {
        (void)send_message(g_children[slot].mailbox, ABI_COORD_OP_REGISTER, static_cast<uint32_t>(-10), txid, nullptr,
                           0, nullptr);
        return false;
    }
    if (sys_is_error(send_message(g_children[slot].mailbox, ABI_COORD_OP_REGISTER, 0, txid, nullptr, 0, nullptr))) {
        return false;
    }
    g_names[entry].used     = true;
    g_names[entry].child    = slot;
    g_names[entry].name_len = name_len;
    for (size_t i = 0; i < name_len; i++) { g_names[entry].name[i] = name[i]; }
    log_name("coord: registered ", name, name_len);
    serve_pending(name, name_len, slot);
    return true;
}

// Transfer the image and optional launch profile to the loader. Init receives
// the new task and parent endpoint for bootstrap or native startup delivery.
uint64_t load_via_service(uint64_t vmo, uint64_t size, const char* name, size_t name_size,
                          uint64_t profile = STARTUP_NONE) {
    const bool profiled = profile != STARTUP_NONE;
    abi_message_header request{profiled ? ELF_LOADER_LOAD_PROFILE : ELF_LOADER_LOAD, 0, ++g_load_txid};
    abi_image_payload payload{size};
    sys_copy_out(0, &request, sizeof(request));
    sys_copy_out(sizeof(request), &payload, sizeof(payload));
    sys_copy_out(sizeof(request) + sizeof(payload), name, name_size);
    const uint64_t attachments[] = {vmo, profile};
    sys_copy_out(HANDLE_AT, attachments, sizeof(attachments));
    uint64_t sent = sys_channel_send(g_loader_mailbox, 0, sizeof(request) + sizeof(payload) + name_size, HANDLE_AT,
                                     profiled ? 2 : 1);
    if (profiled) { (void)sys_handle_close(profile); }
    // send may refuse before taking ownership. Closing the old generation is safe either way.
    (void)sys_handle_close(vmo);
    if (sys_is_error(sent)) { return sent; }
    uint64_t signals = sys_object_wait(g_loader_mailbox, ABI_CHANNEL_SIGNAL_READABLE | ABI_CHANNEL_SIGNAL_PEER_CLOSED,
                                       fileservice::STARTUP_TIMEOUT_NS);
    if (sys_is_error(signals) || !(signals & ABI_CHANNEL_SIGNAL_READABLE)) {
        return static_cast<uint64_t>(ABI_ERR_TIMED_OUT);
    }
    uint64_t reply = sys_channel_recv(g_loader_mailbox, 0, sizeof(abi_message_header), SPAWN_AT, 2);
    if (sys_is_error(reply)) { return reply; }
    abi_message_header response;
    sys_copy_in(&response, 0, sizeof(response));
    if ((reply & 0xffffffff) != sizeof(response) || response.opcode != request.opcode ||
        response.txid != request.txid || response.status != 0 || (reply >> 32) != 2) {
        sys_close_arrived(reply, SPAWN_AT);
        return static_cast<uint64_t>(ABI_ERR_INVALID_OPERATION);
    }
    return 0;
}

struct Terminal {
    uint64_t handles[3]{};
    uint64_t control = STARTUP_NONE;
    size_t count     = 0;

    bool receive_control() {
        constexpr auto parent = ABI_BOOTSTRAP_HANDLE;
        auto ready            = sys_object_wait(parent, ABI_CHANNEL_SIGNAL_READABLE | ABI_CHANNEL_SIGNAL_PEER_CLOSED,
                                                fileservice::STARTUP_TIMEOUT_NS);
        if (sys_is_error(ready) || !(ready & ABI_CHANNEL_SIGNAL_READABLE)) { return false; }
        auto got = sys_channel_recv(parent, MSG_AT, sizeof(abi_message_header), ARRIVE_AT, 1);
        if (sys_is_error(got)) { return false; }
        if (got != ((uint64_t{1} << 32) | sizeof(abi_message_header))) {
            sys_close_arrived(got, ARRIVE_AT);
            return false;
        }
        abi_message_header header;
        sys_copy_in(&header, MSG_AT, sizeof(header));
        sys_copy_in(&control, ARRIVE_AT, sizeof(control));
        const auto info = sys_obj_info(control);
        return header.opcode == ABI_COORD_OP_TERMINAL && !header.status && !header.txid &&
               static_cast<uint32_t>(info) == ABI_TYPE_SOCKET &&
               (info >> 32) == (ABI_RIGHT_READ | ABI_RIGHT_WRITE | ABI_RIGHT_WAIT);
    }

    bool attach(startup& packet) {
        uint16_t* slots[] = {&packet.record.input, &packet.record.output, &packet.record.diagnostic};
        for (size_t i = 0; i < count; ++i) {
            if (!startup_attach(&packet, slots[i], handles[i])) { return false; }
            handles[i] = STARTUP_NONE;
        }
        if (count && !startup_endow(&packet, streams::TERMINAL_CONTROL, control)) { return false; }
        control = STARTUP_NONE;
        return true;
    }

    ~Terminal() {
        if (control != STARTUP_NONE) { (void)sys_handle_close(control); }
        for (size_t i = 0; i < count; ++i) {
            if (handles[i] != STARTUP_NONE) { (void)sys_handle_close(handles[i]); }
        }
    }
};

struct Launch {
    startup packet;
    Launch() { startup_init(&packet); }
    ~Launch() { startup_close(&packet); }
};

// Native applications close their startup channel before entering app_main.
// Return a task handle to the launcher without tracking the mailbox as a service.
uint64_t launch_application(uint64_t image, uint64_t size, const char* name, size_t length, Launch& launch,
                            uint64_t profile) {
    const auto result = load_via_service(image, size, name, length, profile);
    if (sys_is_error(result)) { return result; }
    uint64_t handles[2];
    sys_copy_in(handles, SPAWN_AT, sizeof(handles));
    const auto task      = handles[0];
    const auto mailbox   = handles[1];
    const bool delivered = !sys_handle_restrict(task, ABI_RIGHT_READ | ABI_RIGHT_WRITE | ABI_RIGHT_WAIT) &&
                           startup_send(mailbox, &launch.packet);
    (void)sys_handle_close(mailbox);
    if (!delivered) {
        (void)sys_task_kill(task);
        (void)sys_handle_close(task);
        return static_cast<uint64_t>(ABI_ERR_INVALID_OPERATION);
    }
    log_name("coord: spawned ", name, length);
    return task;
}

// Services and legacy IMAGE clients keep their coordinator mailbox.
bool spawn_image(uint64_t vmo, uint64_t image_size, const char* name, size_t name_len,
                 size_t* child_slot_out = nullptr) {
    if (name_len == 0 || name_len > NAME_CAP) {
        // Refused rather than truncated: a child spawned under a shortened identity would then
        // have its own full-name REGISTER refused, and two long module names could collide.
        sys_print("coord: INVALID IMAGE NAME; not spawned\n");
        (void)sys_handle_close(vmo);
        return false;
    }
    if (name_equal(name, name_len, "init", 4) || name_equal(name, name_len, "elf_loader", 10) ||
        g_loader_mailbox == UINT64_MAX) {
        (void)sys_handle_close(vmo);
        return false;
    }

    size_t slot = MAX_CHILDREN;
    for (size_t i = 0; i < MAX_CHILDREN; i++) {
        if (!g_children[i].used) {
            slot = i;
            break;
        }
    }
    if (slot == MAX_CHILDREN) {
        (void)sys_handle_close(vmo);
        return false;
    }
    if (sys_is_error(load_via_service(vmo, image_size, name, name_len))) {
        log_name("coord: SPAWN FAILED ", name, name_len);
        return false;
    }

    uint64_t handles[2];
    sys_copy_in(handles, SPAWN_AT, sizeof(handles));
    g_children[slot].binding_count = 0;
    g_children[slot].used          = true;
    g_children[slot].task          = handles[0];
    g_children[slot].mailbox       = handles[1];
    g_children[slot].name_len      = name_len;
    for (size_t i = 0; i < name_len; i++) { g_children[slot].name[i] = name[i]; }

    if (sys_is_error(sys_port_bind(g_port, g_children[slot].mailbox, KEY_CHILD_BASE + slot,
                                   ABI_CHANNEL_SIGNAL_READABLE | ABI_CHANNEL_SIGNAL_PEER_CLOSED))) {
        // An unbound child is unservable and its death unobservable; kill it and free the slot
        // rather than leaking both for the coordinator's lifetime.
        log_name("coord: BIND FAILED ", name, name_len);
        (void)sys_task_kill(g_children[slot].task);
        (void)sys_handle_close(g_children[slot].task);
        (void)sys_handle_close(g_children[slot].mailbox);
        g_children[slot].used = false;
        return false;
    }
    if (child_slot_out) { *child_slot_out = slot; }
    log_name("coord: spawned ", name, name_len);
    return true;
}

// The loader consumes images from VMO offset zero. Archive members need not start on a page,
// so give each one private, zero-padded backing and drop write authority before delivery.
uint64_t copy_image(const uint8_t* bytes, size_t size) {
    if (size == 0 || size > elf::MAX_IMAGE_BYTES) { return static_cast<uint64_t>(ABI_ERR_INVALID_OPERATION); }
    return sys_snapshot(bytes, size);
}

bool start_loader(uint64_t vmo, size_t size) {
    uint64_t result = elf::spawn(g_factory, vmo, size, "elf_loader", 10, SPAWN_AT);
    (void)sys_handle_close(vmo);
    if (sys_is_error(result)) {
        sys_print("coord: LOADER BOOT FAILED\n");
        return false;
    }
    uint64_t handles[2];
    sys_copy_in(handles, SPAWN_AT, sizeof(handles));
    g_loader_task    = handles[0];
    g_loader_mailbox = handles[1];
    if (sys_is_error(send_message(g_loader_mailbox, ELF_LOADER_AUTHORITY, 0, 0, nullptr, 0, &g_factory))) {
        sys_print("coord: LOADER ENDOWMENT FAILED\n");
        return false;
    }
    g_factory = UINT64_MAX;  // construction authority now belongs only to the loader
    return true;
}

// A boot failure must not leave a partially started service environment behind. Init exits
// after this, which also releases any remaining self-handles and temporary mappings.
void stop_bootstrap() {
    for (size_t i = 0; i < MAX_CHILDREN; ++i) {
        if (!g_children[i].used) { continue; }
        (void)sys_task_kill(g_children[i].task);
        (void)sys_object_wait(g_children[i].task, ABI_TASK_SIGNAL_TERMINATED, fileservice::STARTUP_TIMEOUT_NS);
        (void)sys_port_unbind(g_port, KEY_CHILD_BASE + i);
        (void)sys_handle_close(g_children[i].task);
        (void)sys_handle_close(g_children[i].mailbox);
        g_children[i].used = false;
    }
    if (g_loader_task != UINT64_MAX) {
        (void)sys_task_kill(g_loader_task);
        (void)sys_object_wait(g_loader_task, ABI_TASK_SIGNAL_TERMINATED, fileservice::STARTUP_TIMEOUT_NS);
        (void)sys_handle_close(g_loader_task);
        (void)sys_handle_close(g_loader_mailbox);
        g_loader_task = g_loader_mailbox = UINT64_MAX;
    }
}

struct Image {
    const uint8_t* data;
    size_t size;
    char name[NAME_CAP + 1];
};
struct Boot {
    bootstrap::Configuration config;
    bootstrap::Catalog catalog;
    Image installed[MAX_BOOTSTRAP + 1];
    size_t count;
    const Image* selected[MAX_BOOTSTRAP + 1];
    size_t slots[MAX_BOOTSTRAP + 1];
    uint64_t roots[2];
};
Boot boot;
constexpr const char* PROVIDERS[] = {"ramfs", "initrd_fs"};

void log_number(size_t& at, size_t n) {
    if (n >= 10) { log_number(at, n / 10); }
    sys_ipc_base()[at++] = static_cast<char>('0' + n % 10);
}

bool failure(const bootstrap::Member& member, const char* cause) {
    size_t at = sys_stage(0, "coord: phase ");
    log_number(at, member.phase);
    at += sys_stage(at, " ");
    at += sys_stage(at, member.name);
    at += sys_stage(at, ": ");
    at += sys_stage(at, cause);
    at += sys_stage(at, "\n");
    sys_write(0, at);
    return false;
}

// Validate the entire archive and the selected set before starting any service.
// The sorted order of archive members never determines the order of execution.
bool read_configuration(const void* bytes, size_t size) {
    initrd::Reader reader(bytes, size);
    initrd::Entry entry;
    const char* config = nullptr;
    size_t length      = 0;
    for (;;) {
        auto next = reader.next(entry);
        if (next == initrd::Result::END) { break; }
        if (next == initrd::Result::ERROR) {
            sys_print("coord: INVALID INITRD\n");
            return false;
        }
        if (!entry.directory && bootstrap::equal(entry.path, "etc/bootstrap.conf")) {
            config = reinterpret_cast<const char*>(entry.data);
            length = entry.size;
        }
        if (!entry.directory && bootstrap::equal(entry.path, "bootstrap")) {
            sys_print("coord: INVALID INITRD BOOTSTRAP ROOT\n");
            return false;
        }
        if (!initrd::is_bootstrap_path(entry)) { continue; }
        if (boot.count == MAX_BOOTSTRAP + 1 || !initrd::bootstrap_name(entry, boot.installed[boot.count].name) ||
            bootstrap::equal(boot.installed[boot.count].name, "init")) {
            sys_print("coord: INVALID INITRD BOOTSTRAP SET\n");
            return false;
        }
        auto& image   = boot.installed[boot.count++];
        image.data    = entry.data;
        image.size    = entry.size;
        auto& program = boot.catalog.programs[boot.catalog.count++];
        program.name  = image.name;
        if (!elf::parse_manifest(image.data, image.size, program.manifest)) {
            sys_print("coord: invalid bootstrap manifest\n");
            return false;
        }
    }
    if (!boot.config.parse(config, length)) {
        size_t at = sys_stage(0, "coord: invalid etc/bootstrap.conf line ");
        log_number(at, boot.config.error_line);
        at += sys_stage(at, "\n");
        sys_write(0, at);
        return false;
    }
    for (size_t i = 0; i < boot.config.count; ++i) {
        const auto& member = boot.config.members[i];
        for (size_t j = 0; j < boot.count; ++j) {
            if (bootstrap::equal(member.name, boot.installed[j].name)) {
                boot.selected[i] = &boot.installed[j];
                break;
            }
        }
        if (!boot.selected[i]) { return failure(member, "missing image"); }
        const auto& image = *boot.selected[i];
        if (elf::parse_image(image.data, image.size).is_err()) { return failure(member, "invalid ELF"); }
        if (bootstrap::equal(member.name, fileservice::NAME)) {
            for (const auto* provider : PROVIDERS) {
                auto* dependency = boot.config.find(provider);
                if (!dependency || !dependency->phase || dependency->phase >= member.phase) {
                    return failure(member, "file providers must be ready first");
                }
            }
        }
    }
    if (auto* error = boot.catalog.validate(boot.config)) {
        log_name("coord: ", error, name_length(error));
        return false;
    }
    return true;
}

bool send_archive(uint64_t mailbox, uint64_t vmo, uint64_t size) {
    const abi_message_header header{fileservice::ARCHIVE, 0, fileservice::ARCHIVE_TXID};
    const abi_image_payload payload{size};
    sys_copy_out(0, &header, sizeof(header));
    sys_copy_out(sizeof(header), &payload, sizeof(payload));
    sys_copy_out(HANDLE_AT, &vmo, sizeof(vmo));
    const uint64_t sent = sys_channel_send(mailbox, 0, sizeof(header) + sizeof(payload), HANDLE_AT, 1);
    if (sys_is_error(sent)) {
        (void)sys_handle_close(vmo);
        return false;
    }
    return true;
}

// Channel endpoints are move-only. Give the provider two independent server ends:
// init keeps one client capability and gives the namespace daemon the other.
bool endow_provider(size_t slot, uint64_t& retained_root, uint64_t& namespace_root) {
    const auto& child = g_children[slot];
    uint64_t client_ends[2];
    uint64_t server_ends[2];
    for (size_t i = 0; i < 2; ++i) {
        if (sys_is_error(sys_channel_create(PAIR_AT))) {
            log_name("coord: cannot create root channel for ", child.name, child.name_len);
            return false;
        }
        sys_copy_in(&server_ends[i], PAIR_AT, sizeof(uint64_t));
        sys_copy_in(&client_ends[i], PAIR_AT + sizeof(uint64_t), sizeof(uint64_t));
    }

    const abi_message_header header{fileservice::PROVIDER_ROOT, 0, slot + 1};
    sys_copy_out(0, &header, sizeof(header));
    sys_copy_out(HANDLE_AT, server_ends, sizeof(server_ends));
    if (sys_is_error(sys_channel_send(child.mailbox, 0, sizeof(header), HANDLE_AT, 2))) {
        log_name("coord: root endowment failed for ", child.name, child.name_len);
        return false;
    }
    retained_root  = client_ends[0];
    namespace_root = client_ends[1];
    return true;
}

uint64_t mailbox(size_t member) { return member == 0 ? g_loader_mailbox : g_children[boot.slots[member]].mailbox; }

uint64_t publish(const char* canonical) {
    if (sys_is_error(sys_channel_create(PAIR_AT))) { return STARTUP_NONE; }
    uint64_t pair[2];
    sys_copy_in(pair, PAIR_AT, sizeof(pair));
    if (sys_registry_publish_service(g_registry, canonical, pair[0])) {
        (void)sys_handle_close(pair[0]);
        (void)sys_handle_close(pair[1]);
        return STARTUP_NONE;
    }
    return pair[1];
}

// The namespace daemon still accepts CONNECTION on its bootstrap mailbox.
// Pass the offered endpoint through unchanged so the client talks to files directly.
void forward_file_offer(void*, uint64_t received) {
    if (g_files_slot == MAX_CHILDREN || (received >> 32) != 1) {
        sys_close_arrived(received, ARRIVE_AT);
        return;
    }
    uint64_t endpoint;
    sys_copy_in(&endpoint, ARRIVE_AT, sizeof(endpoint));
    if (sys_is_error(send_message(g_children[g_files_slot].mailbox, ABI_COORD_OP_CONNECTION, 0, 0, fileservice::NAME,
                                  sizeof(fileservice::NAME) - 1, &endpoint))) {
        (void)sys_handle_close(endpoint);
    }
}

bool configure_executor(size_t slot) {
    g_executor_slot          = slot;
    const uint64_t handles[] = {publish(executor::SERVICE), sys_registry_new_view(g_registry),
                                sys_handle_duplicate(g_grants, ABI_RIGHT_READ)};
    for (auto handle : handles) {
        if (sys_is_error(handle)) { return false; }
    }
    const char* services[] = {executor::FILES, executor::SERVICE};
    for (const auto* name : services) {
        if (sys_registry_alias(handles[1], name, g_registry, name)) { return false; }
    }
    const abi_message_header message{executor::CONFIGURE, 0, 0};
    sys_copy_out(0, &message, sizeof(message));
    sys_copy_out(HANDLE_AT, handles, sizeof(handles));
    return !sys_channel_send(g_children[slot].mailbox, 0, sizeof(message), HANDLE_AT, 3);
}

bool start_member(size_t i, uint64_t& archive, size_t size) {
    const auto& spec     = boot.config.members[i];
    const auto& image    = *boot.selected[i];
    const auto& manifest = boot.catalog.programs[boot.selected[i] - boot.installed].manifest;
    for (const auto& declaration : manifest) {
        if (declaration.field != elf::Field::SERVICE) { continue; }
        if (name_length(declaration.key) > NAME_CAP) { return failure(spec, "service alias too long"); }
        auto result = boot.catalog.lookup(manifest, declaration.key);
        if (result.status != bootstrap::Catalog::Status::READY) {
            if (declaration.flags & elf::Declaration::OPTIONAL) { continue; }
            return failure(spec, "required provider offline");
        }
        size_t at = sys_stage(0, "coord: resolved ");
        at += sys_stage(at, declaration.key);
        at += sys_stage(at, " -> ");
        at += sys_stage(at, result.program->name);
        at += sys_stage(at, "\n");
        sys_write(0, at);
    }
    auto handle = copy_image(image.data, image.size);
    if (sys_is_error(handle)) { return false; }
    if (!i) { return start_loader(handle, image.size); }
    if (!spawn_image(handle, image.size, spec.name, spec.length, &boot.slots[i])) { return false; }
    const size_t slot = boot.slots[i];
    auto& child       = g_children[slot];
    for (const auto& d : manifest) {
        if (d.field != elf::Field::SERVICE) { continue; }
        auto& binding  = child.bindings[child.binding_count++];
        binding.length = name_length(d.key);
        for (size_t j = 0; j < binding.length; ++j) { binding.alias[j] = d.key[j]; }
        auto result    = boot.catalog.lookup(manifest, d.key);
        binding.target = result.program ? boot.config.find(result.program->name) : nullptr;
        binding.status = result.status == bootstrap::Catalog::Status::MISSING ? ABI_ERR_NOT_FOUND : ABI_ERR_UNAVAILABLE;
    }
    const auto channel = mailbox(i);
    if (bootstrap::equal(spec.name, "executor")) { return configure_executor(slot); }
    if (bootstrap::equal(spec.name, "initrd_fs")) {
        uint64_t moving = archive;
        archive         = UINT64_MAX;
        return send_archive(channel, moving, size) && endow_provider(slot, g_initrd_root, boot.roots[1]);
    }
    if (bootstrap::equal(spec.name, "ramfs")) { return endow_provider(slot, g_ram_root, boot.roots[0]); }
    if (bootstrap::equal(spec.name, fileservice::NAME)) {
        const abi_message_header header{fileservice::NAMESPACE_ROOTS, 0, 1};
        sys_copy_out(0, &header, sizeof(header));
        sys_copy_out(HANDLE_AT, boot.roots, sizeof(boot.roots));
        return !sys_is_error(sys_channel_send(channel, 0, sizeof(header), HANDLE_AT, 2));
    }
    return true;
}

bool wait_ready(size_t i) {
    const auto& spec        = boot.config.members[i];
    const bool provider     = bootstrap::equal(spec.name, "ramfs") || bootstrap::equal(spec.name, "initrd_fs");
    const auto channel      = mailbox(i);
    bool needs_registration = bootstrap::equal(spec.name, fileservice::NAME) || bootstrap::equal(spec.name, "echo");
    for (const auto& d : boot.catalog.programs[boot.selected[i] - boot.installed].manifest) {
        if (d.field == elf::Field::PROVIDER && !bootstrap::equal(spec.name, "executor")) { needs_registration = true; }
    }
    bool registered = false;
    for (;;) {
        const auto signal = sys_object_wait(channel, ABI_CHANNEL_SIGNAL_READABLE | ABI_CHANNEL_SIGNAL_PEER_CLOSED,
                                            fileservice::STARTUP_TIMEOUT_NS);
        if (static_cast<int64_t>(signal) == ABI_ERR_TIMED_OUT) { return failure(spec, "readiness timeout"); }
        if (sys_is_error(signal) || (signal & ABI_CHANNEL_SIGNAL_PEER_CLOSED)) {
            return failure(spec, "exited before READY");
        }
        const auto got = sys_channel_recv(channel, MSG_AT, MSG_CAP, 0, 0);
        abi_message_header header{};
        if (sys_is_error(got) || got < sizeof(header)) { return failure(spec, "bad readiness message"); }
        sys_copy_in(&header, MSG_AT, sizeof(header));
        if (i && !registered && !provider && header.opcode == ABI_COORD_OP_REGISTER && header.txid && !header.status &&
            got == sizeof(header) + spec.length &&
            name_equal(sys_ipc_base() + MSG_AT + sizeof(header), spec.length, spec.name, spec.length)) {
            registered = register_service(boot.slots[i], header.txid, spec.name, spec.length);
            if (!registered) { return failure(spec, "registration refused"); }
            continue;
        }
        const bool ready = provider ? (header.opcode == fileservice::PROVIDER_READY && header.txid == boot.slots[i] + 1)
                                    : (header.opcode == ABI_COORD_OP_READY && !header.txid);
        if (!ready || got != sizeof(header) || header.status || (!registered && needs_registration)) {
            return failure(spec, "invalid READY");
        }
        if (bootstrap::equal(spec.name, fileservice::NAME)) {
            g_files_slot   = boot.slots[i];
            g_files_offers = publish(executor::FILES);
            if (sys_is_error(g_files_offers) ||
                sys_port_bind(g_port, g_files_offers, KEY_FILES, ABI_CHANNEL_SIGNAL_READABLE)) {
                return failure(spec, "file publication failed");
            }
        }
        log_name("coord: ready ", spec.name, spec.length);
        return true;
    }
}

bool bootstrap_archive(const void* bytes, size_t size, uint64_t& archive, bool interactive) {
    if (!read_configuration(bytes, size)) { return false; }
    size_t pos = 0;
    for (size_t phase = 1; phase <= boot.config.phases; ++phase) {
        const size_t begin = pos;
        // Start and endow every peer in the phase before waiting on any one of them.
        while (pos < boot.config.count && boot.config.members[pos].phase == phase) {
            if (!start_member(pos, archive, size)) {
                return failure(boot.config.members[pos], "start or handoff failed");
            }
            ++pos;
        }
        for (size_t i = begin; i < pos; ++i) {
            if (!wait_ready(i)) { return false; }
            boot.catalog.programs[boot.selected[i] - boot.installed].ready = true;
        }
        for (size_t i = 0; i < pos; ++i) {
            auto signals = sys_object_wait(mailbox(i), 0, 0);
            auto task    = i ? g_children[boot.slots[i]].task : g_loader_task;
            auto state   = sys_object_wait(task, 0, 0);
            if (sys_is_error(signals) || (signals & ABI_CHANNEL_SIGNAL_PEER_CLOSED) || sys_is_error(state) ||
                (state & ABI_TASK_SIGNAL_TERMINATED)) {
                return failure(boot.config.members[i], "died during startup");
            }
        }
    }
    if (!interactive) {
        for (; pos < boot.config.count; ++pos) {
            if (!start_member(pos, archive, size)) { return failure(boot.config.members[pos], "batch launch failed"); }
        }
    }
    return true;
}

// Each connection has its own request stream. The shell owns a fresh root even
// if the executor still has replies queued on its private connection.
uint64_t file_connection(const bootstrap::Member& files) {
    const auto server = mailbox(static_cast<size_t>(&files - boot.config.members));
    if (sys_is_error(sys_channel_create(PAIR_AT))) { return STARTUP_NONE; }
    uint64_t ends[2];
    sys_copy_in(ends, PAIR_AT, sizeof(ends));
    if (sys_is_error(send_message(server, ABI_COORD_OP_CONNECTION, 0, 0, files.name, files.length, &ends[0]))) {
        (void)sys_handle_close(ends[0]);
        (void)sys_handle_close(ends[1]);
        return STARTUP_NONE;
    }
    return ends[1];
}

bool start_shell(Terminal& terminal) {
    const auto* worker = boot.config.find("executor");
    const auto* files  = boot.config.find(fileservice::NAME);
    if (!worker || !worker->phase || !files || !files->phase) { return false; }
    const auto channel = mailbox(static_cast<size_t>(worker - boot.config.members));
    const auto root    = file_connection(*files);
    if (root == STARTUP_NONE) { return false; }
    constexpr char path[] = "/boot/bin/shell.elf";
    if (sys_is_error(send_message(channel, executor::PREPARE, 0, 1, path, sizeof(path) - 1, &root))) {
        (void)sys_handle_close(root);
        return false;
    }
    auto signals = sys_object_wait(channel, ABI_CHANNEL_SIGNAL_READABLE | ABI_CHANNEL_SIGNAL_PEER_CLOSED,
                                   fileservice::STARTUP_TIMEOUT_NS);
    if (sys_is_error(signals) || !(signals & ABI_CHANNEL_SIGNAL_READABLE)) { return false; }
    auto got = sys_channel_recv(channel, MSG_AT, MSG_CAP, ARRIVE_AT, ABI_CHANNEL_MAX_MESSAGE_HANDLES);
    if (sys_is_error(got)) { return false; }
    abi_message_header reply{};
    if (static_cast<uint32_t>(got) >= sizeof(reply)) { sys_copy_in(&reply, MSG_AT, sizeof(reply)); }
    if (reply.opcode == executor::PREPARE && reply.txid == 1 && got == sizeof(reply) && reply.status) {
        switch (static_cast<executor::Status>(reply.status)) {
            case executor::Status::INVALID_PATH: sys_print("coord: invalid shell path\n"); break;
            case executor::Status::MISSING: sys_print("coord: shell not found\n"); break;
            case executor::Status::DENIED: sys_print("coord: shell access denied\n"); break;
            case executor::Status::INVALID_ELF: sys_print("coord: invalid shell ELF\n"); break;
            case executor::Status::INVALID_MANIFEST: sys_print("coord: invalid shell manifest\n"); break;
            default: sys_print("coord: shell snapshot failed\n"); break;
        }
        return false;
    }
    if (reply.opcode != executor::PREPARE || reply.txid != 1 || reply.status || (got >> 32) != 1 ||
        static_cast<uint32_t>(got) != sizeof(reply) + sizeof(abi_image_payload)) {
        sys_close_arrived(got, ARRIVE_AT);
        return false;
    }
    uint64_t image;
    abi_image_payload payload;
    sys_copy_in(&image, ARRIVE_AT, sizeof(image));
    sys_copy_in(&payload, MSG_AT + sizeof(reply), sizeof(payload));
    Launch launch;
    auto& packet         = launch.packet;
    const auto directory = file_connection(*files);
    if (!startup_directory(&packet, "/", directory)) {
        if (directory != STARTUP_NONE) { (void)sys_handle_close(directory); }
        (void)sys_handle_close(image);
        return false;
    }
    // Shell command lookup and execution use separate, explicitly selected aliases.
    const auto view = sys_registry_new_view(g_registry);
    if (sys_is_error(view) || sys_registry_alias(view, "run", g_registry, executor::SERVICE) ||
        sys_registry_alias(view, "files", g_registry, executor::FILES) || sys_handle_restrict(view, ABI_RIGHT_READ) ||
        !startup_attach(&packet, &packet.record.view, view)) {
        if (!sys_is_error(view)) { (void)sys_handle_close(view); }
        (void)sys_handle_close(image);
        return false;
    }
    if (!terminal.attach(packet) || (!terminal.count && !startup_add_string(&packet, "/boot/etc/shell.rc"))) {
        (void)sys_handle_close(image);
        return false;
    }
    // Init supplies the initial run grant only to the configured shell.
    const auto profile = sys_entitlement_create(g_grants, ABI_ENTITLEMENT_INDEPENDENT);
    abi_entitlement_rule run{};
    run.name_size = sizeof(executor::RUN_GRANT) - 1;
    __builtin_memcpy(run.name, executor::RUN_GRANT, run.name_size);
    sys_copy_out(0, &run, sizeof(run));
    if (sys_is_error(profile) || sys_entitlement_declare(profile, 0, 1) ||
        sys_handle_restrict(profile, ABI_RIGHT_TRANSFER)) {
        if (!sys_is_error(profile)) { (void)sys_handle_close(profile); }
        (void)sys_handle_close(image);
        return false;
    }
    const auto task = launch_application(image, payload.size_bytes, "shell", 5, launch, profile);
    if (sys_is_error(task)) { return false; }
    // The initial shell runs independently of init's handle.
    (void)sys_handle_close(task);
    return true;
}

// The second bootstrap message is exactly one opaque INITRD VMO. Archive parsing stays here,
// in userspace; the kernel knows only its exact byte extent and read-only content authority.
bool receive_initrd(Terminal& terminal) {
    uint64_t got = elf::receive(abi::syscall::BOOTSTRAP_HANDLE, MSG_AT, MSG_CAP, ARRIVE_AT, 4);
    if (sys_is_error(got)) { return false; }
    constexpr size_t FIXED = sizeof(abi_message_header) + sizeof(abi_image_payload);
    if (((got >> 32) != 1 && (got >> 32) != 4) || (got & 0xffffffff) != FIXED) {
        sys_close_arrived(got, ARRIVE_AT);
        return false;
    }
    abi_message_header header;
    abi_image_payload payload;
    uint64_t vmo;
    sys_copy_in(&header, MSG_AT, sizeof(header));
    sys_copy_in(&payload, MSG_AT + sizeof(header), sizeof(payload));
    sys_copy_in(&vmo, ARRIVE_AT, sizeof(vmo));
    if ((got >> 32) == 4) {
        terminal.count = 3;
        sys_copy_in(terminal.handles, ARRIVE_AT + sizeof(vmo), sizeof(terminal.handles));
    }
    if (header.opcode != ABI_COORD_OP_INITRD || header.status != 0 || header.txid != 0 || payload.size_bytes == 0 ||
        payload.size_bytes > initrd::MAX_ARCHIVE_BYTES || (terminal.count && !terminal.receive_control())) {
        (void)sys_handle_close(vmo);
        return false;
    }
    const uint64_t rounded = (payload.size_bytes + ABI_VM_PAGE_SIZE - 1) & ~(ABI_VM_PAGE_SIZE - 1);
    uint64_t mapping       = sys_vmo_map(vmo, 0, 0, rounded, ABI_VM_PROT_READ);
    if (sys_is_error(mapping)) {
        (void)sys_handle_close(vmo);
        return false;
    }
    bool ready =
        bootstrap_archive(reinterpret_cast<const void*>(mapping), payload.size_bytes, vmo, terminal.count != 0);
    if (sys_is_error(sys_vmo_unmap(mapping))) { ready = false; }
    if (vmo != UINT64_MAX) { sys_handle_close(vmo); }
    if (!ready) { return false; }
    sys_print("coord: initrd ready\n");
    return true;
}

// A read-only handle does not rule out a writable alias in the sender. Take a private
// copy before the loader validates the ELF and uses its segment offsets.
bool launch_image(uint64_t image, uint64_t size) {
    if (size == 0 || size > elf::MAX_IMAGE_BYTES || (sys_obj_info(image) >> 32) != ABI_RIGHT_READ) { return false; }
    const uint64_t rounded = (size + ABI_VM_PAGE_SIZE - 1) & ~(ABI_VM_PAGE_SIZE - 1);
    const uint64_t mapping = sys_vmo_map(image, 0, 0, rounded, ABI_VM_PROT_READ);
    if (sys_is_error(mapping)) { return false; }
    const uint64_t copy = copy_image(reinterpret_cast<const uint8_t*>(mapping), size);
    if (sys_is_error(sys_vmo_unmap(mapping))) {
        if (!sys_is_error(copy)) { (void)sys_handle_close(copy); }
        return false;
    }
    // The caller cannot choose a bootstrap identity. The hyphen is outside its name grammar.
    constexpr char label[] = "user-program";
    return !sys_is_error(copy) && spawn_image(copy, size, label, sizeof(label) - 1);
}

// This request is accepted only on the private boot executor mailbox. The
// worker supplies an immutable snapshot and a transfer-only pending profile.
void construct_application(uint64_t received, abi_message_header header) {
    const auto channel     = g_children[g_executor_slot].mailbox;
    constexpr size_t fixed = sizeof(header) + sizeof(abi_image_payload);
    const size_t size      = static_cast<uint32_t>(received);
    if ((received >> 32) != 2 || size <= fixed || size > fixed + NAME_CAP || header.status || !header.txid) {
        sys_close_arrived(received, ARRIVE_AT);
        return;
    }
    abi_image_payload payload;
    uint64_t input[2];
    char name[NAME_CAP];
    sys_copy_in(&payload, MSG_AT + sizeof(header), sizeof(payload));
    sys_copy_in(input, ARRIVE_AT, sizeof(input));
    sys_copy_in(name, MSG_AT + fixed, size - fixed);
    const auto result = load_via_service(input[0], payload.size_bytes, name, size - fixed, input[1]);
    if (sys_is_error(result)) {
        (void)send_message(channel, header.opcode, static_cast<uint32_t>(executor::Status::START_FAILED), header.txid,
                           nullptr, 0, nullptr);
        return;
    }
    uint64_t handles[2];
    sys_copy_in(handles, SPAWN_AT, sizeof(handles));
    const auto keeper = sys_handle_duplicate(handles[0], ABI_RIGHT_WRITE);
    sys_copy_out(0, &header, sizeof(header));
    if (sys_is_error(keeper) || sys_handle_restrict(handles[0], ABI_RIGHT_READ | ABI_RIGHT_WRITE | ABI_RIGHT_WAIT) ||
        sys_channel_send(channel, 0, sizeof(header), SPAWN_AT, 2)) {
        (void)sys_task_kill(sys_is_error(keeper) ? handles[0] : keeper);
        (void)sys_handle_close(handles[0]);
        (void)sys_handle_close(handles[1]);
        (void)send_message(channel, header.opcode, static_cast<uint32_t>(executor::Status::START_FAILED), header.txid,
                           nullptr, 0, nullptr);
    }
    if (!sys_is_error(keeper)) { (void)sys_handle_close(keeper); }
}

void handle_child_message(size_t slot, uint64_t recv_result) {
    const size_t size = recv_result & 0xFFFFFFFF;
    abi_message_header header{};
    if (size >= sizeof(header)) { sys_copy_in(&header, MSG_AT, sizeof(header)); }
    if (slot == g_executor_slot && header.opcode == executor::CONSTRUCT) {
        construct_application(recv_result, header);
        return;
    }
    if (header.opcode == ABI_COORD_OP_LAUNCH) {
        bool started = false;
        if (header.status == 0 && header.txid != 0 && size == sizeof(header) + sizeof(abi_image_payload) &&
            (recv_result >> 32) == 1) {
            abi_image_payload payload;
            uint64_t image;
            sys_copy_in(&payload, MSG_AT + sizeof(header), sizeof(payload));
            sys_copy_in(&image, ARRIVE_AT, sizeof(image));
            started = launch_image(image, payload.size_bytes);
        }
        sys_close_arrived(recv_result, ARRIVE_AT);
        const uint32_t status = started ? 0 : static_cast<uint32_t>(ABI_ERR_INVALID_OPERATION);
        (void)send_message(g_children[slot].mailbox, header.opcode, status, header.txid, nullptr, 0, nullptr);
        return;
    }
    sys_close_arrived(recv_result, ARRIVE_AT);
    if (size < sizeof(header)) { return; }
    size_t name_len = size - sizeof(header);
    if (name_len > NAME_CAP) {
        // Over the ABI bound: refuse with a reply rather than dropping silently, so a requester
        // blocked on the txid hears back instead of hanging forever.
        if (header.opcode == ABI_COORD_OP_REGISTER || header.opcode == ABI_COORD_OP_CONNECT ||
            header.opcode == ABI_COORD_OP_QUERY) {
            (void)send_message(g_children[slot].mailbox, header.opcode, static_cast<uint32_t>(-10), header.txid,
                               nullptr, 0, nullptr);
        }
        return;
    }
    char name[NAME_CAP];
    sys_copy_in(name, MSG_AT + sizeof(header), name_len);

    if (header.opcode == ABI_COORD_OP_REGISTER) {
        // Configured boot identities publish only during their readiness handshake.
        for (size_t i = 0; i < boot.config.count; ++i) {
            const auto& member = boot.config.members[i];
            if (member.phase && name_equal(name, name_len, member.name, member.length)) {
                (void)send_message(g_children[slot].mailbox, header.opcode,
                                   static_cast<uint32_t>(ABI_ERR_ALREADY_REGISTERED), header.txid, nullptr, 0, nullptr);
                return;
            }
        }
        (void)register_service(slot, header.txid, name, name_len);
        return;
    }

    const bool query = header.opcode == ABI_COORD_OP_QUERY;
    if (query || header.opcode == ABI_COORD_OP_CONNECT) {
        const auto& child = g_children[slot];
        for (size_t j = 0; j < child.binding_count; ++j) {
            const auto& binding = child.bindings[j];
            if (!name_equal(name, name_len, binding.alias, binding.length)) { continue; }
            auto status = binding.status;
            if (binding.target && bootstrap::equal(binding.target->name, "executor")) {
                if (g_executor_slot != MAX_CHILDREN) { status = query ? 0 : ABI_ERR_INVALID_OPERATION; }
            } else if (binding.target) {
                const auto& target = *binding.target;
                for (const auto& entry : g_names) {
                    if (!entry.used || !name_equal(entry.name, entry.name_len, target.name, target.length)) {
                        continue;
                    }
                    if (!query) {
                        serve_connect(slot, header.txid, target.name, target.length, entry.child);
                        return;
                    }
                    status = 0;
                    break;
                }
            } else if (!query && !status) {
                status = ABI_ERR_INVALID_OPERATION;
            }
            (void)send_message(child.mailbox, header.opcode, static_cast<uint32_t>(status), header.txid, nullptr, 0,
                               nullptr);
            return;
        }
        if (query) {
            (void)send_message(child.mailbox, header.opcode, static_cast<uint32_t>(ABI_ERR_RIGHTS_VIOLATION),
                               header.txid, nullptr, 0, nullptr);
            return;
        }
        log_name("coord: connect ", name, name_len);
        for (size_t i = 0; i < MAX_REGISTRATIONS; i++) {
            if (g_names[i].used && name_equal(g_names[i].name, g_names[i].name_len, name, name_len)) {
                serve_connect(slot, header.txid, name, name_len, g_names[i].child);
                return;
            }
        }
        for (size_t i = 0; i < MAX_PENDING; i++) {
            if (g_pending[i].used) { continue; }
            g_pending[i].used     = true;
            g_pending[i].child    = slot;
            g_pending[i].txid     = header.txid;
            g_pending[i].name_len = name_len;
            for (size_t j = 0; j < name_len; j++) { g_pending[i].name[j] = name[j]; }
            log_name("coord: parked connect ", name, name_len);
            return;
        }
        (void)send_message(g_children[slot].mailbox, ABI_COORD_OP_CONNECT, static_cast<uint32_t>(-10), header.txid,
                           nullptr, 0, nullptr);
        return;
    }
    // Unknown opcodes are ignored: append-only evolution means an old coordinator may see new
    // requests, and dropping them beats guessing.
}

// A child's mailbox hung up: its registrations and parked connects die with it, and both handles
// close so the task object can too. Exit, crash, and kill all look identical here, by design.
void child_gone(size_t slot) {
    if (slot == g_executor_slot) { g_executor_slot = MAX_CHILDREN; }
    if (slot == g_files_slot) {
        g_files_slot = MAX_CHILDREN;
        (void)sys_port_unbind(g_port, KEY_FILES);
        (void)sys_handle_close(g_files_offers);
        g_files_offers = STARTUP_NONE;
    }
    log_name("coord: child gone ", g_children[slot].name, g_children[slot].name_len);
    for (size_t i = 0; i < MAX_REGISTRATIONS; i++) {
        if (g_names[i].used && g_names[i].child == slot) { g_names[i].used = false; }
    }
    for (size_t i = 0; i < MAX_PENDING; i++) {
        if (g_pending[i].used && g_pending[i].child == slot) { g_pending[i].used = false; }
    }
    (void)sys_port_unbind(g_port, KEY_CHILD_BASE + slot);
    (void)sys_handle_close(g_children[slot].task);
    (void)sys_handle_close(g_children[slot].mailbox);
    g_children[slot].used = false;
}

}  // namespace

extern "C" int main() {
    // Bootstrap: the self-handles. Nothing here needs them, but draining the first message is
    // what moves the mailbox to protocol traffic.
    uint64_t got = sys_channel_recv(abi::syscall::BOOTSTRAP_HANDLE, 0, 64, ARRIVE_AT, 4);
    if (sys_is_error(got) || (got >> 32) != 4) {
        sys_print("coord: BOOTSTRAP BROKEN\n");
        return 1;
    }

    sys_copy_in(&g_factory, ARRIVE_AT + 3 * sizeof(uint64_t), sizeof(g_factory));
    // Only init can create the registry, before handing the factory to the loader.
    g_grants   = sys_grant_admin_create(g_factory);
    g_registry = sys_registry_create(g_factory);
    if (sys_is_error(g_registry) || sys_is_error(g_grants)) {
        sys_print("coord: registry creation failed\n");
        return 1;
    }
    g_port = sys_port_create();
    if (sys_is_error(g_port) ||
        sys_is_error(sys_port_bind(g_port, abi::syscall::BOOTSTRAP_HANDLE, KEY_SELF,
                                   ABI_CHANNEL_SIGNAL_READABLE | ABI_CHANNEL_SIGNAL_PEER_CLOSED))) {
        sys_print("coord: PORT SETUP BROKEN\n");
        return 1;
    }
    {
        Terminal terminal;
        if (!receive_initrd(terminal)) {
            sys_print("coord: INITRD BOOT FAILED\n");
            stop_bootstrap();
            return 1;
        }
        // A missing or invalid application must not take down the service environment.
        if (g_initrd_root != UINT64_MAX && boot.config.find(fileservice::NAME) && !start_shell(terminal)) {
            sys_print("coord: shell unavailable\n");
        }
    }
    sys_print("coord: serving\n");

    for (;;) {
        if (sys_is_error(sys_port_wait(g_port, PACKET_AT, 0))) {
            sys_print("coord: WAIT BROKEN\n");
            return 1;
        }
        uint64_t key;
        sys_copy_in(&key, PACKET_AT, sizeof(key));

        if (key == KEY_SELF) {
            // Explicit executable delivery after boot. The initrd was consumed once before
            // entering this loop; a second archive cannot repeat bootstrap.
            (void)sys_channel_drain(
                abi::syscall::BOOTSTRAP_HANDLE, MSG_AT, MSG_CAP, ARRIVE_AT, 4,
                [](void*, uint64_t result) {
                    size_t size = result & 0xFFFFFFFF;
                    abi_message_header header{};
                    if ((result >> 32) == 1 && size >= sizeof(abi_message_header) + sizeof(abi_image_payload)) {
                        sys_copy_in(&header, MSG_AT, sizeof(header));
                    }
                    if (header.opcode != ABI_COORD_OP_IMAGE) {
                        // Malformed mail: whatever handles rode it must not squat in our table.
                        sys_close_arrived(result, ARRIVE_AT);
                        return;
                    }
                    uint64_t vmo;
                    sys_copy_in(&vmo, ARRIVE_AT, sizeof(vmo));
                    size_t fixed = sizeof(abi_message_header) + sizeof(abi_image_payload);
                    abi_image_payload payload;
                    sys_copy_in(&payload, MSG_AT + sizeof(abi_message_header), sizeof(payload));
                    size_t name_size = size - fixed;
                    if (name_size == 0 || name_size > NAME_CAP) {
                        (void)sys_handle_close(vmo);
                        return;
                    }
                    char name[NAME_CAP];
                    sys_copy_in(name, MSG_AT + fixed, name_size);
                    (void)spawn_image(vmo, payload.size_bytes, name, name_size);
                },
                nullptr);
        } else if (key == KEY_FILES && g_files_offers != STARTUP_NONE) {
            (void)sys_channel_drain(g_files_offers, MSG_AT, MSG_CAP, ARRIVE_AT, 1, forward_file_offer, nullptr);
        } else if (key >= KEY_CHILD_BASE && key < KEY_CHILD_BASE + MAX_CHILDREN) {
            size_t slot = static_cast<size_t>(key - KEY_CHILD_BASE);
            if (!g_children[slot].used) { continue; }
            bool gone =
                sys_channel_drain(
                    g_children[slot].mailbox, MSG_AT, MSG_CAP, ARRIVE_AT, 4,
                    [](void* ctx, uint64_t result) { handle_child_message(*static_cast<size_t*>(ctx), result); },
                    &slot) != 0;
            if (gone) { child_gone(slot); }
        }
    }
}
