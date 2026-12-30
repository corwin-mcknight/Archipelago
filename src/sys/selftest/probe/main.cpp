#include "../file_client.h"

namespace {
alignas(16) char stack[ABI_VM_PAGE_SIZE];
bool started;

// This worker never enters the kernel again. Only timer preemption can stop it.
[[noreturn]] void worker() {
    __atomic_store_n(&started, true, __ATOMIC_RELEASE);
    for (;;) { __asm__ volatile(""); }
}
}  // namespace

// Installed outside bootstrap/. Only the file-service launch test runs this image.
extern "C" int main() {
    using namespace file_test;
    const auto got = sys_channel_recv(ABI_BOOTSTRAP_HANDLE, 0, HEADER, HANDLES_AT, 3);
    if (got != (uint64_t{3} << 32)) { return 1; }
    uint64_t handles[3];
    sys_copy_in(handles, HANDLES_AT, sizeof(handles));
    Endpoint reader;
    if (!connect(reader, PROBE_READY) || sys_handle_restrict(handles[0], ABI_RIGHT_READ)) { return 1; }
    sys_copy_out(HANDLES_AT, handles, sizeof(uint64_t));
    if (sys_channel_send(reader.handle, 0, 0, HANDLES_AT, 1) ||
        sys_is_error(sys_object_wait(reader.handle, ABI_CHANNEL_SIGNAL_READABLE, WAIT_NS)) ||
        sys_channel_recv(reader.handle, 0, sizeof(int), 0, 0) != sizeof(int)) {
        return 1;
    }
    const int status  = field<int>(0);
    const auto thread = sys_thread_start(handles[2], reinterpret_cast<uintptr_t>(worker),
                                         reinterpret_cast<uintptr_t>(stack + sizeof(stack)));
    if (sys_is_error(thread)) { return 1; }
    while (!__atomic_load_n(&started, __ATOMIC_ACQUIRE)) { sys_yield(); }
    return status;
}
