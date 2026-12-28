#include <kernel/obj/socket.h>

#include "internal.h"

namespace kernel::syscalls {

uint64_t sys_socket_create(sched::Thread& self, uint64_t offset) { return create_pair<obj::Socket>(self, offset); }

static uint64_t transfer(sched::Thread& self, uint64_t handle, uint64_t offset, uint64_t length, bool write) {
    using namespace kernel::obj;
    auto checked = self.ipc().range(offset, length);
    if (checked.is_err()) { return errc_of(checked.unwrap_err()); }
    auto found = self.owner()->handles().get<Socket>(unpack_handle(handle), write ? RIGHT_WRITE : RIGHT_READ);
    if (found.is_err()) { return errc_of(found.unwrap_err()); }
    auto socket   = found.unwrap();
    auto bytes    = checked.unwrap();

    // After partial delivery, return the byte count even if a later page fails.
    uint64_t done = 0;
    for (auto chunk = bytes.next(); !chunk.empty(); chunk = bytes.next()) {
        auto result = write ? socket->write(chunk.data(), chunk.size()) : socket->read(chunk.data(), chunk.size());
        if (result.is_err()) { return done != 0 ? done : errc_of(result.unwrap_err()); }
        size_t count = result.unwrap();
        done += count;
        if (count < chunk.size()) { break; }
    }
    return done;
}

uint64_t sys_socket_write(sched::Thread& self, uint64_t handle, uint64_t offset, uint64_t length) {
    return transfer(self, handle, offset, length, /*write=*/true);
}

uint64_t sys_socket_read(sched::Thread& self, uint64_t handle, uint64_t offset, uint64_t capacity) {
    return transfer(self, handle, offset, capacity, /*write=*/false);
}

}  // namespace kernel::syscalls
