#pragma once

#include <abi/syscall.h>
#include <sys.h>

// Copy into private, zero-filled backing at offset zero. Even an empty file
// needs a valid VMO. The caller transmits the logical length separately.
inline uint64_t sys_snapshot(const uint8_t* bytes, size_t size) {
    constexpr uint64_t mask = ABI_VM_PAGE_SIZE - 1;
    if (size > UINT64_MAX - mask) { return static_cast<uint64_t>(ABI_ERR_INVALID_OPERATION); }
    const uint64_t rounded = size ? (size + mask) & ~mask : ABI_VM_PAGE_SIZE;
    const auto vmo         = sys_vmo_create(rounded);
    if (sys_is_error(vmo)) { return vmo; }
    if (size) {
        const auto mapping = sys_vmo_map(vmo, 0, 0, rounded, ABI_VM_PROT_READ | ABI_VM_PROT_WRITE);
        if (sys_is_error(mapping)) {
            (void)sys_handle_close(vmo);
            return mapping;
        }
        auto* destination = reinterpret_cast<uint8_t*>(mapping);
        for (size_t i = 0; i < size; ++i) { destination[i] = bytes[i]; }
        const auto status = sys_vmo_unmap(mapping);
        if (sys_is_error(status)) {
            (void)sys_handle_close(vmo);
            return status;
        }
    }
    const auto status = sys_handle_restrict(vmo, ABI_RIGHT_READ);
    if (sys_is_error(status)) {
        (void)sys_handle_close(vmo);
        return status;
    }
    return vmo;
}
