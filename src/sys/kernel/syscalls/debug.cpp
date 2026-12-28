#include <kernel/log.h>

#include "internal.h"

namespace kernel::syscalls {

// Use the logger to serialize output with kernel logs and test protocol lines.
uint64_t sys_write(sched::Thread& self, uint64_t offset, uint64_t length) {
    const auto& buffer = self.ipc();
    auto checked       = buffer.range(offset, length);
    if (checked.is_err()) { return errc_of(checked.unwrap_err()); }
    auto bytes       = checked.unwrap();

    auto& line       = self.debug_line();
    uint64_t written = 0;
    for (auto chunk = bytes.next(); !chunk.empty(); chunk = bytes.next()) {
        for (uint8_t byte : chunk) {
            if (byte != '\n') { (void)line.push_back(static_cast<char>(byte)); }
            if (byte == '\n' || line.size() == line.capacity()) {
                g_log.info("user: {0}", ktl::string_view(line.begin(), line.size()));
                line.clear();
            }
        }
        written += chunk.size();
    }
    return written;
}

}  // namespace kernel::syscalls
