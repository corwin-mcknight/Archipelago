#include <abi/syscall.h>
#include <startup.h>
#include <streams.h>
#include <sys.h>

// This archive member supplies main only when the program implements app_main instead.
// The kernel's self handles are a separate message, before the executor's startup record.
int main(void) {
    static startup args;
    const uint64_t channel = ABI_BOOTSTRAP_HANDLE;
    const uint64_t got     = sys_channel_recv(channel, 0, 0, 0, ABI_CHANNEL_MAX_MESSAGE_HANDLES);
    if (sys_is_error(got)) { return 1; }
    sys_close_arrived(got, 0);
    if (got != ((uint64_t)3 << 32) || !startup_receive(channel, &args)) { return 1; }
    sys_handle_close(channel);
    if (!args.record.directory || !args.record.view) {
        startup_close(&args);
        return 1;
    }
    stream_use(&args);
    return app_main(&args);
}
