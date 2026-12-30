#include <abi/syscall.h>
#include <startup.h>
#include <streams.h>
#include <sys.h>

namespace {
struct Pair {
    uint64_t send = STARTUP_NONE, receive = STARTUP_NONE;

    bool open(bool socket = false) {
        if (sys_is_error(socket ? sys_socket_create(0) : sys_channel_create(0))) { return false; }
        sys_copy_in(&send, 0, sizeof(send));
        sys_copy_in(&receive, sizeof(send), sizeof(receive));
        return true;
    }
    uint64_t take() {
        uint64_t result = send;
        send            = STARTUP_NONE;
        return result;
    }
    ~Pair() {
        if (send != STARTUP_NONE) { sys_handle_close(send); }
        if (receive != STARTUP_NONE) { sys_handle_close(receive); }
    }
};

enum class Mode { Complete, Missing, Reordered, ExcessRights };

bool deliver(Mode mode) {
    Pair carrier, directory, argument, endowment, output, error;
    if (!carrier.open() || !directory.open() || !argument.open() || !endowment.open() || !output.open(true) ||
        !error.open(true)) {
        return false;
    }
    if (sys_handle_restrict(output.send, ABI_RIGHT_WRITE | ABI_RIGHT_WAIT) ||
        (mode != Mode::ExcessRights && sys_handle_restrict(error.send, ABI_RIGHT_WRITE | ABI_RIGHT_WAIT))) {
        return false;
    }
    startup tx, rx;
    startup_init(&tx);
    if (!startup_directory(&tx, "/boot", directory.take()) || !startup_add_string(&tx, "alpha") ||
        !startup_add_argument(&tx, argument.take()) || !startup_endow(&tx, "camera", endowment.take()) ||
        !startup_attach(&tx, &tx.record.output, output.take()) ||
        !startup_attach(&tx, &tx.record.diagnostic, error.take())) {
        startup_close(&tx);
        return false;
    }
    if (mode == Mode::Missing || mode == Mode::Reordered) {
        sys_copy_out(0, &tx.record, tx.record.size);
        sys_copy_out(1792, tx.handles, 4 * sizeof(uint64_t));
        if (sys_channel_send(carrier.send, 0, tx.record.size, 1792, 4)) {
            startup_close(&tx);
            return false;
        }
        for (unsigned i = 0; i < 4; ++i) { tx.handles[i] = STARTUP_NONE; }
        if (mode == Mode::Reordered) {
            const startup_frame frame{STARTUP_MAGIC, STARTUP_VERSION, 1};
            sys_copy_out(0, &frame, sizeof(frame));
            sys_copy_out(1792, tx.handles + 4, sizeof(uint64_t));
            if (sys_channel_send(carrier.send, 0, sizeof(frame), 1792, 1)) {
                startup_close(&tx);
                return false;
            }
            tx.handles[4] = STARTUP_NONE;
        }
        startup_close(&tx);
    } else if (!startup_send(carrier.send, &tx)) {
        return false;
    }
    sys_handle_close(carrier.take());
    bool got = startup_receive(carrier.receive, &rx);
    bool ok  = got == (mode == Mode::Complete);
    if (got) {
        const auto& r    = rx.record;
        const auto arg   = startup_handle(&rx, r.arguments[1].slot);
        const auto named = startup_named(&rx, "camera");
        const auto text  = startup_argument(&rx, 0);
        ok = ok && !r.input && r.handle_count == 5 && text && *text == 'a' && !startup_argument(&rx, 1) &&
             sys_channel_send(arg, 0, 0, 0, 0) == 0 && sys_channel_recv(argument.receive, 0, 0, 0, 0) == 0 &&
             sys_channel_send(named, 0, 0, 0, 0) == 0 && sys_channel_recv(endowment.receive, 0, 0, 0, 0) == 0;
        startup_close(&rx);
    }
    // Failed reception must also drop every handle that reached the receiver.
    return ok && (sys_object_wait(directory.receive, 0, 0) & ABI_CHANNEL_SIGNAL_PEER_CLOSED) &&
           (sys_object_wait(argument.receive, 0, 0) & ABI_CHANNEL_SIGNAL_PEER_CLOSED) &&
           (sys_object_wait(endowment.receive, 0, 0) & ABI_CHANNEL_SIGNAL_PEER_CLOSED) &&
           (sys_object_wait(output.receive, 0, 0) & ABI_SOCKET_SIGNAL_PEER_CLOSED) &&
           (sys_object_wait(error.receive, 0, 0) & ABI_SOCKET_SIGNAL_PEER_CLOSED);
}
bool share_and_resume() {
    Pair output, error, carrier, input;
    if (!output.open(true) || !error.open(true) || !input.open(true) || !carrier.open()) { return false; }
    startup tx, rx;
    startup_init(&tx);
    // Failing the final copy must roll back the previous two.
    if (streams::share(tx, input.send, output.send, carrier.send) || tx.record.handle_count) { return false; }
    const auto writer = ABI_RIGHT_WRITE | ABI_RIGHT_WAIT | ABI_RIGHT_DUPLICATE;
    if (sys_handle_restrict(output.send, writer) || sys_handle_restrict(error.send, writer) ||
        sys_handle_restrict(input.send, ABI_RIGHT_READ | ABI_RIGHT_WAIT | ABI_RIGHT_DUPLICATE) ||
        !streams::share(tx, input.send, output.send, error.send) || !startup_send(carrier.send, &tx) ||
        !startup_receive(carrier.receive, &rx)) {
        return false;
    }
    const auto child    = startup_handle(&rx, rx.record.output);
    const auto child_in = startup_handle(&rx, rx.record.input);
    bool ok = sys_is_error(sys_handle_duplicate(child, ABI_RIGHT_WRITE)) &&
              sys_is_error(sys_socket_read(child, 0, 1)) && sys_is_error(sys_socket_write(child_in, 0, 1)) &&
              sys_stage(0, "c") == 1 && sys_socket_write(child, 0, 1) == 1 &&
              sys_socket_write(input.receive, 0, 1) == 1 && sys_socket_read(child_in, 0, 1) == 1;
    startup_close(&rx);
    // A failed send consumes just the duplicates, including when there is no input.
    sys_handle_close(carrier.take());
    ok = ok && streams::share(tx, streams::NONE, output.send, error.send) && !startup_send(carrier.receive, &tx) &&
         sys_stage(0, "p") == 1 && sys_socket_write(output.send, 0, 1) == 1 &&
         sys_socket_read(output.receive, 0, 2) == 2 && sys_ipc_base()[0] == 'c' && sys_ipc_base()[1] == 'p';
    sys_handle_close(output.take());
    sys_handle_close(input.take());
    sys_handle_close(error.take());
    return ok && (sys_object_wait(output.receive, 0, 0) & ABI_SOCKET_SIGNAL_PEER_CLOSED) &&
           (sys_object_wait(input.receive, 0, 0) & ABI_SOCKET_SIGNAL_PEER_CLOSED) &&
           (sys_object_wait(error.receive, 0, 0) & ABI_SOCKET_SIGNAL_PEER_CLOSED);
}
// The consumer waits for a full ring, so the producer has to split one write and
// block before the consumer makes space. Only the producer uses the CRT's IPC window.
uint64_t drain_end, write_end;
uint32_t drained;
extern "C" [[noreturn]] void stream_consumer(uintptr_t ipc, size_t size) {
    for (unsigned i = 0; i < 2000 && (sys_object_wait(write_end, 0, 0) & ABI_SOCKET_SIGNAL_WRITABLE); ++i) {
        sys_sleep(1);
    }
    auto n     = sys_socket_read(drain_end, 0, size);
    auto* data = reinterpret_cast<const char*>(ipc);
    if (n == 4096 && data[4093] == 'a' && data[4094] == 'b' && data[4095] == 'c') {
        __atomic_store_n(&drained, 1u, __ATOMIC_RELEASE);
    }
    sys_thread_exit();
}
#if defined(__x86_64__)
__attribute__((naked, noreturn)) void drain_entry() { __asm__ volatile("call stream_consumer\n\tud2"); }
#else
#define drain_entry stream_consumer
#endif

bool program_streams(uint64_t factory) {
    Pair output, error;
    if (!output.open(true) || !error.open(true)) { return false; }
    startup app;
    startup_init(&app);
    if (!streams::share(app, streams::NONE, output.send, error.send)) { return false; }
    stream_use(&app);
    drain_end = output.receive;
    write_end = output.send;
    bool ok   = streams::read_char() == -1 && streams::error("err") && sys_socket_read(error.receive, 0, 3) == 3 &&
                sys_ipc_base()[0] == 'e' &&
                static_cast<int64_t>(sys_socket_read(output.receive, 0, 1)) == ABI_ERR_WOULD_BLOCK;
    constexpr uint64_t size = 4 * ABI_VM_PAGE_SIZE;
    auto backing            = sys_vmo_create(size);
    if (sys_is_error(backing)) { return false; }
    auto stack = sys_vmo_map(backing, 0, 0, size, ABI_VM_PROT_READ | ABI_VM_PROT_WRITE);
    sys_handle_close(backing);
    if (sys_is_error(stack)) { return false; }
    ok          = ok && sys_socket_write(output.send, 0, 4093) == 4093;
    auto worker = sys_thread_start(factory, reinterpret_cast<uintptr_t>(drain_entry), stack + size);
    if (sys_is_error(worker)) {
        sys_vmo_unmap(stack);
        return false;
    }
    ok = ok && streams::print("abcdef") && sys_ipc_base()[0] == 'e';
    if (sys_is_error(sys_object_wait(worker, ABI_THREAD_SIGNAL_TERMINATED, 0))) { return false; }
    sys_handle_close(worker);
    sys_vmo_unmap(stack);
    ok = ok && __atomic_load_n(&drained, __ATOMIC_ACQUIRE) == 1 && sys_socket_read(output.receive, 0, 3) == 3 &&
         sys_ipc_base()[0] == 'd' && sys_ipc_base()[1] == 'e' && sys_ipc_base()[2] == 'f';
    sys_handle_close(error.receive);
    error.receive = STARTUP_NONE;
    ok = ok && !streams::error("closed") && streams::print("ok") && sys_socket_read(output.receive, 0, 2) == 2;
    startup_close(&app);
    stream_use(&app);
    return ok;
}
}  // namespace

bool startup_selftest(uint64_t factory) {
    return program_streams(factory) && share_and_resume() && deliver(Mode::Complete) && deliver(Mode::Missing) &&
           deliver(Mode::Reordered) && deliver(Mode::ExcessRights);
}
