#include <abi/entitlement.h>
#include <kernel/obj/entitlement.h>
#include <kernel/obj/port.h>
#include <kernel/sched/task_construction.h>

#include "internal.h"

namespace kernel::syscalls {
namespace {
using namespace obj;

uint64_t handle_result(ktl::result<HandleId> result) {
    return result.is_ok() ? pack_handle(result.unwrap()) : errc_of(result.unwrap_err());
}

uint64_t status(ktl::result<void> result) { return result.is_ok() ? 0 : errc_of(result.unwrap_err()); }

uint64_t create_set(HandleTable& table, HandleId admin, uint64_t source) {
    const bool independent = source == ABI_ENTITLEMENT_INDEPENDENT;
    auto allowed           = table.get<GrantAdmin>(admin, independent ? RIGHT_WRITE : RIGHT_READ);
    if (allowed.is_err()) { return errc_of(allowed.unwrap_err()); }
    if (independent) { return handle_result(table.emplace<EntitlementSet>(EntitlementSet::DEFAULT_RIGHTS)); }

    auto sender = table.get<EntitlementSet>(unpack_handle(source), RIGHT_READ);
    if (sender.is_err()) { return errc_of(sender.unwrap_err()); }
    auto child = EntitlementSet::inherit(*sender.unwrap());
    if (child.is_err()) { return errc_of(child.unwrap_err()); }
    return handle_result(table.insert(child.unwrap(), EntitlementSet::DEFAULT_RIGHTS));
}

uint64_t install_grant(sched::Thread& self, bool derive, HandleId authority, uint64_t rule_offset) {
    auto& table = self.owner()->handles();
    ktl::ref<Grant> parent;
    if (derive) {
        auto source = table.get<Grant>(authority, RIGHT_READ | RIGHT_WRITE);
        if (source.is_err()) { return errc_of(source.unwrap_err()); }
        parent = source.unwrap();
    } else {
        auto admin = table.get<GrantAdmin>(authority, RIGHT_WRITE);
        if (admin.is_err()) { return errc_of(admin.unwrap_err()); }
    }
    auto input = self.ipc().range(rule_offset, sizeof(abi_entitlement_rule));
    if (input.is_err()) { return errc_of(input.unwrap_err()); }
    abi_entitlement_rule rule;
    input.unwrap().read(&rule, sizeof(rule));
    auto grant = Grant::create(self.owner()->id(), rule, ktl::move(parent));
    if (grant.is_err()) { return errc_of(grant.unwrap_err()); }
    return handle_result(table.insert(grant.unwrap(), Grant::DEFAULT_RIGHTS));
}

// Keep the bounded output record off the dispatcher's stack frame.
[[gnu::noinline]] uint64_t describe(const ktl::ref<Object>& object, uint64_t index, const sched::IpcRange& output) {
    abi_entitlement_info info;
    bool present;
    if (object->type_id() == EntitlementSet::TYPE_ID) {
        present = static_cast<EntitlementSet*>(object.get())->inspect(index, info);
    } else if (object->type_id() == Grant::TYPE_ID) {
        present = index == 0 && Grant::inspect(ktl::static_ref_cast<Grant>(object), info);
    } else {
        return errc_of(ktl::errc::wrong_type);
    }
    if (!present) { return 0; }
    output.write(&info, sizeof(info));
    return 1;
}

}  // namespace

uint64_t sys_entitlement(sched::Thread& self, uint64_t operation, uint64_t a, uint64_t b, uint64_t c) {
    using namespace obj;
    auto& table     = self.owner()->handles();
    HandleId handle = unpack_handle(a);
    switch (operation) {
        case ABI_ENTITLEMENT_ADMIN_CREATE: {
            auto factory = table.get<sched::TaskFactory>(handle, RIGHT_WRITE);
            if (factory.is_err()) { return errc_of(factory.unwrap_err()); }
            // Task creation authority can move to a loader. Boot authority stays with init.
            if (!self.owner()->owns_boot_factory(factory.unwrap()->id())) {
                return errc_of(ktl::errc::rights_violation);
            }
            return handle_result(table.emplace<GrantAdmin>(GrantAdmin::DEFAULT_RIGHTS));
        }
        case ABI_ENTITLEMENT_CREATE: return create_set(table, handle, b);
        case ABI_ENTITLEMENT_DECLARE: {
            auto set = table.get<EntitlementSet>(handle, RIGHT_WRITE);
            if (set.is_err()) { return errc_of(set.unwrap_err()); }
            if (c > 1) { return errc_of(ktl::errc::invalid_operation); }
            auto input = self.ipc().range(b, sizeof(abi_entitlement_rule));
            if (input.is_err()) { return errc_of(input.unwrap_err()); }
            abi_entitlement_rule rule;
            input.unwrap().read(&rule, sizeof(rule));
            return status(set.unwrap()->declare(self.owner()->id(), rule, c != 0));
        }
        case ABI_ENTITLEMENT_GET: {
            auto verified = table.verify(handle, RIGHT_READ);
            if (verified.is_err()) { return errc_of(verified.unwrap_err()); }
            auto output = self.ipc().range(c, sizeof(abi_entitlement_info));
            if (output.is_err()) { return errc_of(output.unwrap_err()); }
            return describe(verified.unwrap().object, b, output.unwrap());
        }
        case ABI_ENTITLEMENT_SELF: return handle_result(table.insert(self.owner()->entitlements(), RIGHT_READ));
        case ABI_ENTITLEMENT_ADD: {
            auto set = table.get<EntitlementSet>(handle, RIGHT_WRITE);
            if (set.is_err()) { return errc_of(set.unwrap_err()); }
            auto grant = table.get<Grant>(unpack_handle(b), RIGHT_WRITE);
            if (grant.is_err()) { return errc_of(grant.unwrap_err()); }
            return status(set.unwrap()->add(grant.unwrap()));
        }
        case ABI_ENTITLEMENT_REMOVE: {
            auto entry = table.verify(handle, 0, EntitlementSet::TYPE_ID);
            if (entry.is_err()) { return errc_of(entry.unwrap_err()); }
            auto verified = entry.unwrap();
            auto set      = ktl::static_ref_cast<EntitlementSet>(verified.object);
            if (!(verified.rights & RIGHT_WRITE) &&
                (!(verified.rights & RIGHT_READ) || set != self.owner()->entitlements())) {
                return errc_of(ktl::errc::rights_violation);
            }
            return status(set->remove(b));
        }
        case ABI_ENTITLEMENT_WATCH: {
            auto set = table.get<EntitlementSet>(handle, RIGHT_READ);
            if (set.is_err()) { return errc_of(set.unwrap_err()); }
            auto port = table.get<Port>(unpack_handle(b), RIGHT_WRITE);
            if (port.is_err()) { return errc_of(port.unwrap_err()); }
            return status(set.unwrap()->watch(*port.unwrap(), c));
        }
        case ABI_GRANT_CREATE:
        case ABI_GRANT_DERIVE: return install_grant(self, operation == ABI_GRANT_DERIVE, handle, b);
        case ABI_GRANT_REVOKE: {
            auto grant = table.get<Grant>(handle, RIGHT_SIGNAL);
            if (grant.is_err()) { return errc_of(grant.unwrap_err()); }
            grant.unwrap()->revoke();
            return 0;
        }
        default: return errc_of(ktl::errc::invalid_operation);
    }
}

}  // namespace kernel::syscalls
