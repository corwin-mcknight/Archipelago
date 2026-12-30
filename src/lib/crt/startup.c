#include <abi/syscall.h>
#include <startup.h>
#include <sys.h>

#define HANDLES_AT 1792
#define ATTACHMENT_TIMEOUT_NS 2000000000ull

_Static_assert(sizeof(startup_record) <= HANDLES_AT && HANDLES_AT + ABI_CHANNEL_MAX_MESSAGE_HANDLES * 8 <= 2048,
               "startup staging window");
_Static_assert(STARTUP_HANDLES < 31, "record validation uses a 32-bit slot bitmap");

static size_t batch(size_t remaining) {
    return remaining < ABI_CHANNEL_MAX_MESSAGE_HANDLES ? remaining : ABI_CHANNEL_MAX_MESSAGE_HANDLES;
}

void startup_close(startup* s) {
    for (size_t i = 0; i < s->record.handle_count && i < STARTUP_HANDLES; ++i) {
        if (s->handles[i] != STARTUP_NONE) { sys_handle_close(s->handles[i]); }
    }
    startup_init(s);
}

int startup_send(uint64_t channel, startup* s) {
    int ok      = startup_valid(&s->record, s->record.size);
    size_t sent = 0;
    while (ok) {
        // With all 29 slots in use the last frame can share a full queue with the
        // kernel self message. Bound this wait even if the receiving task never reads.
        const uint64_t ready = sys_object_wait(channel, ABI_CHANNEL_SIGNAL_WRITABLE | ABI_CHANNEL_SIGNAL_PEER_CLOSED,
                                               ATTACHMENT_TIMEOUT_NS);
        if (sys_is_error(ready) || !(ready & ABI_CHANNEL_SIGNAL_WRITABLE)) {
            ok = 0;
            break;
        }
        const startup_frame frame = {STARTUP_MAGIC, STARTUP_VERSION, (uint16_t)(sent + 1)};
        size_t size               = sent ? sizeof(frame) : s->record.size;
        if (sent) {
            sys_copy_out(0, &frame, size);
        } else {
            sys_copy_out(0, &s->record, size);
        }
        const size_t count = batch(s->record.handle_count - sent);
        sys_copy_out(HANDLES_AT, s->handles + sent, count * sizeof(uint64_t));
        ok = !sys_is_error(sys_channel_send(channel, 0, size, HANDLES_AT, count));
        if (!ok) { break; }
        for (size_t i = 0; i < count; ++i) { s->handles[sent++] = STARTUP_NONE; }
        if (sent == s->record.handle_count) { break; }
    }
    startup_close(s);
    return ok;
}

static int stream(const startup* s, uint16_t slot, unsigned direction) {
    if (!slot) { return 1; }
    const uint64_t info   = sys_obj_info(startup_handle(s, slot));
    const uint64_t rights = info >> 32;
    return (uint32_t)info == ABI_TYPE_SOCKET &&
           (rights & ~((uint64_t)ABI_RIGHT_DUPLICATE)) == (ABI_RIGHT_WAIT | direction);
}

int startup_types(const startup* s) {
    const startup_record* r = &s->record;
    if (r->directory && (uint32_t)sys_obj_info(startup_handle(s, r->directory)) != ABI_TYPE_CHANNEL) { return 0; }
    if (r->view && (uint32_t)sys_obj_info(startup_handle(s, r->view)) != ABI_TYPE_REGISTRY_VIEW) { return 0; }
    return stream(s, r->input, ABI_RIGHT_READ) && stream(s, r->output, ABI_RIGHT_WRITE) &&
           stream(s, r->diagnostic, ABI_RIGHT_WRITE);
}

int startup_receive(uint64_t channel, startup* s) {
    startup_init(s);
    size_t received = 0;
    do {
        const uint64_t ready = sys_object_wait(channel, ABI_CHANNEL_SIGNAL_READABLE | ABI_CHANNEL_SIGNAL_PEER_CLOSED,
                                               ATTACHMENT_TIMEOUT_NS);
        if (sys_is_error(ready) || !(ready & ABI_CHANNEL_SIGNAL_READABLE)) { break; }
        const uint64_t got =
            sys_channel_recv(channel, 0, sizeof(startup_record), HANDLES_AT, ABI_CHANNEL_MAX_MESSAGE_HANDLES);
        if (sys_is_error(got)) { break; }
        const size_t size  = (uint32_t)got;
        const size_t count = got >> 32;
        int valid;
        if (!received) {
            sys_copy_in(&s->record, 0, size);
            valid = startup_valid(&s->record, size);
        } else {
            startup_frame frame = {0};
            if (size == sizeof(frame)) { sys_copy_in(&frame, 0, size); }
            valid =
                frame.magic == STARTUP_MAGIC && frame.version == STARTUP_VERSION && frame.first_slot == received + 1;
        }
        if (!valid || count != batch(s->record.handle_count - received)) {
            sys_close_arrived(got, HANDLES_AT);
            break;
        }
        sys_copy_in(s->handles + received, HANDLES_AT, count * sizeof(uint64_t));
        received += count;
        if (received == s->record.handle_count) {
            if (startup_types(s)) { return 1; }
            break;
        }
    } while (1);

    // Never let an unvalidated wire count drive cleanup.
    s->record.handle_count = (uint16_t)received;
    startup_close(s);
    return 0;
}
