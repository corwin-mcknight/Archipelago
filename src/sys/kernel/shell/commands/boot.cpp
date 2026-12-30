#include <kernel/shell/shell.h>

#if CONFIG_KERNEL_SHELL

#include <kernel/boot.h>
#include <kernel/console.h>
#include <kernel/log.h>
#include <kernel/sched/scheduler.h>
#include <kernel/sched/user_task.h>

#include <ktl/string_view>

namespace {

// Read one bounded chunk from each stream per pass, including any buffered
// bytes left when the writer exits. Never hold the console lock over a socket operation.
bool drain(ktl::ref<kernel::obj::Socket>& stream) {
    if (!stream) { return false; }
    char bytes[128];
    auto result = stream->read(bytes, sizeof(bytes));
    if (result.is_err()) {
        if (result.unwrap_err() == ktl::errc::peer_closed) { stream.reset(); }
        return false;
    }
    auto line = kernel::g_console.lock_line();
    kernel::g_console.write(ktl::string_view(bytes, result.unwrap()));
    return true;
}

void relay(kernel::sched::ConsoleStreams& streams) {
    using kernel::obj::Socket;
    // This runs on the kernel shell thread itself, so there is only one
    // UART reader. Hold one byte if stdin fills during a foreground program,
    // so a Ctrl-C at the head of the UART can still use the control socket.
    int pending = -1;
    while (streams.output || streams.error) {
        streams.refresh_foreground();
        const bool diagnostic = drain(streams.error);
        const bool output     = drain(streams.output);
        if (!streams.output && !streams.error) { break; }
        for (size_t i = 0; i < 64; ++i) {
            const auto state = streams.input->signals();
            if (state & Socket::SIGNAL_PEER_CLOSED) { break; }
            if (!(state & Socket::SIGNAL_WRITABLE) && (pending >= 0 || !streams.foreground)) { break; }
            if (pending < 0) { pending = kernel::g_console.try_read_char(); }
            if (pending < 0) { break; }
            if (!streams.route_input(static_cast<char>(pending))) {
                // A saturated interrupt queue must never spill a Ctrl-C into the next command.
                if (pending == 3 && streams.foreground) { pending = -1; }
                break;
            }
            pending = -1;
        }
        if (!diagnostic && !output) { kernel::sched::sleep_ticks(1); }
    }
}

void shell_handler(int argc, const ktl::string_view[], kernel::shell::ShellOutput& output) {
    if (argc != 1 || output.protocol_mode()) {
        output.print("usage: shell (at a fresh interactive kernel prompt)\n");
        return;
    }
    kernel::sched::ConsoleStreams streams;
    const bool previous = g_log.set_console_quiet(true);
    const bool started  = kernel::boot::continue_boot(&streams);
    if (started && streams.input) { relay(streams); }
    g_log.set_console_quiet(previous);
    if (!started) {
        output.print("shell: boot already continued. Restart the guest to open a new session.\n");
    } else if (!streams.input) {
        output.print("shell: boot failed. See log show.\n");
    } else {
        output.print("shell: session ended. Returning to the kernel.\n");
    }
}

void boot_handler(int argc, const ktl::string_view argv[], kernel::shell::ShellOutput& output) {
    if (argc < 2) {
        output.print("usage: boot continue|shell\n");
        return;
    }

    // Both subcommands resume the boot sequence; they differ in what happens to the shell.
    // `continue` hands the machine to userspace and exits the shell; `shell` keeps the prompt
    // live alongside the booted system.
    if (argv[1] == "continue" || argv[1] == "shell") {
        if (kernel::boot::continue_boot()) {
            output.print("boot: continuing\n");
        } else {
            output.print("boot: already continued\n");
        }
        if (argv[1] == "continue") { kernel::shell::request_exit(); }
    } else {
        output.print("unknown subcommand: {0}\n", argv[1]);
    }
}

}  // namespace

KSHELL_COMMAND(userspace, "shell", "Start the userspace shell (once per boot)", shell_handler);
KSHELL_COMMAND(boot, "boot", "Boot flow control", boot_handler);

#endif  // CONFIG_KERNEL_SHELL
