#include <abi/message.h>
#include <abi/syscall.h>
#include <kernel/arch.h>
#include <kernel/assert.h>
#include <kernel/boot.h>
#include <kernel/config.h>
#include <kernel/log.h>
#include <kernel/mm/physmap.h>
#include <kernel/mm/vm_aspace.h>
#include <kernel/mm/vmo.h>
#include <kernel/sched/internal.h>
#include <kernel/sched/scheduler.h>
#include <kernel/sched/task_construction.h>
#include <kernel/sched/user_task.h>
#include <std/new.h>

#include <ktl/static_vector>

namespace kernel::sched {

namespace {

[[noreturn]] void user_thread_entry(void* entry) {
    uintptr_t kstack_top = 0;
    uintptr_t ipc_base   = 0;
    uintptr_t ipc_size   = 0;
    uintptr_t user_sp    = 0;
    bool stopped         = false;
    {
        // Borrow the core's reference. Neither exit_current nor enter_user unwinds this stack.
        kernel::synchronization::irq_off off;
        const auto& self = cur_cpu().current;
        kstack_top       = self->kstack_top();
        ipc_base         = self->ipc().user_base();
        ipc_size         = self->ipc().size_bytes();
        user_sp          = self->user_stack_pointer();
        stopped          = self->killed();
    }
    // A stop can catch an admitted thread before its creator queues it.
    if (stopped) { exit_current(); }
    kernel::arch::enter_user(reinterpret_cast<uintptr_t>(entry), user_sp, kstack_top, ipc_base, ipc_size);
}

// Escrow `object` into the kernel table and attach it to `message`, the same escrow a user-to-user
// handle transfer rides. False leaves the message unchanged; handles already attached stay owned
// by the message, whose destruction closes them.
bool escrow_into(kernel::obj::MessageBuffer& message, ktl::ref<kernel::obj::Object> object,
                 kernel::obj::Rights rights) {
    auto escrowed = kernel_task()->handles().insert(ktl::move(object), rights);
    if (escrowed.is_err()) { return false; }
    if (!message.attach_handle(escrowed.unwrap())) {
        (void)kernel_task()->handles().close(escrowed.unwrap());
        return false;
    }
    return true;
}

}  // namespace

ktl::result<ktl::ref<Task>> start_prepared_user_task(const char* name, kernel::mm::vm_aspace* aspace, uintptr_t entry,
                                                     uintptr_t stack_pointer,
                                                     ktl::ref<kernel::obj::Channel>* parent_end_out,
                                                     ktl::ref<TaskFactory> factory, ktl::ref<obj::EntitlementSet> set) {
    using namespace kernel::obj;
    auto task = ktl::make_ref<Task>(ktl::move(set));
    if (!task || !task->entitlements()) {
        delete aspace;
        return ktl::err(ktl::errc::oom);
    }
    if (factory) { task->set_boot_factory(factory->id()); }
    task->set_owned_name(name);
    task->set_aspace(aspace);
    auto fail = [&](ktl::errc error) -> ktl::result<ktl::ref<Task>> {
        task->set_aspace(nullptr);
        delete aspace;
        return ktl::err(error);
    };

    ktl::ref<kernel::obj::Object> task_object = task;
    auto owner = kernel_task()->handles().insert(task_object, RIGHT_READ | RIGHT_WRITE | RIGHT_DUPLICATE | RIGHT_WAIT);
    if (owner.is_err()) { return fail(owner.unwrap_err()); }
    task->set_owner_handle(owner.unwrap());

    // Everything below unwinds through here. Dropping the mailbox and clearing the table is what
    // releases the bootstrap escrow: the child endpoint dies with the table, the parent end with
    // the mailbox, and the pair's destruction closes the kernel-table entries the message carried
    // -- including the reference that would otherwise pin the task itself.
    auto fail_wired = [&](ktl::errc error) -> ktl::result<ktl::ref<Task>> {
        task->set_mailbox({});
        task->handles().clear();
        unregister_task(task->id());
        (void)kernel_task()->handles().close(task->owner_handle());
        return fail(error);
    };

    // The single insert into the fresh table IS the ABI: a first-generation slot 0 is what
    // abi::syscall::BOOTSTRAP_HANDLE promises the initial thread.
    auto pair_created = Channel::create();
    if (pair_created.is_err()) { return fail_wired(pair_created.unwrap_err()); }
    auto pair      = pair_created.unwrap();
    auto child_end = task->handles().insert(pair.second, Channel::DEFAULT_RIGHTS);
    if (child_end.is_err()) { return fail_wired(child_end.unwrap_err()); }
    assert(pack_handle(child_end.unwrap()) == ::abi::syscall::BOOTSTRAP_HANDLE, "bootstrap endpoint not at slot 0");
    // The parent end stays local until the task is irreversibly launched; who keeps it is decided
    // at the end, once nothing can still unwind. fail_wired paths drop it with this frame, which
    // closes the pair exactly as before.

    register_task(task);
    task->set_state(task_state::RUNNING);

    auto created = thread_create_in(task, task->name(), user_thread_entry, reinterpret_cast<void*>(entry));
    if (created.is_err()) { return fail_wired(created.unwrap_err()); }
    auto thread = created.unwrap();
    thread->set_user_stack_pointer(stack_pointer);

    // The bootstrap message is queued while the thread cannot yet run, so the payload can never
    // observe missing self-handles -- the ordering the old slots-0-and-1 scheme kept safe by
    // holding interrupts off across spawn. The handles ride as owned escrow entries; the cycle
    // (task table -> endpoint -> queued message -> task) is broken by teardown_user_task, which
    // clears the table and drops the mailbox explicitly rather than waiting on refcounts.
    auto thread_factory = ktl::make_ref<ThreadFactory>(task->id());
    auto message        = MessageBuffer::create(0);
    bool endowed        = message.is_ok() && static_cast<bool>(thread_factory);
    if (endowed) {
        auto boot = message.unwrap();
        endowed   = escrow_into(boot, task, RIGHT_READ | RIGHT_WRITE) &&
                    escrow_into(boot, thread, RIGHT_READ | RIGHT_WAIT) &&
                    escrow_into(boot, thread_factory, RIGHT_WRITE | RIGHT_DUPLICATE);
        if (endowed && factory) {
            if (!parent_end_out) { factory->enable_registry_for(task->id()); }
            endowed = escrow_into(boot, factory, RIGHT_WRITE | RIGHT_DUPLICATE);
        }
        if (endowed) { endowed = pair.first->write(ktl::move(boot)).is_ok(); }
    }
    if (!endowed) {
        thread_discard(thread);
        return fail_wired(ktl::errc::oom);
    }

    // Ownership of the parent end settles before the thread can run: once the child is on the
    // queue it may run to completion (and teardown) at any preemption, and nothing may touch the
    // pair after that. An enqueue failure below unwinds either owner the same way -- the kernel
    // path through fail_wired's set_mailbox({}), the out-param path when the caller drops the ref
    // its failed spawn returned with.
    if (parent_end_out != nullptr) {
        *parent_end_out = ktl::move(pair.first);
    } else {
        task->set_mailbox(ktl::move(pair.first));
    }

    auto queued = thread_enqueue(thread);
    if (queued.is_err()) { return fail_wired(queued.unwrap_err()); }

    if (lifecycle_log_enabled()) { g_log.debug("task: created '{0}' id={1}", name, task->id()); }
    return ktl::result<ktl::ref<Task>>::ok(ktl::move(task));
}

ktl::result<kernel::obj::HandleId> start_user_thread(ktl::ref<Task> task, uintptr_t entry, uintptr_t stack) {
    using namespace kernel::obj;
    if (!task->aspace() || !valid_user_start(*task->aspace(), entry, stack)) {
        return ktl::err(ktl::errc::invalid_operation);
    }
    auto made = thread_create_in(task, task->name(), user_thread_entry, reinterpret_cast<void*>(entry));
    if (made.is_err()) { return ktl::err(made.unwrap_err()); }
    auto thread = made.unwrap();
    thread->set_user_stack_pointer(stack);
    auto handle = task->handles().insert(thread, RIGHT_READ | RIGHT_WAIT);
    if (handle.is_err()) {
        thread_discard(thread);
        return ktl::err(handle.unwrap_err());
    }
    auto queued = thread_enqueue(thread);
    if (queued.is_err()) {
        (void)task->handles().close(handle.unwrap());
        return ktl::err(queued.unwrap_err());
    }
    return ktl::result<HandleId>::ok(handle.unwrap());
}

void ConsoleStreams::refresh_foreground() {
    // Each direction has one writer and carries whole words, including across a ring wrap.
    static_assert(obj::Socket::BUFFER_BYTES % sizeof(foreground) == 0);
    while (control) {
        uint64_t generation;
        auto read = control->read(&generation, sizeof(generation));
        if (read.is_err() && read.unwrap_err() == ktl::errc::would_block) { return; }
        if (read.is_err() || read.unwrap() != sizeof(generation)) {
            control.reset();
            foreground = 0;
            return;
        }
        foreground = generation;
    }
}

bool ConsoleStreams::route_input(char c) {
    if (c == 3) {
        refresh_foreground();
        if (foreground) {
            auto sent = control->write(&foreground, sizeof(foreground));
            return sent.is_ok() && sent.unwrap() == sizeof(foreground);
        }
    }
    return input && input->write(&c, 1).is_ok();
}

ktl::result<void> endow_initrd(const ktl::ref<Task>& task, ConsoleStreams* console) {
    using namespace kernel::obj;
    const auto* module    = kernel::boot::find_module("initrd");
    constexpr size_t PAGE = KERNEL_MINIMUM_PAGE_SIZE;
    if (!task || module == nullptr || module->data == nullptr || module->size == 0 ||
        module->size > SIZE_MAX - (PAGE - 1)) {
        return ktl::err(ktl::errc::invalid_operation);
    }
    uintptr_t phys = kernel::mm::direct_map_physical(module->data).value();
    size_t rounded = (module->size + PAGE - 1) & ~(PAGE - 1);
    if ((phys & (PAGE - 1)) != 0 || phys > UINTPTR_MAX - rounded) { return ktl::err(ktl::errc::invalid_operation); }
    auto image = kernel::mm::create_wired_vmo(phys, rounded / PAGE);
    if (!image) { return ktl::err(ktl::errc::oom); }
    image->set_name("initrd");

    auto created = MessageBuffer::create(sizeof(abi_message_header) + sizeof(abi_image_payload));
    if (created.is_err()) { return ktl::err(created.unwrap_err()); }
    auto mail = created.unwrap();
    abi_message_header header{::abi::message::COORD_OP_INITRD, 0, 0};
    abi_image_payload payload{module->size};
    __builtin_memcpy(mail.data(), &header, sizeof(header));
    __builtin_memcpy(mail.data() + sizeof(header), &payload, sizeof(payload));
    if (!escrow_into(mail, image, RIGHT_READ)) { return ktl::err(ktl::errc::oom); }

    ConsoleStreams local;
    MessageBuffer terminal;
    if (console) {
        // INITRD already occupies all four handle slots. Prepare both messages before sending.
        auto frame = MessageBuffer::create(sizeof(abi_message_header));
        if (frame.is_err()) { return ktl::err(frame.unwrap_err()); }
        terminal = frame.unwrap();
        const abi_message_header control{::abi::message::COORD_OP_TERMINAL, 0, 0};
        __builtin_memcpy(terminal.data(), &control, sizeof(control));

        auto attach = [](MessageBuffer& message, ktl::ref<Socket>& end, Rights access) {
            auto created_pair = Socket::create();
            if (created_pair.is_err()) { return false; }
            auto pair = created_pair.unwrap();
            end       = ktl::move(pair.first);
            return escrow_into(message, ktl::move(pair.second), access | RIGHT_WAIT);
        };
        if (!attach(mail, local.input, RIGHT_READ | RIGHT_DUPLICATE) ||
            !attach(mail, local.output, RIGHT_WRITE | RIGHT_DUPLICATE) ||
            !attach(mail, local.error, RIGHT_WRITE | RIGHT_DUPLICATE) ||
            !attach(terminal, local.control, RIGHT_READ | RIGHT_WRITE)) {
            return ktl::err(ktl::errc::oom);
        }
    }

    // Hold a local endpoint ref: the enqueued coordinator can die and clear Task::mailbox.
    auto mailbox = task->mailbox();
    if (!mailbox) { return ktl::err(ktl::errc::peer_closed); }
    auto sent = mailbox->write(ktl::move(mail));
    if (sent.is_err()) { return ktl::err(sent.unwrap_err()); }
    if (!console) { return ktl::result<void>::ok(); }
    auto delivered = mailbox->write(ktl::move(terminal));
    if (delivered.is_ok()) { *console = ktl::move(local); }
    return delivered;
}

ktl::result<void> task_kill(const ktl::ref<Task>& task) {
    if (!task) { return ktl::err(ktl::errc::invalid_operation); }
    return task->stop_threads(::abi::syscall::TASK_EXIT_KILLED, 0);
}

ktl::result<void> Task::stop_threads(uint32_t cause, uint32_t status) {
    if (this == kernel_task().get()) { return ktl::err(ktl::errc::invalid_operation); }
    // Every user thread reserves an IPC slot before admission. Exit cannot depend on a heap allocation.
    ktl::static_vector<ktl::ref<Thread>, IPC_BUFFER_MAX_SLOTS> threads;
    {
        kernel::synchronization::lock_guard guard(m_lock);
        if (m_state == task_state::TERMINATED) { return ktl::result<void>::ok(); }
        m_accept_threads = false;
        for (const auto& thread : m_threads) {
            ensure(threads.push_back(thread), "task: more user threads than IPC slots");
        }
    }

    bool any_live = false;
    bool recorded = false;
    {
        sched_guard guard(g_sched_lock);
        for (const auto& thread : threads) {
            if (thread->state() == thread_state::DEAD) { continue; }
            // A kill racing the reaper must not rewrite a task whose last thread already left.
            if (!any_live) {
                recorded = record_first_exit(cause, status);
                any_live = true;
            }
            thread->set_killed();
            if (thread->state() != thread_state::BLOCKED) { continue; }
            // Parked on a wait queue: claim resolves the race against ordinary wakers under the
            // queue's own lock, exactly as the timed-wait expiry scan does. Not parked and not
            // sleeping means the thread is between a wake and its next run; it will observe the mark.
            if (auto* queue = thread->parked_queue()) {
                ktl::ref<Thread> woken = queue->claim(thread->parked_node());
                if (woken) { make_ready_locked(ktl::move(woken)); }
            } else {
                (void)wake_sleeper(thread.get());
            }
        }
    }

    if (recorded && cause == ::abi::syscall::TASK_EXIT_KILLED && lifecycle_log_enabled()) {
        g_log.debug("task: killed id={0}", id());
    }
    return ktl::result<void>::ok();
}

void teardown_user_task(ktl::ref<Task> task) {
    task->handles().clear();
    // Dropping the parent's end after the table means both endpoints are now gone, which frees
    // the pair's state and closes any handles still escrowed on its queues -- an undrained
    // bootstrap message is what releases the task's self-reference here.
    task->set_mailbox({});
    auto* aspace = task->aspace();
    if (aspace != nullptr) {
        if (kernel::mm::vm_aspace::active() == aspace) { kernel::mm::kernel_aspace().activate(); }
        task->set_aspace(nullptr);
        delete aspace;
    }
    unregister_task(task->id());
    auto owner = task->owner_handle();
    if (owner.is_valid()) { (void)kernel_task()->handles().close(owner); }
    // TERMINATED is the completion signal observers poll for, so it must be the last
    // teardown step; publishing it earlier exposes a half-torn-down task.
    task->set_state(task_state::TERMINATED);
    task->signal_set(Task::SIGNAL_TERMINATED);
    if (lifecycle_log_enabled()) { g_log.debug("task: torn down id={0}", task->id()); }
}

[[noreturn]] void terminate_current_user_task_from_fault(uint64_t cause, uint64_t detail, uintptr_t pc) {
    // Drop the references before exit_current abandons this stack.
    {
        auto thread      = current();
        const auto& task = thread->owner();
        assert(task && task.get() != kernel_task().get(), "user fault has no user task");
        g_log.error("task_fault task={0} thread={1} cause={2} detail=0x{3:x} pc=0x{4:p} action=terminate", task->id(),
                    thread->id(), cause, detail, pc);
        task->record_exit(::abi::syscall::TASK_EXIT_FAULTED, static_cast<uint32_t>(cause));
    }

    // exit_current() queues the thread and switches stacks. It may not run while fault_depth is
    // nonzero, so callers must fault_exit() before this handoff.
    kernel::synchronization::assert_blocking_allowed("user fault termination still in fault context");
    exit_current();
}

}  // namespace kernel::sched
