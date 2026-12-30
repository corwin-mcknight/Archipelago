#pragma once

#include <kernel/obj/channel.h>
#include <kernel/obj/entitlement.h>
#include <kernel/obj/handle_table.h>
#include <kernel/obj/object.h>
#include <kernel/obj/type_registry.h>
#include <kernel/obj/types.h>
#include <kernel/sched/thread.h>
#include <kernel/synchronization/mutex.h>

#include <ktl/atomic>
#include <ktl/ref>
#include <ktl/result>
#include <ktl/vector>

namespace kernel::mm { class vm_aspace; }

namespace kernel::sched {

enum class task_state : uint32_t { NEW = 0, RUNNING, TERMINATED };

class Task : public kernel::obj::Object {
   public:
    DECLARE_OBJECT_TYPE(Task, kernel::obj::type_ids::TASK)
    static constexpr uint32_t SIGNAL_TERMINATED = 1u << 0;

    explicit Task(ktl::ref<obj::EntitlementSet> set = {})
        : Object(TYPE_ID), m_entitlements(set ? ktl::move(set) : ktl::make_ref<obj::EntitlementSet>(true)) {}

    const ktl::ref<obj::EntitlementSet>& entitlements() const { return m_entitlements; }
    void set_boot_factory(obj::ObjectId id) { m_boot_factory = id; }
    bool owns_boot_factory(obj::ObjectId id) const { return m_boot_factory != 0 && m_boot_factory == id; }

    void set_owned_name(const char* name) {
        size_t i = 0;
        if (name) {
            for (; i + 1 < sizeof(m_owned_name) && name[i]; ++i) { m_owned_name[i] = name[i]; }
        }
        m_owned_name[i] = 0;
        set_name(m_owned_name);
    }

    kernel::obj::HandleTable& handles() { return m_handles; }

    ktl::result<void> add_thread(ktl::ref<Thread> thread);
    void remove_thread(kernel::obj::ObjectId thread_id);
    size_t thread_count();

    // Copies refs to all threads under the task lock, so callers can inspect or format
    // without holding it. Returns false if the copy failed to allocate; out may be partially
    // filled in that case.
    bool snapshot_threads(ktl::vector<ktl::ref<Thread>>& out);

    task_state state();
    void set_state(task_state state);

    // Exit and kill stop every thread. A fault records its cause but stops just the faulting thread.
    ktl::result<void> stop_threads(uint32_t cause, uint32_t status);

    void record_exit(uint32_t cause, uint32_t status) {
        kernel::synchronization::lock_guard guard(m_lock);
        m_accept_threads = false;
        record_first_exit(cause, status);
    }
    uint64_t exit_code() const {
        const auto code = m_exit_code.load();
        // A task whose threads all used THREAD_EXIT completed without an explicit status.
        return code == NO_EXIT ? 0 : code;
    }

    kernel::mm::vm_aspace* aspace() const { return m_aspace; }
    void set_aspace(kernel::mm::vm_aspace* aspace) { m_aspace = aspace; }

    kernel::obj::HandleId owner_handle() const { return m_owner_handle; }
    void set_owner_handle(kernel::obj::HandleId id) { m_owner_handle = id; }

    // The kernel-parented bootstrap endpoint, used for init. Userspace-created tasks instead
    // hand this endpoint to their creator's handle table. Writing to it queues mail on the
    // task's slot-0 endpoint; dropping it signals parent death. Teardown releases the kernel end.
    const ktl::ref<kernel::obj::Channel>& mailbox() const { return m_mailbox; }
    void set_mailbox(ktl::ref<kernel::obj::Channel> end) { m_mailbox = ktl::move(end); }

    // IPC-buffer slots in this task's address space. Threads need distinct buffer addresses and
    // the VMM has no first-fit search, so slots are handed out from a bitmap and returned when the
    // thread goes away -- a monotonic counter would leak the address space of a task that spawns
    // and reaps workers over a long life.
    //
    // Bookkeeping only: a slot is not reusable until its buffer is also unmapped, which is VMM work
    // this class deliberately does not do. Use kernel::sched::release_thread_ipc() to do both.
    ktl::maybe<size_t> acquire_ipc_slot();
    void release_ipc_slot(size_t slot);

    static ktl::result<void> register_type(kernel::obj::TypeRegistry& registry) {
        using namespace kernel::obj;
        return registry.register_type(TYPE_ID, "task", RIGHT_READ | RIGHT_WRITE | RIGHT_DUPLICATE | RIGHT_WAIT);
    }

   private:
    // Fault and stop paths use different locks. Publish both fields with one first-writer-wins operation.
    // No valid cause sets the top bit. In particular EXITED with status UINT32_MAX is valid.
    static constexpr uint64_t NO_EXIT = UINT64_MAX;
    bool record_first_exit(uint32_t cause, uint32_t status) {
        uint64_t expected = NO_EXIT;
        return m_exit_code.compare_exchange(expected, (static_cast<uint64_t>(cause) << 32) | status);
    }

    char m_owned_name[64] = {};
    kernel::obj::HandleTable m_handles;
    const ktl::ref<obj::EntitlementSet> m_entitlements;
    obj::ObjectId m_boot_factory = 0;
    ktl::vector<ktl::ref<Thread>> m_threads;
    kernel::synchronization::mutex m_lock;
    kernel::mm::vm_aspace* m_aspace      = nullptr;
    task_state m_state                   = task_state::NEW;
    kernel::obj::HandleId m_owner_handle = kernel::obj::HandleId::invalid();
    bool m_accept_threads                = true;
    ktl::atomic<uint64_t> m_exit_code{NO_EXIT};
    ktl::ref<kernel::obj::Channel> m_mailbox;
    // One bit per slot; see IPC_BUFFER_MAX_SLOTS.
    uint64_t m_ipc_slots = 0;
};

// Task zero. Lazy-created on first use: kernel boot reaches it from obj_init(), host tests
// directly. The kernel's own threads and handles live here; there is no global handle table.
ktl::ref<Task> kernel_task();

void register_task(ktl::ref<Task> task);
void unregister_task(kernel::obj::ObjectId task_id);
bool snapshot_tasks(ktl::vector<ktl::ref<Task>>& out);

}  // namespace kernel::sched
