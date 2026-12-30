#pragma once

#include <kernel/obj/handle_table.h>
#include <kernel/obj/type_registry.h>

namespace kernel::obj {

class Channel;

// The one administrative view owns the canonical mappings. Each ordinary view
// holds only its selected registrations, never a reference to another view.
class RegistryView : public Object {
   public:
    DECLARE_OBJECT_TYPE(RegistryView, type_ids::REGISTRY_VIEW)
    static constexpr Rights DEFAULT_RIGHTS = RIGHT_READ | RIGHT_WRITE | RIGHT_DUPLICATE;

    static ktl::result<void> register_type(TypeRegistry& registry) {
        return registry.register_type(TYPE_ID, "registry_view", DEFAULT_RIGHTS);
    }

    explicit RegistryView(ktl::ref<synchronization::mutex> lock, bool admin)
        : Object(TYPE_ID), m_lock(ktl::move(lock)), m_admin(admin) {}

    static ktl::result<HandleId> create(HandleTable& table);
    ktl::result<HandleId> derive(HandleTable& table, Rights rights, bool snapshot);
    ktl::result<void> alias(const abi_registry_name& local, RegistryView& source, const abi_registry_name& name);
    ktl::result<void> remove(const abi_registry_name& local);
    ktl::result<void> name_at(size_t index, abi_registry_name& out);
    ktl::result<void> publish_object(const abi_registry_name& name, HandleTable& table, HandleId id, uint64_t rights);
    ktl::result<void> publish_service(const abi_registry_name& name, HandleTable& table, ktl::maybe<HandleId> endpoint);
    ktl::result<HandleId> acquire(const abi_registry_name& local, HandleTable& table);

   private:
    struct Registration;
    struct Mapping {
        abi_registry_name local;
        ktl::ref<Registration> registration;
    };

    ktl::maybe<size_t> find(const abi_registry_name& name) const;
    ktl::result<void> add(const abi_registry_name& local, ktl::ref<Registration> registration);
    static ktl::result<HandleId> connect(HandleTable& table, Channel& publisher, const abi_registry_name& canonical);

    // The same lock covers every mapping and live publication in this registry,
    // including atomic aliases between two views. Delivery runs after unlocking.
    ktl::ref<synchronization::mutex> m_lock;
    const bool m_admin;
    ktl::vector<Mapping> m_mappings;
};

}  // namespace kernel::obj
