#include <abi/message.h>
#include <abi/syscall.h>
#include <sys.h>

// Only selected by the phase barrier tests. Each variant runs on its own boot.
int main(void) {
    uint64_t got = sys_channel_recv(ABI_BOOTSTRAP_HANDLE, 0, 0, 0, 4);
    if (sys_is_error(got)) { return 1; }
    sys_close_arrived(got, 0);
#if defined(EARLY_EXIT)
    return 7;
#elif defined(REGISTER_ONLY)
    const abi_message_header reg = {ABI_COORD_OP_REGISTER, 0, 1};
    sys_copy_out(0, &reg, sizeof(reg));
    size_t length = sys_stage(sizeof(reg), "silent");
    if (sys_channel_send(ABI_BOOTSTRAP_HANDLE, 0, sizeof(reg) + length, 0, 0)) { return 1; }
#else
    sys_sleep(20);
    const abi_message_header ready = {ABI_COORD_OP_READY, 0, 0};
    sys_copy_out(0, &ready, sizeof(ready));
    if (sys_channel_send(ABI_BOOTSTRAP_HANDLE, 0, sizeof(ready), 0, 0)) { return 1; }
#endif
    (void)sys_object_wait(ABI_BOOTSTRAP_HANDLE, ABI_CHANNEL_SIGNAL_PEER_CLOSED, 0);
    return 0;
}
