#include <kernel/mm/object_arena.h>
#include <kernel/obj/channel.h>
#include <kernel/sched/task.h>
#include <kernel/synchronization/guard.h>
#include <kernel/synchronization/mutex.h>
#include <std/new.h>

namespace kernel::obj {

// The pair's shared half: one lock covering both directions, raw back-pointers to the endpoints
// (nulled as each dies, so a live pointer here is always safe to signal), and the two message
// queues indexed by the side that reads them. Refcounted separately from the endpoints so neither
// endpoint keeps the other alive -- only this state outlives the first close.
struct channel_state {
    // Channel state allocates from its AUMI arena: exact-size zeroed slots instead of the
    // general heap's next power-of-two class. Operators defined below the arena, which needs
    // the complete type's size.
    static void* operator new(size_t size, const std::nothrow_t&) noexcept;
    static void operator delete(void* ptr);

    kernel::synchronization::mutex lock;
    Channel* ends[2]  = {nullptr, nullptr};
    ObjectId provider = 0;  // Set once on the dedicated control pair.
    // A pending connection cannot carry the control endpoint that owns its offer.
    // The provider clears this on dequeue without taking the connection's lock.
    ktl::atomic<ObjectId> pending_provider{0};

    struct message_queue {
        MessageBuffer slots[Channel::QUEUE_DEPTH];
        size_t head  = 0;
        size_t count = 0;
    };
    message_queue inbound[2];
};

[[clang::no_destroy]] static kernel::mm::object_arena g_channel_state_arena("channel-state", sizeof(channel_state),
                                                                            alignof(channel_state));

void* channel_state::operator new(size_t size, const std::nothrow_t&) noexcept {
    return size <= sizeof(channel_state) ? g_channel_state_arena.alloc() : nullptr;
}
void channel_state::operator delete(void* ptr) { g_channel_state_arena.free(ptr); }

ktl::result<MessageBuffer> MessageBuffer::create(size_t length) {
    if (length > Channel::MAX_MESSAGE_BYTES) { return ktl::err(ktl::errc::out_of_range); }
    MessageBuffer buffer;
    if (length != 0) {
        buffer.m_page = channel_page_alloc();
        if (buffer.m_page == 0) { return ktl::err(ktl::errc::oom); }
    }
    buffer.m_length = length;
    return ktl::result<MessageBuffer>::ok(ktl::move(buffer));
}

// Close handles still escrowed when the message dies -- the "channel destroyed with handles in
// flight" path, where the kernel closes them like any other handle. Run after releasing the state
// lock so close can destroy another channel endpoint. Channel::write rejects handles to either
// endpoint of its own pair, preventing a queue -> endpoint -> queue ownership cycle.
void MessageBuffer::release_handles() {
    if (m_handle_count == 0) { return; }
    auto& escrow = kernel::sched::kernel_task()->handles();
    for (size_t i = 0; i < m_handle_count; i++) { (void)escrow.close(m_handles[i]); }
    m_handle_count = 0;
}

bool MessageBuffer::creates_channel_cycle(const Channel& channel) const {
    if (m_handle_count == 0) { return false; }
    auto& escrow = kernel::sched::kernel_task()->handles();
    for (size_t i = 0; i < m_handle_count; i++) {
        auto handle = escrow.verify(m_handles[i], 0);
        if (handle.is_err()) { continue; }
        auto verified = handle.unwrap();
        if (verified.object->type_id() != Channel::TYPE_ID) { continue; }
        auto endpoint = ktl::static_ref_cast<Channel>(verified.object);
        if (endpoint->m_state.get() == channel.m_state.get() ||
            endpoint->id() == channel.m_state->pending_provider.load()) {
            return true;
        }
    }
    return false;
}

Channel::Channel(ktl::ref<channel_state> state, uint32_t side)
    : Object(TYPE_ID), m_state(ktl::move(state)), m_side(side) {}

ktl::result<Channel::Pair> Channel::create() {
    auto state = ktl::make_ref<channel_state>();
    if (!state) { return ktl::err(ktl::errc::oom); }
    auto first  = ktl::make_ref<Channel>(state, 0u);
    auto second = ktl::make_ref<Channel>(state, 1u);
    if (!first || !second) { return ktl::err(ktl::errc::oom); }

    // No lock: nothing can reach the pair before create() returns it.
    state->ends[0] = first.get();
    state->ends[1] = second.get();
    first->signal_set(SIGNAL_WRITABLE);
    second->signal_set(SIGNAL_WRITABLE);
    return ktl::result<Pair>::ok(Pair{ktl::move(first), ktl::move(second)});
}

Channel::~Channel() {
    {
        kernel::synchronization::lock_guard guard(m_state->lock);
        m_state->ends[m_side] = nullptr;
        if (Channel* peer = m_state->ends[m_side ^ 1]) {
            peer->signal_clear(SIGNAL_WRITABLE);
            peer->signal_set(SIGNAL_PEER_CLOSED);
        }
    }
    // No reader remains and writers now see PEER_CLOSED. Drain only this unreachable
    // direction, outside the pair lock because closing escrow can destroy other endpoints.
    auto& unread = m_state->inbound[m_side];
    while (unread.count) {
        unread.slots[unread.head] = MessageBuffer{};
        unread.head               = (unread.head + 1) % QUEUE_DEPTH;
        --unread.count;
    }
}

ktl::result<ktl::ref<Channel>> Channel::take_publisher(HandleTable& table, HandleId id) {
    auto verified = table.get<Channel>(id, RIGHT_WRITE | RIGHT_TRANSFER);
    if (verified.is_err()) { return ktl::err(verified.unwrap_err()); }
    auto sender = verified.unwrap();
    auto& state = *sender->m_state;
    kernel::synchronization::lock_guard guard(state.lock);
    auto* receiver = state.ends[sender->m_side ^ 1];
    if (!receiver) { return ktl::err(ktl::errc::peer_closed); }
    // Neither preloaded offers nor replies carrying a reference back to a view may be retained.
    if (state.provider || state.inbound[0].count || state.inbound[1].count) {
        return ktl::err(ktl::errc::invalid_operation);
    }
    // The verified reference pins this endpoint. A racing transfer or close invalidates the id.
    auto removed = table.close(id);
    if (removed.is_err()) { return ktl::err(removed.unwrap_err()); }
    state.provider = receiver->id();
    receiver->signal_clear(SIGNAL_WRITABLE);
    return ktl::result<ktl::ref<Channel>>::ok(ktl::move(sender));
}

void Channel::mark_pending_offer(const Channel& publisher) {
    // The provider ID is immutable once take_publisher returns.
    m_state->pending_provider.store(publisher.m_state->provider);
}

ktl::result<void> Channel::write(MessageBuffer message) {
    auto kernel = sched::kernel_task();
    if (!kernel) { return ktl::err(ktl::errc::oom); }
    return write(ktl::move(message), *kernel);
}

ktl::result<void> Channel::write(MessageBuffer message, const sched::Task& sender) {
    return enqueue(ktl::move(message), sender, false);
}

ktl::result<void> Channel::enqueue(MessageBuffer message, const sched::Task& sender, bool connection) {
    // Re-stamp even an in-kernel forward. A queued message must never pin the
    // sender's handle table (which can itself own a channel to this queue).
    if (!sender.entitlements()) { return ktl::err(ktl::errc::invalid_operation); }
    message.m_sender_id = sender.id();
    message.m_sender    = sender.entitlements();

    // Reject a return path into this pair or the queue holding its unaccepted server.
    // Dropping the message outside the state lock closes its escrow.
    if (message.creates_channel_cycle(*this)) { return ktl::err(ktl::errc::invalid_operation); }

    kernel::synchronization::lock_guard guard(m_state->lock);
    Channel* peer = m_state->ends[m_side ^ 1];
    if (!peer) { return ktl::err(ktl::errc::peer_closed); }
    if (connection ? m_state->provider != peer->id() : m_state->provider != 0) {
        return ktl::err(ktl::errc::invalid_operation);
    }

    auto& queue = m_state->inbound[m_side ^ 1];
    if (queue.count == QUEUE_DEPTH) { return ktl::err(ktl::errc::capacity_exhausted); }
    queue.slots[(queue.head + queue.count) % QUEUE_DEPTH] = ktl::move(message);
    queue.count++;

    peer->signal_set(SIGNAL_READABLE);
    if (queue.count == QUEUE_DEPTH) { signal_clear(SIGNAL_WRITABLE); }
    return ktl::result<void>::ok();
}

ktl::result<MessageBuffer> Channel::read(size_t max_bytes, size_t max_handles) {
    // Keep the removed message alive beyond the queue lock. Both looking up an
    // offered endpoint and discarding oversized cargo may block on the handle table.
    MessageBuffer message;
    bool offer;
    {
        kernel::synchronization::lock_guard guard(m_state->lock);
        auto& queue = m_state->inbound[m_side];
        if (queue.count == 0) {
            bool peer_alive = m_state->ends[m_side ^ 1] != nullptr;
            return ktl::err(peer_alive ? ktl::errc::would_block : ktl::errc::peer_closed);
        }

        // An oversized front message is consumed and discarded, not left queued: READABLE is
        // edge-observed by ports, so a message nobody can ever receive would otherwise wedge the
        // endpoint (and every message behind it) forever.
        bool oversized =
            queue.slots[queue.head].size() > max_bytes || queue.slots[queue.head].handle_count() > max_handles;

        bool was_full = queue.count == QUEUE_DEPTH;
        message       = ktl::move(queue.slots[queue.head]);
        queue.head    = (queue.head + 1) % QUEUE_DEPTH;
        queue.count--;

        if (queue.count == 0) { signal_clear(SIGNAL_READABLE); }
        if (was_full) {
            if (Channel* peer = m_state->ends[m_side ^ 1]) { peer->signal_set(SIGNAL_WRITABLE); }
        }
        if (oversized) { return ktl::err(ktl::errc::truncated); }
        offer = m_state->provider == id() && message.m_handle_count == 1;
    }
    if (offer) {
        auto server = sched::kernel_task()->handles().get<Channel>(message.m_handles[0]);
        if (server.is_ok()) { server.unwrap()->m_state->pending_provider.store(0); }
    }
    return ktl::result<MessageBuffer>::ok(ktl::move(message));
}

}  // namespace kernel::obj
