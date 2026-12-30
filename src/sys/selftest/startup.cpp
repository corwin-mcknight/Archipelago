#include <abi/syscall.h>
#include <startup.h>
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
}  // namespace

bool startup_selftest() {
    return deliver(Mode::Complete) && deliver(Mode::Missing) && deliver(Mode::Reordered) && deliver(Mode::ExcessRights);
}
