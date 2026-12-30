#include <kernel/obj/registry_view.h>
#include <kernel/sched/task_construction.h>

#include "internal.h"

namespace kernel::syscalls {
namespace {

using namespace kernel::obj;

static_assert(sizeof(abi_registry_name) == 128 && sizeof(abi_registry_request) == 280);
static_assert(static_cast<int64_t>(ktl::errc::already_registered) == ABI_ERR_ALREADY_REGISTERED);
static_assert(static_cast<int64_t>(ktl::errc::rights_violation) == ABI_ERR_RIGHTS_VIOLATION);
static_assert(static_cast<int64_t>(ktl::errc::capacity_exhausted) == ABI_ERR_CAPACITY_EXHAUSTED);
static_assert(static_cast<int64_t>(ktl::errc::out_of_range) == ABI_ERR_OUT_OF_RANGE);
static_assert(static_cast<int64_t>(ktl::errc::not_found) == ABI_ERR_NOT_FOUND);
static_assert(static_cast<int64_t>(ktl::errc::unavailable) == ABI_ERR_UNAVAILABLE);

uint64_t result_of(const ktl::result<HandleId>& result) {
    return result.is_ok() ? pack_handle(result.unwrap()) : errc_of(result.unwrap_err());
}

uint64_t result_of(ktl::result<void> result) { return result.is_ok() ? 0 : errc_of(result.unwrap_err()); }

bool valid(const abi_registry_name& name) { return name.size != 0 && name.size <= sizeof(name.bytes); }

uint64_t create_registry(sched::Task& task, HandleId id) {
    auto verified = task.handles().get<sched::TaskFactory>(id, RIGHT_WRITE);
    if (verified.is_err()) { return errc_of(verified.unwrap_err()); }
    auto factory = verified.unwrap();
    if (!factory->claim_registry(task.id())) { return errc_of(ktl::errc::rights_violation); }
    auto root = RegistryView::create(task.handles());
    if (root.is_err()) { factory->enable_registry_for(task.id()); }
    return result_of(root);
}

}  // namespace

uint64_t sys_registry(sched::Thread& self, uint64_t operation, uint64_t request_offset) {
    auto range = self.ipc().range(request_offset, sizeof(abi_registry_request));
    if (range.is_err()) { return errc_of(range.unwrap_err()); }
    auto bytes = range.unwrap();
    abi_registry_request request;
    bytes.read(&request, sizeof(request));

    auto& task  = *self.owner();
    auto& table = task.handles();
    auto id     = unpack_handle(request.view);
    if (operation == ABI_REGISTRY_CREATE) { return create_registry(task, id); }

    constexpr Rights COPY = RIGHT_READ | RIGHT_DUPLICATE;
    if (operation == ABI_REGISTRY_DERIVE || operation == ABI_REGISTRY_NEW_VIEW) {
        auto verified = table.verify(id, COPY, RegistryView::TYPE_ID);
        if (verified.is_err()) { return errc_of(verified.unwrap_err()); }
        auto source = verified.unwrap();
        auto view   = ktl::static_ref_cast<RegistryView>(source.object);
        return result_of(view->derive(table, source.rights, operation == ABI_REGISTRY_DERIVE));
    }

    if (operation > ABI_REGISTRY_NAME_AT) { return errc_of(ktl::errc::invalid_operation); }
    bool read     = operation == ABI_REGISTRY_ACQUIRE || operation == ABI_REGISTRY_NAME_AT;
    auto verified = table.get<RegistryView>(id, read ? RIGHT_READ : RIGHT_WRITE);
    if (verified.is_err()) { return errc_of(verified.unwrap_err()); }
    auto view = verified.unwrap();
    if (operation == ABI_REGISTRY_NAME_AT) {
        auto result = view->name_at(request.other, request.name);
        if (result.is_err()) { return errc_of(result.unwrap_err()); }
        bytes.write(&request, sizeof(request));
        return request.name.size;
    }

    if (!valid(request.name)) { return errc_of(ktl::errc::out_of_range); }
    auto other = unpack_handle(request.other);
    switch (operation) {
        case ABI_REGISTRY_RESERVE: return result_of(view->publish_service(request.name, table, ktl::nothing));
        case ABI_REGISTRY_PUBLISH_SERVICE: return result_of(view->publish_service(request.name, table, other));
        case ABI_REGISTRY_PUBLISH_OBJECT:
            return result_of(view->publish_object(request.name, table, other, request.rights));
        case ABI_REGISTRY_ALIAS: {
            if (!valid(request.source)) { return errc_of(ktl::errc::out_of_range); }
            auto source = table.get<RegistryView>(other, COPY);
            if (source.is_err()) { return errc_of(source.unwrap_err()); }
            return result_of(view->alias(request.name, *source.unwrap(), request.source));
        }
        case ABI_REGISTRY_REMOVE: return result_of(view->remove(request.name));
        case ABI_REGISTRY_ACQUIRE: return result_of(view->acquire(request.name, table));
        default: return errc_of(ktl::errc::invalid_operation);
    }
}

}  // namespace kernel::syscalls
