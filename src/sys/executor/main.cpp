#include <abi/syscall.h>
#include <elf/executable.h>
#include <elf/protocol.h>
#include <fileservice/protocol.h>

namespace {
using executor::Status;
constexpr size_t HEADER  = sizeof(abi_message_header);
constexpr size_t HANDLES = fileservice::MESSAGE_BYTES;
constexpr auto PARENT    = ABI_BOOTSTRAP_HANDLE;

struct Handle {
    uint64_t value = UINT64_MAX;
    ~Handle() {
        if (value != UINT64_MAX) { (void)sys_handle_close(value); }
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

Status prepare(uint64_t root, const char* path, size_t length, Handle& image, abi_image_payload& payload) {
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
    if (sys_is_error(sys_vmo_unmap(mapping))) { return Status::IO; }
    return status;
}
}  // namespace

extern "C" int main() {
    auto got = sys_channel_recv(PARENT, 0, 0, HANDLES, 4);
    if (sys_is_error(got)) { return 1; }
    sys_close_arrived(got, HANDLES);
    const abi_message_header ready{ABI_COORD_OP_READY, 0, 0};
    sys_copy_out(0, &ready, HEADER);
    if (sys_channel_send(PARENT, 0, HEADER, 0, 0)) { return 1; }
    for (;;) {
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
}
