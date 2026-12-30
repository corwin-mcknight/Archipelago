#pragma once

#include <kernel/mm/physmap.h>
#include <kernel/sched/task_construction.h>
#include <kernel/sched/user_task.h>
#include <kernel/syscall.h>

namespace kernel::testing {

// Test-only native instruction fixture. Kernel lifecycle tests construct mappings directly;
// executable-format parsing is exercised in userspace and in the host parser tests.
class UserProgram {
   public:
    static constexpr uintptr_t BASE      = 0x400000;
    static constexpr uintptr_t STACK_TOP = 0x801000;

    const uint8_t* data() const { return m_bytes; }
    size_t size() const { return m_size; }
    uintptr_t next_entry() const { return BASE + m_size; }

    void syscall(uint32_t number, uint32_t arg = 0) {
#if defined(ARCH_X86_64)
        byte(0xb8);
        word(number);
        byte(0xbf);
        word(arg);
        byte(0x0f);
        byte(0x05);
#elif defined(ARCH_RISCV64)
        word((number << 20) | 0x893);
        word((arg << 20) | 0x513);
        word(0x73);
#endif
    }

    // Small immediate arguments for IPC fixtures (signed 12-bit immediates on RISC-V).
    void syscall(uint32_t number, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4) {
#if defined(ARCH_X86_64)
        byte(0xbe);
        word(a1);  // esi
        byte(0xba);
        word(a2);  // edx
        byte(0x41);
        byte(0xba);
        word(a3);  // r10d
        byte(0x41);
        byte(0xb8);
        word(a4);  // r8d
#elif defined(ARCH_RISCV64)
        word((a1 << 20) | 0x593);
        word((a2 << 20) | 0x613);
        word((a3 << 20) | 0x693);
        word((a4 << 20) | 0x713);
#endif
        syscall(number, a0);
    }

    void save_ipc_base() {
#if defined(ARCH_X86_64)
        byte(0x48);
        byte(0x89);
        byte(0xfb);  // mov rbx, rdi
#elif defined(ARCH_RISCV64)
        word(0x50413);  // mv s0, a0
#endif
    }

    void store_result_at_ipc_base() {
#if defined(ARCH_X86_64)
        byte(0x48);
        byte(0x89);
        byte(0x03);  // mov [rbx], rax
#elif defined(ARCH_RISCV64)
        word(0x00a43023);  // sd a0, 0(s0)
#endif
    }

    // Read the first word of abi_sender_context at offset 96, passed in the sixth
    // syscall argument. This exercises the architecture entry path from user mode.
    void exit_with_bootstrap_sender() {
        save_ipc_base();
#if defined(ARCH_X86_64)
        byte(0x41);
        byte(0xb9);
        word(96);  // r9d = context offset
#elif defined(ARCH_RISCV64)
        word(0x06000793);  // li a5, 96
#endif
        syscall(ABI_SYS_CHANNEL_RECV_CONTEXT, ABI_BOOTSTRAP_HANDLE, 0, 0, 32, 4);
#if defined(ARCH_X86_64)
        byte(0x8b);
        byte(0x7b);
        byte(96);  // mov edi, [rbx + 96]
        byte(0xb8);
        word(ABI_SYS_EXIT);
        byte(0x0f);
        byte(0x05);
#elif defined(ARCH_RISCV64)
        word(0x06043503);  // ld a0, 96(s0)
        word((ABI_SYS_EXIT << 20) | 0x893);
        word(0x73);
#endif
    }

    void block_on_port() {
        syscall(ABI_SYS_PORT_CREATE);
#if defined(ARCH_X86_64)
        byte(0x48);
        byte(0x89);
        byte(0xc7);  // mov rdi, rax
        byte(0x31);
        byte(0xf6);
        byte(0x31);
        byte(0xd2);  // zero offset and timeout
        byte(0xb8);
        word(ABI_SYS_PORT_WAIT);
        byte(0x0f);
        byte(0x05);
#elif defined(ARCH_RISCV64)
        word(0x593);
        word(0x613);
        word((ABI_SYS_PORT_WAIT << 20) | 0x893);
        word(0x73);
#endif
    }

    void fault() {
#if defined(ARCH_X86_64)
        byte(0x31);
        byte(0xc0);
        byte(0xc6);
        byte(0x00);
        byte(0x00);  // store through null
#elif defined(ARCH_RISCV64)
        word(0x00000293);
        word(0x00028023);
#endif
    }

    ktl::result<ktl::ref<sched::Task>> start(const char* name, ktl::ref<obj::Channel>* parent = nullptr,
                                             ktl::ref<sched::TaskFactory> factory = {}) {
        sched::TaskConstruction pending;
        size_t length = 0;
        while (name[length]) { ++length; }
        auto initialized = pending.init(name, length);
        if (initialized.is_err()) { return ktl::err(initialized.unwrap_err()); }
        auto memory = mm::create_anonymous_vmo(1);
        if (!memory) { return ktl::err(ktl::errc::oom); }
        auto committed = memory->commit(0, 1);
        if (committed.is_err()) { return ktl::err(committed.unwrap_err()); }
        auto frame = memory->resident_frame(0);
        if (!frame) { return ktl::err(ktl::errc::oom); }
        mm::copy_to_frame(*frame, 0, m_bytes, m_size);
        auto code = pending.map(*memory, 0, BASE, 4096, mm::vm_prot::READ | mm::vm_prot::EXECUTE);
        if (code.is_err()) { return ktl::err(code.unwrap_err()); }
        mm::zero_frame(*frame);
        auto stack = pending.map(*memory, 0, STACK_TOP - 4096, 4096, mm::vm_prot::READ | mm::vm_prot::WRITE);
        if (stack.is_err()) { return ktl::err(stack.unwrap_err()); }
        return sched::start_prepared_user_task(name, pending.release(), BASE, STACK_TOP, parent, ktl::move(factory));
    }

   private:
    void byte(uint8_t value) {
        if (m_size == sizeof(m_bytes)) { panic("native test program exceeds its code buffer"); }
        m_bytes[m_size++] = value;
    }
    void word(uint32_t value) {
        for (unsigned i = 0; i < 4; ++i) { byte(static_cast<uint8_t>(value >> (8 * i))); }
    }
    uint8_t m_bytes[256] = {};
    size_t m_size        = 0;
};

}  // namespace kernel::testing
