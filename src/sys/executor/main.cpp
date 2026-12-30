#include <abi/entitlement.h>
#include <abi/syscall.h>
#include <elf/executable.h>
#include <elf/protocol.h>
#include <elf/run.h>
#include <fileservice/protocol.h>

namespace {
using executor::Status;
constexpr size_t HEADER  = sizeof(abi_message_header);
constexpr size_t HANDLES = fileservice::MESSAGE_BYTES;
constexpr auto PARENT    = ABI_BOOTSTRAP_HANDLE;
static_assert(HANDLES == executor::CARGO);
static_assert(executor::MAX_HANDLES <= ABI_CHANNEL_MAX_MESSAGE_HANDLES);

struct Handle {
    uint64_t value = UINT64_MAX;
    ~Handle() {
        if (!sys_is_error(value)) { (void)sys_handle_close(value); }
    }
};

// Each endpoint sees exactly one request. A timeout retires the endpoint.
Status request(uint64_t channel, uint32_t opcode, size_t payload, Handle& result) {
    const abi_message_header message{opcode, 0, 1};
    sys_copy_out(0, &message, HEADER);
    if (sys_is_error(sys_channel_send(channel, 0, HEADER + payload, 0, 0))) { return Status::IO; }
    auto signals = sys_object_wait(channel, ABI_CHANNEL_SIGNAL_READABLE | ABI_CHANNEL_SIGNAL_PEER_CLOSED,
                                   fileservice::STARTUP_TIMEOUT_NS);
    if (sys_is_error(signals) || !(signals & ABI_CHANNEL_SIGNAL_READABLE)) { return Status::IO; }
    auto got = sys_channel_recv(channel, 0, HANDLES, HANDLES, ABI_CHANNEL_MAX_MESSAGE_HANDLES);
    if (sys_is_error(got)) { return Status::IO; }
    abi_message_header reply{};
    const auto size = static_cast<uint32_t>(got);
    if (size >= HEADER) { sys_copy_in(&reply, 0, HEADER); }
    const size_t expected = HEADER + (opcode == fileservice::SNAPSHOT ? sizeof(abi_image_payload) : 0);
    if (reply.opcode != opcode || reply.txid != message.txid ||
        (reply.status ? (size != HEADER || (got >> 32)) : (size != expected || (got >> 32) != 1))) {
        sys_close_arrived(got, HANDLES);
        return Status::IO;
    }
    switch (reply.status) {
        case 0: sys_copy_in(&result.value, HANDLES, sizeof(result.value)); return Status::OK;
        case fileservice::NOT_FOUND: return Status::MISSING;
        case fileservice::INVALID_PATH: return Status::INVALID_PATH;
        case fileservice::ACCESS_DENIED: return Status::DENIED;
        default: return Status::IO;
    }
}

// The executor receives only ordinary grant administration. The boot-only
// shell profile is created by init before this service handles RUN requests.
uint64_t offers, services, grants;
uint64_t next_transaction;

bool equal(const char* a, const char* b) {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

bool may_launch(uint64_t sender) {
    for (size_t i = 0; i < ABI_ENTITLEMENT_MAX_BRANCHES; ++i) {
        if (sys_entitlement_get(sender, i, 0) != 1) { return false; }
        abi_entitlement_info branch;
        sys_copy_in(&branch, 0, offsetof(abi_entitlement_info, scopes));
        if (branch.scope_count || branch.name_size != sizeof(executor::RUN_GRANT) - 1) { continue; }
        size_t j = 0;
        while (j < branch.name_size && branch.name[j] == executor::RUN_GRANT[j]) { ++j; }
        if (j == branch.name_size) { return true; }
    }
    return false;
}

struct Launch {
    startup packet{};
    Handle profile;
    ~Launch() { startup_close(&packet); }
};

Status resolve(Launch& launch, const elf::Manifest& manifest) {
    Handle view{sys_registry_new_view(services)};
    if (sys_is_error(view.value)) { return Status::IO; }
    for (const auto& d : manifest) {
        const bool optional = d.flags & elf::Declaration::OPTIONAL;
        if (d.field == elf::Field::SERVICE) {
            // Public file discovery awaits file-service scope enforcement.
            if (equal(d.value, executor::FILES)) {
                if (!optional) { return Status::DENIED; }
                continue;
            }
            auto status = sys_registry_alias(view.value, d.key, services, d.value);
            if (status == static_cast<uint64_t>(ABI_ERR_NOT_FOUND)) {
                if (!optional) { return Status::MISSING_SERVICE; }
            } else if (status) {
                return Status::IO;
            }
        } else if (d.field == elf::Field::ENTITLEMENT && !optional) {
            if (d.flags || !equal(d.key, executor::RUN_GRANT)) { return Status::DENIED; }
            abi_entitlement_rule rule{};
            rule.name_size = sizeof(executor::RUN_GRANT) - 1;
            __builtin_memcpy(rule.name, executor::RUN_GRANT, rule.name_size);
            sys_copy_out(0, &rule, sizeof(rule));
            if (sys_entitlement_declare(launch.profile.value, 0, 1)) { return Status::DENIED; }
        }
    }
    if (sys_handle_restrict(view.value, ABI_RIGHT_READ) ||
        !startup_attach(&launch.packet, &launch.packet.record.view, view.value)) {
        return Status::IO;
    }
    view.value = STARTUP_NONE;
    return Status::OK;
}

Status prepare(uint64_t root, const char* path, size_t length, Handle& image, abi_image_payload& payload,
               Launch* launch = nullptr) {
    if (!executor::absolute(path, length)) { return Status::INVALID_PATH; }
    constexpr uint32_t masks[] = {fileservice::READ_BYTES, 0};
    sys_copy_out(HEADER, masks, sizeof(masks));
    sys_copy_out(HEADER + sizeof(masks), path + 1, length - 1);
    Handle file;
    auto status = request(root, fileservice::OPEN_RIGHTS, sizeof(masks) + length - 1, file);
    if (status != Status::OK) { return status; }
    status = request(file.value, fileservice::SNAPSHOT, 0, image);
    if (status != Status::OK) { return status; }
    sys_copy_in(&payload, HEADER, sizeof(payload));
    auto size = payload.size_bytes;
    if (!size || size > elf::MAX_IMAGE_BYTES) { return Status::INVALID_ELF; }
    if ((sys_obj_info(image.value) >> 32) != ABI_RIGHT_READ) { return Status::IO; }
    constexpr uint64_t mask = ABI_VM_PAGE_SIZE - 1;
    auto mapping            = sys_vmo_map(image.value, 0, 0, (size + mask) & ~mask, ABI_VM_PROT_READ);
    if (sys_is_error(mapping)) { return Status::IO; }
    elf::Manifest manifest;
    status = executor::inspect(reinterpret_cast<const void*>(mapping), size, manifest);
    if (status == Status::OK && launch) { status = resolve(*launch, manifest); }
    if (sys_is_error(sys_vmo_unmap(mapping))) { return Status::IO; }
    return status;
}
bool readable(uint64_t channel) {
    auto ready = sys_object_wait(channel, ABI_CHANNEL_SIGNAL_READABLE | ABI_CHANNEL_SIGNAL_PEER_CLOSED,
                                 fileservice::STARTUP_TIMEOUT_NS);
    return !sys_is_error(ready) && (ready & ABI_CHANNEL_SIGNAL_READABLE);
}

// Only the private coordinator channel can reach the loader. Each request
// transfers the checked snapshot and a set that can only be bound, never edited.
Status construct(Launch& launch, Handle& image, const abi_image_payload& payload, const char* path, size_t length,
                 Handle& task) {
    if (sys_handle_restrict(launch.profile.value, ABI_RIGHT_TRANSFER)) { return Status::IO; }
    const abi_message_header request{executor::CONSTRUCT, 0, ++next_transaction};
    const uint64_t handles[] = {image.value, launch.profile.value};
    size_t start             = length;
    while (start && path[start - 1] != '/') { --start; }
    constexpr char prefix[] = "app:";
    const auto count        = length - start < ABI_COORD_NAME_MAX - 4 ? length - start : ABI_COORD_NAME_MAX - 4;
    sys_copy_out(0, &request, HEADER);
    sys_copy_out(HEADER, &payload, sizeof(payload));
    sys_copy_out(HEADER + sizeof(payload), prefix, sizeof(prefix) - 1);
    sys_copy_out(HEADER + sizeof(payload) + sizeof(prefix) - 1, path + start, count);
    sys_copy_out(HANDLES, handles, sizeof(handles));
    if (sys_channel_send(PARENT, 0, HEADER + sizeof(payload) + sizeof(prefix) - 1 + count, HANDLES, 2)) {
        return Status::IO;
    }
    image.value = launch.profile.value = STARTUP_NONE;
    if (!readable(PARENT)) { return Status::IO; }
    auto got = sys_channel_recv(PARENT, 0, HEADER, HANDLES, 2);
    if (sys_is_error(got)) { return Status::IO; }
    abi_message_header reply{};
    if (static_cast<uint32_t>(got) == HEADER) { sys_copy_in(&reply, 0, HEADER); }
    if (reply.txid != request.txid || reply.opcode != request.opcode || reply.status || (got >> 32) != 2) {
        sys_close_arrived(got, HANDLES);
        return Status::START_FAILED;
    }
    Handle mailbox;
    sys_copy_in(&task.value, HANDLES, sizeof(task.value));
    sys_copy_in(&mailbox.value, HANDLES + sizeof(task.value), sizeof(mailbox.value));
    if (!startup_send(mailbox.value, &launch.packet)) {
        (void)sys_task_kill(task.value);
        return Status::START_FAILED;
    }
    return Status::OK;
}

Status execute(uint64_t got, uint64_t sender, const abi_message_header& header, Handle& task) {
    const size_t size = static_cast<uint32_t>(got);
    Launch launch;
    auto& r = launch.packet.record;
    if (size >= HEADER + offsetof(startup_record, text)) { sys_copy_in(&r, HEADER, offsetof(startup_record, text)); }
    if (header.opcode != executor::RUN || header.status || !header.txid || r.size < offsetof(startup_record, text) ||
        r.size > sizeof(r) || size <= HEADER + r.size || size - HEADER - r.size > executor::MAX_PATH) {
        r.handle_count = 0;
        sys_close_arrived(got, HANDLES);
        return Status::INVALID_INPUT;
    }
    sys_copy_in(&r, HEADER, r.size);
    if (!executor::valid_inputs(r, r.size, got >> 32)) {
        r.handle_count = 0;
        sys_close_arrived(got, HANDLES);
        return Status::INVALID_INPUT;
    }
    sys_copy_in(launch.packet.handles, HANDLES, sizeof(uint64_t) * r.handle_count);
    const size_t length = size - HEADER - r.size;
    char path[executor::MAX_PATH];
    sys_copy_in(path, HEADER + r.size, length);
    if (!startup_types(&launch.packet)) { return Status::INVALID_INPUT; }
    if (!may_launch(sender)) { return Status::DENIED; }
    launch.profile.value = sys_entitlement_create(grants, sender);
    if (sys_is_error(launch.profile.value)) { return Status::DENIED; }
    // Until scoped opens are available, preserve directory identity without
    // giving an application the shell's ability to issue namespace requests.
    if (sys_handle_remove_rights(startup_handle(&launch.packet, r.directory), ABI_RIGHT_WRITE | ABI_RIGHT_TRANSFER)) {
        return Status::INVALID_INPUT;
    }
    Handle root{sys_registry_acquire(services, executor::FILES)}, image;
    if (sys_is_error(root.value)) { return Status::MISSING_SERVICE; }
    abi_image_payload payload{};
    auto status = prepare(root.value, path, length, image, payload, &launch);
    if (status != Status::OK) { return status; }
    return construct(launch, image, payload, path, length, task);
}

void run(uint64_t client) {
    auto got =
        sys_channel_recv_context(client, 0, executor::MAX_REQUEST, HANDLES, executor::MAX_HANDLES, executor::CONTEXT);
    if (sys_is_error(got)) { return; }
    abi_sender_context context;
    sys_copy_in(&context, executor::CONTEXT, sizeof(context));
    Handle sender{context.entitlements}, task;
    abi_message_header header{};
    if (static_cast<uint32_t>(got) >= HEADER) { sys_copy_in(&header, 0, HEADER); }
    const auto status = execute(got, sender.value, header, task);
    header.status     = static_cast<uint32_t>(status);
    sys_copy_out(0, &header, HEADER);
    const bool ok = status == Status::OK;
    if (ok) { sys_copy_out(HANDLES, &task.value, sizeof(task.value)); }
    // A completed application launch is independent of the caller's lifetime.
    if (!sys_channel_send(client, 0, HEADER, HANDLES, ok ? 1 : 0) && ok) { task.value = STARTUP_NONE; }
}

// Queue an offered channel without blocking unrelated clients while its caller
// prepares a request. Unbinding a slot also removes any queued hangup for it.
struct Clients {
    static constexpr uint64_t BASE = 3;
    static constexpr size_t LIMIT  = 16;
    uint64_t port;
    uint64_t channels[LIMIT];

    explicit Clients(uint64_t port_handle) : port(port_handle) {
        for (auto& channel : channels) { channel = STARTUP_NONE; }
    }

    static void accept(void* state, uint64_t offer) {
        auto& clients = *static_cast<Clients*>(state);
        if ((offer >> 32) != 1) {
            sys_close_arrived(offer, HANDLES);
            return;
        }
        Handle client;
        sys_copy_in(&client.value, HANDLES, sizeof(client.value));
        for (size_t i = 0; i < LIMIT; ++i) {
            if (clients.channels[i] != STARTUP_NONE) { continue; }
            if (!sys_port_bind(clients.port, client.value, BASE + i,
                               ABI_CHANNEL_SIGNAL_READABLE | ABI_CHANNEL_SIGNAL_PEER_CLOSED)) {
                clients.channels[i] = client.value;
                client.value        = STARTUP_NONE;
            }
            return;
        }
    }

    void serve(uint64_t key) {
        if (key < BASE || key - BASE >= LIMIT) { return; }
        auto& channel = channels[key - BASE];
        Handle client{channel};
        channel = STARTUP_NONE;
        (void)sys_port_unbind(port, key);
        run(client.value);
    }
};

}  // namespace

extern "C" int main() {
    auto got = sys_channel_recv(PARENT, 0, 0, HANDLES, 4);
    if (sys_is_error(got)) { return 1; }
    sys_close_arrived(got, HANDLES);
    got = elf::receive(PARENT, 0, HEADER, HANDLES, 3);
    if (got != ((uint64_t{3} << 32) | HEADER)) { return 1; }
    abi_message_header config;
    sys_copy_in(&config, 0, HEADER);
    if (config.opcode != executor::CONFIGURE || config.status || config.txid) { return 1; }
    sys_copy_in(&offers, HANDLES, sizeof(offers));
    sys_copy_in(&services, HANDLES + 8, sizeof(services));
    sys_copy_in(&grants, HANDLES + 16, sizeof(grants));
    const auto port = sys_port_create();
    if (sys_is_error(port) || sys_port_bind(port, PARENT, 1, ABI_CHANNEL_SIGNAL_PEER_CLOSED) ||
        sys_port_bind(port, offers, 2, ABI_CHANNEL_SIGNAL_READABLE | ABI_CHANNEL_SIGNAL_PEER_CLOSED)) {
        return 1;
    }
    const abi_message_header ready{ABI_COORD_OP_READY, 0, 0};
    sys_copy_out(0, &ready, HEADER);
    if (sys_channel_send(PARENT, 0, HEADER, 0, 0)) { return 1; }
    // Init prepares the initial shell before it enters its service loop.
    {
        char path[fileservice::MAX_PATH_BYTES + 1];
        got = elf::receive(PARENT, 0, HEADER + sizeof(path), HANDLES, 1);
        if (sys_is_error(got)) { return 1; }
        abi_message_header header{};
        auto size = static_cast<uint32_t>(got);
        if (size >= HEADER) { sys_copy_in(&header, 0, HEADER); }
        if (header.opcode != executor::PREPARE || header.status || !header.txid || (got >> 32) != 1) {
            sys_close_arrived(got, HANDLES);
            return 1;
        }
        Handle root, image;
        sys_copy_in(&root.value, HANDLES, sizeof(root.value));
        sys_copy_in(path, HEADER, size - HEADER);
        abi_image_payload payload{};
        auto status   = prepare(root.value, path, size - HEADER, image, payload);
        header.status = static_cast<uint32_t>(status);
        sys_copy_out(0, &header, HEADER);
        const bool ok = status == Status::OK;
        if (ok) {
            sys_copy_out(HEADER, &payload, sizeof(payload));
            sys_copy_out(HANDLES, &image.value, sizeof(image.value));
        }
        if (sys_channel_send(PARENT, 0, HEADER + (ok ? sizeof(payload) : 0), HANDLES, ok ? 1 : 0)) { return 1; }
        if (ok) { image.value = UINT64_MAX; }
    }
    Clients clients(port);
    for (;;) {
        if (sys_port_wait(port, 0, 0)) { return 1; }
        uint64_t key;
        sys_copy_in(&key, 0, sizeof(key));
        if (key == 1) { return 0; }
        if (key == 2) {
            if (sys_channel_drain(offers, 0, HEADER + ABI_REGISTRY_NAME_MAX, HANDLES, 1, Clients::accept, &clients)) {
                return 0;
            }
        } else {
            clients.serve(key);
        }
    }
}
