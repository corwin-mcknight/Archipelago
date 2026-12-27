#include <kernel/arch.h>
#include <kernel/interrupt.h>
#include <kernel/log.h>
#include <kernel/platform.h>
#include <kernel/riscv/sbi.h>
#include <kernel/time.h>

namespace kernel::platform {
namespace {
constexpr uint64_t TICK_HZ                = 1000;
constexpr unsigned SUPERVISOR_TIMER_CAUSE = 5;
constexpr uint64_t SIE_STIE               = 1 << 5;
uint64_t g_ticks_per_interval             = 0;

bool tick_handler(register_frame_t*) {
    // Re-arm first: tick() may preempt into another thread for a full timeslice.
    riscv::sbi::set_timer(arch::timestamp() + g_ticks_per_interval);
    time::tick();
    return true;
}
}  // namespace

void timer_init() {
    g_ticks_per_interval = timestamp_hz() / TICK_HZ;
    time::init(1'000'000'000 / TICK_HZ);
    g_interrupt_manager.register_interrupt(SUPERVISOR_TIMER_CAUSE, tick_handler);
    timer_start_local();
}

// The supervisor timer is per hart: every hart that schedules arms its own.
void timer_start_local() {
    if (riscv::sbi::set_timer(arch::timestamp() + g_ticks_per_interval).error != 0) {
        g_log.error("timer: SBI TIME extension unavailable; this hart will not tick");
        return;
    }
    asm volatile("csrs sie, %0" ::"r"(SIE_STIE));
}

}  // namespace kernel::platform
