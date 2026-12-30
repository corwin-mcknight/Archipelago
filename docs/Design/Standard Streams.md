# Standard Streams

> [!info] Design
> The interactive shell has socket-backed streams today. [Foreground execution](#foreground-execution) describes the accepted application contract. A separate userspace console service remains optional.

Programs receive ordinary input, output and error streams as [socket ends](IPC%20Primitives.md#sockets). The startup contract identifies each handle's role. The program can use the same interface whether the other end belongs to a terminal, a file-copy utility or another application.

## Streams Are Sockets
A program writes its output and reads its input. A pipeline can use a single socket pair with one endpoint endowed to the producer and the other to the consumer. `SYS_HANDLE_RESTRICT` narrows each end in place. The output end lacks read authority and the input end lacks write authority.

## The Stdio Endowment
The kernel command **`shell`** creates three stream pairs and one control pair. The three stream ends fill the remaining slots after the archive VMO in init’s INITRD message. A header-only **TERMINAL** message follows with the control end. Both messages are prepared before the handoff. The kernel shell thread relays terminal input and drains both output sockets until both writers close. It remains the sole terminal reader. During the session the log retains ordinary messages in history and displays warnings and errors.

Init moves the three stream ends into the shell’s [native startup record](Application%20Execution.md#native-startup-contract) alongside its directory, RegistryView and a named `terminal.interrupt` endowment. The six handles span two frames. The runtime receives both before entering the shell. Each shell socket carries Duplicate and Wait plus Read for input or Write for output and diagnostics. The control socket carries Read, Write and Wait and stays with the shell. Batch startup omits all four sockets and supplies the script path as a string argument. Bootstrap servers retain their own mailbox protocols.

The [C runtime](../../src/lib/crt/streams.c) binds `stream_input`, `stream_output` and `stream_diagnostic` from the validated startup record before calling `app_main`. `stream_read_char()` returns an unsigned byte or −1 at end of input. `stream_write(handle, data, length)` waits for space, retries a short write or a lost readiness race, and returns zero on failure. Peer closure never redirects output to a different stream. Only an intentionally absent output uses the bootstrap debug writer. The C++ `streams::print` and `streams::error` helpers use those same handles. The shell keeps command feedback on the same stream as echo and prompts to preserve ordering. Startup failures use the error stream.

## Foreground execution

The shell supplies **shared socket ends** to a foreground task, retaining its own ends. It suspends input reads until the task terminates. The child receives directional stream rights and uses the same terminal without an extra shell relay. A separate console server is unnecessary for this path. On failure the shell must keep its streams usable.

A [socket end](../../src/sys/kernel/includes/kernel/obj/socket.h) starts with Read, Write, Wait and Duplicate. All copies refer to the same byte queues. Bytes read from one copy are consumed for all copies. The peer observes closure only after the final reference disappears and can still drain buffered bytes. Ports and in-flight messages can also hold references.

The [stream helper](../../src/lib/crt/include/streams.h) stages a narrower copy of each shell handle for the startup record, omitting Duplicate and preserving only Wait and the requested direction. Partial failure discards the staged copies. Missing input stays absent. A foreground program can still transfer its copy to another task.

The shell and terminal relay exchange **launch numbers** over the control socket. Each message is a native-endian 64-bit word. While the shell edits a line the number is zero, and Ctrl-C reaches the editor as a normal byte. Before sending a launch request the shell announces a new nonzero number. On Ctrl-C the relay returns that number over the control socket. All other bytes go to ordinary input. The relay can route a Ctrl-C at the head of UART input even when the input socket is full. An earlier ordinary byte must still be preserved until the receiver makes room.

For each launch the shell creates a port that waits on both the control socket and the child task. Only a matching number requests termination. The shell waits for teardown before taking input again, including when a normal exit wins the race. Closing the port discards its bindings. The shell restores editing mode after success or failure and ignores stale numbers on subsequent launches. A detached session waits directly on the task.

## The Planned Console Server

A future userspace console can multiplex streams through a port, manage display policy and own the terminal input source. Existing programs continue to receive socket ends through their [startup record](Application%20Execution.md#native-startup-contract).

### The device trajectory
The console server owns policy from day one but not yet the device.
Until the kernel can hand a device to userspace, the server drains its collected bytes through the kernel's debug write, which already serializes with the kernel log on the shared UART.
The debug write thereby becomes the console server's private backend on the way to deletion, and no client knows: clients hold socket ends, and swapping the server's sink changes nothing above it.

True device ownership needs two kernel bricks that are their own milestones: mapping a device VMO into a user address space, and interrupt delivery to userspace via an [[Interrupt Model|interrupt object]].
When they land, the console server maps the UART and the kernel log becomes the second writer to a device it no longer owns -- the panic path keeps a raw fallback, because the kernel cannot depend on userspace to report userspace's death.
Input is the same picture mirrored: an interrupt-driven driver feeds bytes into socket ends that the console server routes to whichever program holds the readable input stream.

## The Kernel Log Is Not a Stream
The kernel log stays a separate, structured, kernel-internal facility.
It shares the UART with the terminal relay today, and that sharing -- not any object -- is the coupling; the log never flows through a socket and the console server never carries kernel diagnostics.

## Relationship to Other Subsystems
- [[IPC Primitives#Sockets]] -- the primitive; streams are sockets plus convention
- [[Service Coordination]] -- init transfers the shell streams at startup
- [[Task Model#Bootstrap]] -- the stdio message rides the bootstrap channel every task is born holding
- [[Syscall Interface#Input and Output]] -- why there are no read/write syscalls behind stdio
- [[Interrupt Model]] -- the brick the input half and true device ownership wait on
