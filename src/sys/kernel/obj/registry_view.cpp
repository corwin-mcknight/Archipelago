#include <abi/message.h>
#include <kernel/obj/channel.h>
#include <kernel/obj/registry_view.h>
#include <kernel/sched/task.h>

#include <ktl/string_view>

namespace kernel::obj {

struct RegistryView::Registration {
    abi_registry_name canonical;
    VerifiedHandle capability{};
    ktl::ref<Channel> publisher;
};

ktl::result<HandleId> RegistryView::create(HandleTable& table) {
    auto lock = ktl::make_ref<synchronization::mutex>();
    if (!lock) { return ktl::err(ktl::errc::oom); }
    return table.emplace<RegistryView>(DEFAULT_RIGHTS, ktl::move(lock), true);
}

ktl::maybe<size_t> RegistryView::find(const abi_registry_name& name) const {
    ktl::string_view key(name.bytes, name.size);
    for (size_t i = 0; i < m_mappings.size(); ++i) {
        const auto& local = m_mappings[i].local;
        if (key == ktl::string_view(local.bytes, local.size)) { return i; }
    }
    return ktl::nothing;
}

ktl::result<void> RegistryView::add(const abi_registry_name& local, ktl::ref<Registration> registration) {
    if (find(local)) { return ktl::err(ktl::errc::already_registered); }
    if (!m_mappings.push_back({local, ktl::move(registration)})) { return ktl::err(ktl::errc::oom); }
    return ktl::result<void>::ok();
}

ktl::result<HandleId> RegistryView::derive(HandleTable& table, Rights rights, bool snapshot) {
    auto view = ktl::make_ref<RegistryView>(m_lock, false);
    if (!view) { return ktl::err(ktl::errc::oom); }
    if (snapshot) {
        synchronization::lock_guard guard(*m_lock);
        if (!view->m_mappings.reserve(m_mappings.size())) { return ktl::err(ktl::errc::oom); }
        for (const auto& mapping : m_mappings) {
            if (!view->m_mappings.push_back(mapping)) { return ktl::err(ktl::errc::oom); }
        }
    }
    return table.insert(ktl::move(view), rights);
}

ktl::result<void> RegistryView::alias(const abi_registry_name& local, RegistryView& source,
                                      const abi_registry_name& name) {
    if (m_admin || m_lock != source.m_lock) { return ktl::err(ktl::errc::rights_violation); }
    synchronization::lock_guard guard(*m_lock);
    auto index = source.find(name);
    if (!index) { return ktl::err(ktl::errc::not_found); }
    return add(local, source.m_mappings[*index].registration);
}

ktl::result<void> RegistryView::remove(const abi_registry_name& local) {
    if (m_admin) { return ktl::err(ktl::errc::rights_violation); }
    ktl::ref<Registration> removed;
    synchronization::lock_guard guard(*m_lock);
    auto index = find(local);
    if (!index) { return ktl::err(ktl::errc::not_found); }
    removed = ktl::move(m_mappings[*index].registration);
    m_mappings.swap_remove(*index);
    return ktl::result<void>::ok();
}

ktl::result<void> RegistryView::name_at(size_t index, abi_registry_name& out) {
    synchronization::lock_guard guard(*m_lock);
    if (index >= m_mappings.size()) { return ktl::err(ktl::errc::not_found); }
    const auto& local = m_mappings[index].local;
    // Do not disclose unused bytes from another task's IPC descriptor.
    out               = {};
    out.size          = local.size;
    __builtin_memcpy(out.bytes, local.bytes, local.size);
    return ktl::result<void>::ok();
}

ktl::result<void> RegistryView::publish_object(const abi_registry_name& name, HandleTable& table, HandleId id,
                                               uint64_t rights) {
    if (!m_admin) { return ktl::err(ktl::errc::rights_violation); }
    auto verified = table.verify(id, RIGHT_DUPLICATE);
    if (verified.is_err()) { return ktl::err(verified.unwrap_err()); }
    auto handle = verified.unwrap();
    if ((rights & handle.rights) != rights) { return ktl::err(ktl::errc::rights_violation); }
    // A registration must not retain a view or an owner of a handle table containing views.
    auto type = handle.object->type_id();
    if (type == TYPE_ID || type == type_ids::TASK || type == type_ids::THREAD) {
        return ktl::err(ktl::errc::invalid_operation);
    }
    auto entry = ktl::make_ref<Registration>();
    if (!entry) { return ktl::err(ktl::errc::oom); }
    entry->canonical  = name;
    entry->capability = {ktl::move(handle.object), static_cast<Rights>(rights)};
    synchronization::lock_guard guard(*m_lock);
    return add(name, ktl::move(entry));
}

ktl::result<void> RegistryView::publish_service(const abi_registry_name& name, HandleTable& table,
                                                ktl::maybe<HandleId> endpoint) {
    if (!m_admin) { return ktl::err(ktl::errc::rights_violation); }
    ktl::ref<Channel> retired;
    synchronization::lock_guard guard(*m_lock);
    auto index = find(name);
    ktl::ref<Registration> entry;
    if (index) {
        entry = m_mappings[*index].registration;
        if (!endpoint || entry->capability.object ||
            (entry->publisher && !(entry->publisher->signals() & Channel::SIGNAL_PEER_CLOSED))) {
            return ktl::err(ktl::errc::already_registered);
        }
    } else {
        entry = ktl::make_ref<Registration>();
        if (!entry) { return ktl::err(ktl::errc::oom); }
        entry->canonical = name;
        auto added       = add(name, entry);
        if (added.is_err() || !endpoint) { return added; }
    }

    // Make all fallible allocations before consuming the caller's endpoint.
    auto publisher = Channel::take_publisher(table, *endpoint);
    if (publisher.is_err()) {
        if (!index) { (void)m_mappings.pop_back(); }
        return ktl::err(publisher.unwrap_err());
    }
    retired          = ktl::move(entry->publisher);
    entry->publisher = publisher.unwrap();
    return ktl::result<void>::ok();
}

ktl::result<HandleId> RegistryView::acquire(const abi_registry_name& local, HandleTable& table) {
    ktl::ref<Registration> entry;
    ktl::ref<Channel> publisher;
    {
        synchronization::lock_guard guard(*m_lock);
        auto index = find(local);
        if (!index) { return ktl::err(ktl::errc::not_found); }
        entry     = m_mappings[*index].registration;
        publisher = entry->publisher;
        if (publisher && (publisher->signals() & Channel::SIGNAL_PEER_CLOSED)) {
            // Keep the reservation, release the stale endpoint after unlocking.
            entry->publisher.reset();
            return ktl::err(ktl::errc::unavailable);
        }
    }
    if (entry->capability.object) { return table.insert(entry->capability.object, entry->capability.rights); }
    if (!publisher) { return ktl::err(ktl::errc::unavailable); }
    return connect(table, *publisher, entry->canonical);
}

ktl::result<HandleId> RegistryView::connect(HandleTable& table, Channel& publisher,
                                            const abi_registry_name& canonical) {
    abi_message_header header{ABI_COORD_OP_CONNECTION, 0, 0};
    auto created = MessageBuffer::create(sizeof(header) + canonical.size);
    if (created.is_err()) { return ktl::err(created.unwrap_err()); }
    auto message = created.unwrap();
    __builtin_memcpy(message.data(), &header, sizeof(header));
    __builtin_memcpy(message.data() + sizeof(header), canonical.bytes, canonical.size);

    auto pair = Channel::create();
    if (pair.is_err()) { return ktl::err(pair.unwrap_err()); }
    auto ends = pair.unwrap();
    ends.first->mark_pending_offer(publisher);
    auto kernel = sched::kernel_task();
    if (!kernel) { return ktl::err(ktl::errc::oom); }
    auto& escrow = kernel->handles();
    auto server  = escrow.insert(ktl::move(ends.second), Channel::DEFAULT_RIGHTS);
    if (server.is_err()) { return ktl::err(server.unwrap_err()); }
    static_assert(MessageBuffer::MAX_HANDLES >= 1);
    message.attach_handle(server.unwrap());
    auto client = table.insert(ktl::move(ends.first), Channel::DEFAULT_RIGHTS);
    if (client.is_err()) { return ktl::err(client.unwrap_err()); }
    auto sent = publisher.enqueue(ktl::move(message), *kernel, true);
    if (sent.is_err()) {
        (void)table.close(client.unwrap());
        auto error = sent.unwrap_err();
        return ktl::err(error == ktl::errc::peer_closed ? ktl::errc::unavailable : error);
    }
    return ktl::result<HandleId>::ok(client.unwrap());
}

}  // namespace kernel::obj
