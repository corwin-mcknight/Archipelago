#include <kernel/arch.h>
#include <kernel/console.h>
#include <kernel/drivers/uart.h>

extern kernel::driver::uart uart;

namespace kernel {

Console g_console;

Console::LineGuard::LineGuard(Console& console)
    : m_console(console), m_flags(kernel::arch::save_and_disable_interrupts()) {
    size_t self = kernel::arch::current_core_index();
    if (__atomic_load_n(&m_console.m_line_owner, __ATOMIC_RELAXED) == self) {
        ++m_console.m_line_depth;
        return;
    }
    size_t expected = Console::NO_OWNER;
    while (!__atomic_compare_exchange_n(&m_console.m_line_owner, &expected, self, false, __ATOMIC_ACQUIRE,
                                        __ATOMIC_RELAXED)) {
        expected = Console::NO_OWNER;
    }
    m_console.m_line_depth = 1;
}

Console::LineGuard::~LineGuard() {
    if (--m_console.m_line_depth == 0) {
        __atomic_store_n(&m_console.m_line_owner, Console::NO_OWNER, __ATOMIC_RELEASE);
    }
    kernel::arch::restore_interrupts(m_flags);
}

int Console::try_read_char() { return uart.try_read_byte(); }

void Console::write(char c) { uart.write_byte(c); }

void Console::write(ktl::string_view text) { uart.write_string(text); }

}  // namespace kernel
