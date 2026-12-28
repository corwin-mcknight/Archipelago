#include <kernel/interrupt.h>
#include <kernel/log.h>
#include <kernel/platform.h>

constinit kernel::hal::interrupt_manager g_interrupt_manager;

namespace kernel::hal {

void interrupt_manager::register_interrupt(unsigned int id, Handler handler) {
    if (id >= IM_MAX_HANDLERS || !handler) { return; }
    handlers[id] = handler;
    kernel::platform::interrupt_set_source_enabled(id, true);
    g_log.trace("Registered interrupt 0x{0:x} with handler 0x{1:p}", id, (uint64_t)handler);
}

void interrupt_manager::clear_handler(unsigned int id) {
    if (id >= IM_MAX_HANDLERS) { return; }
    kernel::platform::interrupt_set_source_enabled(id, false);
    handlers[id] = nullptr;
}

void interrupt_manager::dispatch_interrupt(unsigned int id, register_frame_t* registers) {
    if (id >= IM_MAX_HANDLERS) { return; }
    auto handler = handlers[id];
    if (!handler) {
        g_log.warn("Interrupt 0x{0:x} had no handlers listening for it.", id);
    } else if (!handler(registers)) {
        g_log.error("Interrupt 0x{0:x} was not handled successfully", id);
    }
}

}  // namespace kernel::hal
