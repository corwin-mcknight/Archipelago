#pragma once

#include <kernel/sched/task_construction.h>
#include <kernel/testing/testing.h>

#include "../syscalls/internal.h"

namespace kernel::testing {

template <size_t N> constexpr abi_registry_name registry_name(const char (&text)[N]) {
    static_assert(N - 1 <= ABI_REGISTRY_NAME_MAX);
    abi_registry_name name{};
    name.size = N - 1;
    for (size_t i = 0; i < N - 1; ++i) { name.bytes[i] = text[i]; }
    return name;
}

struct RegistryCaller {
    static constexpr size_t OFFSET = KERNEL_MINIMUM_PAGE_SIZE - 19;
    ktl::ref<sched::Task> task     = ktl::make_ref<sched::Task>();
    ktl::ref<sched::Thread> thread = ktl::make_ref<sched::Thread>(task);
    obj::HandleTable& table        = task->handles();

    explicit RegistryCaller(const sched::ipc_buffer& ipc) { thread->set_ipc(ipc); }

    uint64_t call(uint64_t op, uint64_t view, abi_registry_name name = {}, uint64_t other = 0,
                  abi_registry_name source = {}, uint64_t rights = 0) {
        abi_registry_request request{view, other, rights, name, source};
        thread->ipc().range(OFFSET, sizeof(request)).unwrap().write(&request, sizeof(request));
        return syscalls::sys_registry(*thread, op, OFFSET);
    }

    uint64_t create_admin() {
        auto factory = ktl::make_ref<sched::TaskFactory>();
        factory->enable_registry_for(task->id());
        KTEST_UNWRAP(id, table.insert(factory, obj::RIGHT_WRITE));
        uint64_t admin = call(ABI_REGISTRY_CREATE, obj::pack_handle(id));
        KTEST_REQUIRE_TRUE(static_cast<int64_t>(admin) >= 0);
        KTEST_REQUIRE_TRUE(table.close(id).is_ok());
        return admin;
    }

    uint64_t publish_object(uint64_t admin, abi_registry_name name, obj::HandleId id, uint64_t rights) {
        return call(ABI_REGISTRY_PUBLISH_OBJECT, admin, name, obj::pack_handle(id), {}, rights);
    }
};

}  // namespace kernel::testing
