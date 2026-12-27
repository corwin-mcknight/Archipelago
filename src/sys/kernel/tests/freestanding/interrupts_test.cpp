#include <kernel/interrupt.h>
#include <kernel/registers.h>
#include <kernel/testing/testing.h>

KTEST(interrupt_manager_function_handler_dispatch_and_clear, "interrupts") {
    // CPU-local IDs never enable a real board interrupt on the test manager.
    constexpr unsigned id = 1;
    static kernel::hal::interrupt_manager manager;
    static register_frame_t* seen;
    register_frame_t frame{};
    seen = nullptr;
    manager.register_interrupt(id, [](register_frame_t* regs) {
        seen = regs;
        return true;
    });
    manager.dispatch_interrupt(id, &frame);
    KTEST_EXPECT_TRUE(seen == &frame);

    manager.clear_handler(id);
    manager.dispatch_interrupt(id, nullptr);
    KTEST_EXPECT_TRUE(seen == &frame);

    manager.register_interrupt(id, [](register_frame_t*) {
        seen = nullptr;
        return true;
    });
    manager.dispatch_interrupt(id, &frame);
    KTEST_EXPECT_TRUE(seen == nullptr);
    manager.clear_handler(id);
}
