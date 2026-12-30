#pragma once

#include <abi/message.h>
#include <elf/executable.h>
#include <startup.h>

namespace executor {
// RUN uses one fresh service connection. The envelope is followed by record.size
// bytes of startup_record and then the absolute executable path without a NUL.
// The executor supplies the view. Only directory and stream handles cross here.
constexpr uint32_t RUN       = 0x45584502;
constexpr uint32_t CONFIGURE = 0x45584503;  // init -> executor: publication, service view, ordinary grant admin
constexpr uint32_t CONSTRUCT = 0x45584504;  // executor -> init: snapshot and profile
constexpr size_t MAX_PATH    = 256;
constexpr size_t MAX_REQUEST = sizeof(abi_message_header) + sizeof(startup_record) + MAX_PATH;
constexpr size_t CARGO       = 2048;
constexpr size_t MAX_HANDLES = 4;
constexpr size_t CONTEXT     = CARGO + MAX_HANDLES * sizeof(uint64_t);
static_assert(MAX_REQUEST <= CARGO);

inline bool valid_inputs(const startup_record& r, size_t size, size_t handles) {
    if (!startup_valid(&r, size) || !r.directory || r.view || r.endowment_count || handles != r.handle_count ||
        handles > MAX_HANDLES) {
        return false;
    }
    for (size_t i = 0; i < r.argument_count; ++i) {
        if (r.arguments[i].tag != STARTUP_STR) { return false; }
    }
    return true;
}
}  // namespace executor
