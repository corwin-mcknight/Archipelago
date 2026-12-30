#include <abi/message.h>
#include <elf/format.h>
#include <kernel/boot.h>
#include <kernel/log.h>
#include <kernel/mm/physmap.h>
#include <kernel/mm/vmo.h>
#include <kernel/obj/channel.h>
#include <kernel/obj/port.h>
#include <kernel/sched/scheduler.h>
#include <kernel/sched/task.h>
#include <kernel/sched/task_construction.h>
#include <kernel/sched/user_task.h>
#include <kernel/syscall.h>
#include <kernel/testing/spawn.h>
#include <kernel/testing/testing.h>
#include <kernel/testing/user_program.h>
#include <kernel/time.h>

#include <ktl/string_view>
#include <ktl/vector>

using namespace kernel::sched;

KTEST_MODULE("kernel/task");

// Native lifecycle fixture; the coordinator test below exercises userspace ELF loading.
constexpr uint32_t NATIVE_STATUS = 42;

// The native fixture creates one port per thread and never closes a handle.
static ktl::ref<kernel::obj::Port> parked_port(Task& task, uint32_t slot = 1) {
    using namespace kernel::obj;
    const HandleId id{slot, 0};
    KTEST_YIELD_UNTIL(task.handles().is_valid(id));
    KTEST_UNWRAP(port, task.handles().get<Port>(id));
    KTEST_YIELD_UNTIL(port->waiters().has_waiters());
    return port;
}

KTEST_CASE(user_task_worker_exit) {
    using namespace kernel::obj;
    using kernel::testing::UserProgram;
    UserProgram program;
    program.block_on_port();
    program.syscall(ABI_SYS_EXIT, NATIVE_STATUS);
    const auto leave = program.next_entry();
    program.syscall(ABI_SYS_THREAD_EXIT);
    const auto finish = program.next_entry();
    program.syscall(ABI_SYS_EXIT, 7);
    KTEST_UNWRAP(task, program.start("launcher"));
    auto blocked = parked_port(*task);

    // A worker can leave without affecting a blocked sibling or closing admission.
    KTEST_UNWRAP(worker_id, start_user_thread(task, leave, UserProgram::STACK_TOP - 1024));
    KTEST_UNWRAP(worker, task->handles().get<Thread>(worker_id));
    KTEST_YIELD_UNTIL(worker->signals() & Thread::SIGNAL_TERMINATED);
    KTEST_REQUIRE_TRUE(blocked->waiters().has_waiters());
    KTEST_REQUIRE_TRUE(task->state() == task_state::RUNNING);

    // As on TASK_BUILD_START, the launcher holds the only external task and mailbox handles.
    ktl::ref<Channel> mailbox;
    KTEST_UNWRAP(child, program.start("independent", &mailbox));
    auto child_port = parked_port(*child);
    KTEST_REQUIRE_TRUE(task->handles().insert(child, RIGHT_READ | RIGHT_WRITE | RIGHT_WAIT).is_ok());
    KTEST_REQUIRE_TRUE(task->handles().insert(ktl::move(mailbox), Channel::DEFAULT_RIGHTS).is_ok());

    auto& table = kernel_task()->handles();
    KTEST_UNWRAP(first, table.duplicate(task->owner_handle(), RIGHT_READ | RIGHT_WAIT));
    KTEST_UNWRAP(second, table.duplicate(task->owner_handle(), RIGHT_READ));
    KTEST_UNWRAP(waiter, table.duplicate(task->owner_handle(), RIGHT_WAIT));
    auto status = [](HandleId id) { return syscall_dispatch(ABI_SYS_TASK_STATUS, pack_handle(id), 0, 0, 0, 0, 0); };
    auto wait   = [](HandleId id) {
        return syscall_dispatch(ABI_SYS_OBJECT_WAIT, pack_handle(id), ABI_TASK_SIGNAL_TERMINATED, 500'000'000, 0, 0, 0);
    };
    KTEST_EXPECT_EQUAL(status(first), static_cast<uint64_t>(ktl::errc::would_block));
    KTEST_EXPECT_EQUAL(status(waiter), static_cast<uint64_t>(ktl::errc::rights_violation));
    KTEST_EXPECT_EQUAL(wait(second), static_cast<uint64_t>(ktl::errc::rights_violation));

    KTEST_REQUIRE_TRUE(start_user_thread(task, finish, UserProgram::STACK_TOP - 2048).is_ok());
    KTEST_EXPECT_EQUAL(wait(waiter), ABI_TASK_SIGNAL_TERMINATED);
    KTEST_EXPECT_FALSE(blocked->waiters().has_waiters());
    KTEST_REQUIRE_TRUE(task->state() == task_state::TERMINATED);
    KTEST_EXPECT_ALL(task->thread_count() == 0, task->handles().count() == 0, task->aspace() == nullptr);
    KTEST_EXPECT_EQUAL(wait(first), ABI_TASK_SIGNAL_TERMINATED);
    KTEST_EXPECT_EQUAL(status(first), uint64_t{7});
    KTEST_EXPECT_EQUAL(status(second), uint64_t{7});
    KTEST_EXPECT_EQUAL(status(first), uint64_t{7});
    KTEST_EXPECT_TRUE(table.close(first).is_ok());
    KTEST_EXPECT_TRUE(table.close(second).is_ok());
    KTEST_EXPECT_TRUE(table.close(waiter).is_ok());

    // The child can still create a worker after the launcher's handles close. Its initial
    // thread then exits with a different status while that worker is parked.
    KTEST_REQUIRE_TRUE(child_port->waiters().has_waiters());
    KTEST_UNWRAP(sibling, start_user_thread(child, UserProgram::BASE, UserProgram::STACK_TOP - 1024));
    auto worker_port = parked_port(*child, sibling.index + 1);
    KTEST_REQUIRE_TRUE(Port::bind(child_port, task, 0, Task::SIGNAL_TERMINATED).is_ok());
    KTEST_YIELD_UNTIL(child->signals() & Task::SIGNAL_TERMINATED);
    KTEST_EXPECT_FALSE(worker_port->waiters().has_waiters());
    KTEST_EXPECT_EQUAL(child->exit_code(), uint64_t{NATIVE_STATUS});
}

KTEST_CASE(user_task_competing_stop) {
    using namespace kernel::obj;
    // Hold a thread between admission and enqueue so both requests precede final teardown.
    auto compete = [](bool kill_first) {
        auto task = ktl::make_ref<Task>();
        KTEST_REQUIRE_TRUE(task);
        task->set_state(task_state::RUNNING);
        KTEST_UNWRAP(pending, thread_create_in(task, "in-flight", [](void*) {}, nullptr));
        auto& table = kernel_task()->handles();
        KTEST_UNWRAP(id, table.insert(task, RIGHT_READ | RIGHT_WRITE | RIGHT_WAIT));
        auto syscall = [&](uint64_t nr) { return syscall_dispatch(nr, pack_handle(id), 0, 0, 0, 0, 0); };
        auto kill    = [&] { KTEST_EXPECT_EQUAL(syscall(ABI_SYS_TASK_KILL), uint64_t{0}); };
        auto leave   = [&] { KTEST_EXPECT_TRUE(task->stop_threads(ABI_TASK_EXIT_EXITED, UINT32_MAX).is_ok()); };
        if (kill_first) {
            kill();
        } else {
            leave();
        }
        KTEST_EXPECT_TRUE(pending->killed());
        KTEST_EXPECT_ERR(task->add_thread(ktl::make_ref<Thread>(task)), ktl::errc::invalid_operation);
        if (kill_first) {
            leave();
        } else {
            kill();
        }
        KTEST_EXPECT_EQUAL(syscall(ABI_SYS_OBJECT_WAIT), uint64_t{0});
        KTEST_EXPECT_EQUAL(syscall(ABI_SYS_TASK_STATUS), static_cast<uint64_t>(ktl::errc::would_block));
        KTEST_REQUIRE_TRUE(thread_enqueue(pending).is_ok());
        KTEST_YIELD_UNTIL(task->signals() & Task::SIGNAL_TERMINATED);
        const uint64_t expected = kill_first ? ABI_TASK_EXIT_KILLED << 32 : UINT32_MAX;
        KTEST_EXPECT_EQUAL(syscall(ABI_SYS_TASK_STATUS), expected);
        kill();
        KTEST_EXPECT_EQUAL(syscall(ABI_SYS_TASK_STATUS), expected);
        KTEST_EXPECT_TRUE(table.close(id).is_ok());
    };
    compete(false);
    compete(true);
}

KTEST_CASE(user_task_lifecycle) {
    kernel::testing::UserProgram program;
    program.syscall(ABI_SYS_YIELD);
    program.syscall(ABI_SYS_YIELD);
    program.syscall(ABI_SYS_SLEEP, 250);
    program.syscall(ABI_SYS_EXIT, NATIVE_STATUS);
    KTEST_UNWRAP(task, program.start("utest"));
    KTEST_EXPECT_TRUE(task->state() == task_state::RUNNING);

    ktl::vector<ktl::ref<Thread>> threads;
    KTEST_REQUIRE_TRUE(task->snapshot_threads(threads));
    KTEST_REQUIRE_EQUAL(threads.size(), 1u);

    // The bootstrap ABI: a fresh table whose first-generation slot 0 holds a channel endpoint,
    // exactly as BOOTSTRAP_HANDLE promises, and the kernel holds the parent's end as the task's
    // mailbox. The native fixture sleeps before exiting so its bootstrap can be inspected here.
    // The coordinator test covers consuming it from userspace.
    {
        using namespace kernel::obj;
        KTEST_UNWRAP(bootstrap, task->handles().verify(HandleId{0, 0}, 0, type_ids::CHANNEL));
        KTEST_EXPECT_TRUE(bootstrap.rights == Channel::DEFAULT_RIGHTS);
        KTEST_REQUIRE_TRUE(task->mailbox());

        // Parent-to-task mail rides the same channel: a message queued here is readable on the
        // task's slot-0 endpoint. It is smaller than an envelope, so selftest's reply loop skips
        // it -- and an undrained or skipped message must die with the task, not outlive it.
        KTEST_UNWRAP(mail, MessageBuffer::create(5));
        __builtin_memcpy(mail.data(), "hello", 5);
        KTEST_EXPECT_TRUE(task->mailbox()->write(ktl::move(mail)).is_ok());
    }

    // Drive the dispatch pipeline through the real syscall entry from kernel context: this thread
    // belongs to task zero, so operations land on the kernel table, where the new task's owner
    // handle carries DUPLICATE -- the success path the self-handles deliberately cannot reach.
    // The keeper duplicate is taken now because teardown closes the owner handle itself: it is
    // how termination stays observable through a handle after the task is gone.
    uint64_t keeper = 0;
    {
        using namespace kernel::obj;
        auto owner      = task->owner_handle();
        uint64_t packed = pack_handle(owner);

        keeper = syscall_dispatch(kernel::syscall::SYS_HANDLE_DUPLICATE, packed, RIGHT_READ | RIGHT_WAIT, 0, 0, 0, 0);
        KTEST_REQUIRE_TRUE(static_cast<int64_t>(keeper) >= 0);

        uint64_t info = syscall_dispatch(kernel::syscall::SYS_OBJ_INFO, packed, 0, 0, 0, 0, 0);
        KTEST_EXPECT_ALL((info & 0xFFFFFFFF) == type_ids::TASK,
                         (info >> 32) == (RIGHT_READ | RIGHT_WRITE | RIGHT_DUPLICATE | RIGHT_WAIT));

        // Status is unreadable while the task lives: selftest runs well past this point.
        uint64_t early = syscall_dispatch(kernel::syscall::SYS_TASK_STATUS, packed, 0, 0, 0, 0, 0);
        KTEST_EXPECT_TRUE(early == static_cast<uint64_t>(ktl::errc::would_block));

        uint64_t rights = syscall_dispatch(kernel::syscall::SYS_OBJ_INFO, keeper, 0, 0, 0, 0, 0);
        KTEST_EXPECT_TRUE((rights >> 32) == (RIGHT_READ | RIGHT_WAIT));
    }

    for (int i = 0; i < 2000 && task->state() != task_state::TERMINATED; ++i) { sleep_ticks(1); }

    // On the failure path, say where selftest actually is before the assert kills the run: the
    // thread's state plus the scheduler's queue depths separate a lost sleeper wake, a stuck
    // reaper, and a thread that never exited.
    if (task->state() != task_state::TERMINATED) {
        auto s = stats_snapshot();
        g_log.warn("utest stuck: task_state={0} threads={1} runq={2} sleepers={3} zombies={4} reaped={5}",
                   static_cast<uint32_t>(task->state()), task->thread_count(), s.runq_depth, s.sleepers, s.zombies,
                   s.reaped);
        g_log.warn("utest stuck: thread id={0} state={1} wakes={2} sleeps={3} yields={4}", threads[0]->id(),
                   static_cast<uint32_t>(threads[0]->state()), threads[0]->stats().wakes, threads[0]->stats().sleeps,
                   threads[0]->stats().yields);
    }

    KTEST_REQUIRE_TRUE(task->state() == task_state::TERMINATED);
    KTEST_EXPECT_EQUAL(task->thread_count(), 0u);
    KTEST_EXPECT_TRUE(task->aspace() == nullptr);
    KTEST_EXPECT_TRUE(threads[0]->state() == thread_state::DEAD);
    KTEST_EXPECT_TRUE(threads[0]->stats().yields >= 2);

    // Termination is observable through the keeper handle: the TERMINATED signal is asserted (a
    // wait on it returns immediately), and status reports a clean run -- the native fixture returned its expected
    // status.
    {
        namespace sys = kernel::syscall;
        uint64_t sig  = syscall_dispatch(sys::SYS_OBJECT_WAIT, keeper, sys::TASK_SIGNAL_TERMINATED, 0, 0, 0, 0);
        KTEST_EXPECT_TRUE((sig & sys::TASK_SIGNAL_TERMINATED) != 0);
        uint64_t status = syscall_dispatch(sys::SYS_TASK_STATUS, keeper, 0, 0, 0, 0, 0);
        KTEST_EXPECT_ALL((status >> 32) == sys::TASK_EXIT_EXITED, (status & 0xFFFFFFFF) == NATIVE_STATUS);
        KTEST_EXPECT_TRUE(syscall_dispatch(sys::SYS_HANDLE_CLOSE, keeper, 0, 0, 0, 0, 0) == 0);
    }

    ktl::vector<ktl::ref<Task>> tasks;
    KTEST_REQUIRE_TRUE(snapshot_tasks(tasks));
    for (size_t i = 0; i < tasks.size(); ++i) { KTEST_EXPECT_TRUE(tasks[i]->id() != task->id()); }
}

namespace {

// The task named `name` from the global snapshot, or empty. Children of the coordinator are only
// reachable this way: the test holds no handle to them, by design.
ktl::ref<Task> find_task_named(ktl::string_view name) {
    ktl::vector<ktl::ref<Task>> tasks;
    if (!snapshot_tasks(tasks)) { return {}; }
    for (size_t i = 0; i < tasks.size(); ++i) {
        if (tasks[i]->name() != nullptr && ktl::string_view(tasks[i]->name()) == name) { return tasks[i]; }
    }
    return {};
}

}  // namespace

// The whole service layer, end to end, exactly as a normal boot runs it: the coordinator is
// launched with the opaque initrd endowed, spawns selftest and echo from it, echo registers its
// name, and selftest connects through the coordinator to check echo and the read-only file service.
// A zero selftest exit status proves both brokered paths ran.
// Killing the coordinator then orphans echo, whose event loop observes PEER_CLOSED and exits
// cleanly: the parent-death contract, demonstrated on a task the test never held a handle to.
KTEST_CASE(coordinator_boot) {
    namespace sys = kernel::syscall;
    KTEST_REQUIRE_EQUAL(kernel::boot::collect().module_count, size_t{2});
    KTEST_REQUIRE_TRUE(kernel::boot::find_module("init") != nullptr);
    KTEST_REQUIRE_TRUE(kernel::boot::find_module("initrd") != nullptr);
    KTEST_UNWRAP(coordinator, launch_coordinator());
    KTEST_EXPECT_TRUE(launch_coordinator().is_err());

    // The coordinator's children appear after userspace discovers them in the archive.
    ktl::ref<Task> selftest;
    ktl::ref<Task> echo;
    for (int i = 0; i < 2000 && (!selftest || !echo); ++i) {
        sleep_ticks(1);
        if (!selftest) { selftest = find_task_named("selftest"); }
        if (!echo) { echo = find_task_named("echo"); }
    }
    KTEST_REQUIRE_TRUE(selftest);
    KTEST_REQUIRE_TRUE(echo);

    auto loader = find_task_named("elf_loader");
    KTEST_REQUIRE_TRUE(loader);
    auto has_factory = [](const ktl::ref<Task>& task) {
        ktl::vector<kernel::obj::HandleInfo> handles;
        if (!task->handles().snapshot(handles)) { return true; }
        for (const auto& handle : handles) {
            if (handle.type_id == TaskFactory::TYPE_ID) { return true; }
        }
        return false;
    };
    auto executor = find_task_named("executor");
    KTEST_REQUIRE_TRUE(executor);
    KTEST_EXPECT_FALSE(has_factory(executor));
    KTEST_EXPECT_TRUE(has_factory(loader));
    KTEST_EXPECT_FALSE(has_factory(coordinator));
    KTEST_EXPECT_FALSE(has_factory(echo));

    // selftest runs the echo and file service checks and exits.
    for (int i = 0; i < 4000 && selftest->state() != task_state::TERMINATED; ++i) { sleep_ticks(1); }
    KTEST_REQUIRE_TRUE(selftest->state() == task_state::TERMINATED);
    KTEST_EXPECT_ALL(selftest->exit_code() >> 32 == sys::TASK_EXIT_EXITED, (selftest->exit_code() & 0xFFFFFFFF) == 0);

    // A malformed image must not poison the loader service. Queue a bad image followed by a
    // real executable; fresh worker threads must reject the former and complete the latter.
    auto mail_image = [&](ktl::ref<kernel::mm::vmo> image, uint64_t size, const char* name, size_t name_size) {
        using namespace kernel::obj;
        auto made = MessageBuffer::create(sizeof(abi_message_header) + sizeof(abi_image_payload) + name_size);
        if (made.is_err()) { return false; }
        auto mail = made.unwrap();
        abi_message_header header{ABI_COORD_OP_IMAGE, 0, 0};
        abi_image_payload payload{size};
        __builtin_memcpy(mail.data(), &header, sizeof(header));
        __builtin_memcpy(mail.data() + sizeof(header), &payload, sizeof(payload));
        __builtin_memcpy(mail.data() + sizeof(header) + sizeof(payload), name, name_size);
        auto escrow = kernel_task()->handles().insert(image, RIGHT_READ);
        if (escrow.is_err()) { return false; }
        if (!mail.attach_handle(escrow.unwrap())) {
            (void)kernel_task()->handles().close(escrow.unwrap());
            return false;
        }
        auto mailbox = coordinator->mailbox();
        return mailbox && mailbox->write(ktl::move(mail)).is_ok();
    };
    auto bad_image = kernel::mm::create_anonymous_vmo(1);
    KTEST_REQUIRE_TRUE(bad_image);
    KTEST_REQUIRE_TRUE(mail_image(bad_image, KERNEL_MINIMUM_PAGE_SIZE, "badimage", 8));
    // A tiny test-only ELF wraps native instructions. Its interpretation stays in the userspace
    // loader; this fixture needs neither a standalone boot module nor a kernel archive reader.
    kernel::testing::UserProgram program;
    program.syscall(ABI_SYS_SLEEP, 100);
    program.syscall(ABI_SYS_EXIT, 0);
    using namespace elf;
    Elf64_Ehdr eh{};
    __builtin_memcpy(eh.e_ident, ELF_MAGIC, sizeof(ELF_MAGIC));
    eh.e_ident[EI_CLASS]     = ELFCLASS64;
    eh.e_ident[EI_DATA]      = ELFDATA2LSB;
    eh.e_ident[EI_VERSION]   = EV_CURRENT;
    eh.e_type                = ET_EXEC;
    eh.e_machine             = EM_NATIVE;
    eh.e_version             = EV_CURRENT;
    eh.e_entry               = 0x400000;
    eh.e_phoff               = sizeof(eh);
    eh.e_ehsize              = sizeof(eh);
    eh.e_phentsize           = sizeof(Elf64_Phdr);
    eh.e_phnum               = 1;
    constexpr size_t CODE_AT = KERNEL_MINIMUM_PAGE_SIZE;
    Elf64_Phdr ph{PT_LOAD, PF_R | PF_X, CODE_AT, eh.e_entry, 0, program.size(), CODE_AT, CODE_AT};
    auto retry_image = kernel::mm::create_anonymous_vmo(2);
    KTEST_REQUIRE_TRUE(retry_image);
    KTEST_REQUIRE_TRUE(retry_image->commit(0, 2).is_ok());
    auto header_frame = retry_image->resident_frame(0);
    auto code_frame   = retry_image->resident_frame(1);
    KTEST_REQUIRE_TRUE(header_frame && code_frame);
    kernel::mm::copy_to_frame(*header_frame, 0, &eh, sizeof(eh));
    kernel::mm::copy_to_frame(*header_frame, sizeof(eh), &ph, sizeof(ph));
    kernel::mm::copy_to_frame(*code_frame, 0, program.data(), program.size());
    KTEST_REQUIRE_TRUE(mail_image(retry_image, CODE_AT + program.size(), "retrytest", 9));
    ktl::ref<Task> retry;
    for (int i = 0; i < 4000 && !retry; ++i) {
        sleep_ticks(1);
        retry = find_task_named("retrytest");
    }
    KTEST_REQUIRE_TRUE(retry);
    for (int i = 0; i < 4000 && retry->state() != task_state::TERMINATED; ++i) { sleep_ticks(1); }
    KTEST_REQUIRE_TRUE(retry->state() == task_state::TERMINATED);
    KTEST_EXPECT_EQUAL(retry->exit_code(), uint64_t{0});
    KTEST_EXPECT_FALSE(static_cast<bool>(find_task_named("badimage")));
    KTEST_EXPECT_TRUE(loader->state() == task_state::RUNNING);

    // Echo keeps serving until its parent dies. Kill the coordinator; echo observes the hangup
    // and exits of its own accord with a clean status.
    KTEST_EXPECT_TRUE(echo->state() == task_state::RUNNING);
    KTEST_REQUIRE_TRUE(task_kill(coordinator).is_ok());
    for (int i = 0; i < 2000 && echo->state() != task_state::TERMINATED; ++i) { sleep_ticks(1); }
    KTEST_REQUIRE_TRUE(coordinator->state() == task_state::TERMINATED);
    KTEST_REQUIRE_TRUE(echo->state() == task_state::TERMINATED);
    for (int i = 0; i < 2000 && loader->state() != task_state::TERMINATED; ++i) { sleep_ticks(1); }
    KTEST_REQUIRE_TRUE(loader->state() == task_state::TERMINATED);
    KTEST_EXPECT_TRUE(coordinator->exit_code() >> 32 == sys::TASK_EXIT_KILLED);
    KTEST_EXPECT_ALL(echo->exit_code() >> 32 == sys::TASK_EXIT_EXITED, (echo->exit_code() & 0xFFFFFFFF) == 0);
}

// The interactive record spans two frames. Wait for application output before
// inspecting the received handles, and keep input open so the shell stays live.
KTEST_CASE(userspace_shell_native_startup) {
    using namespace kernel::obj;
    ConsoleStreams streams;
    KTEST_UNWRAP(coordinator, launch_coordinator(&streams));
    for (int i = 0; i < 2000 && !(streams.output->signals() & Socket::SIGNAL_READABLE); ++i) { sleep_ticks(1); }
    KTEST_REQUIRE_TRUE(streams.output->signals() & Socket::SIGNAL_READABLE);
    auto shell = find_task_named("shell");
    KTEST_REQUIRE_TRUE(shell);
    ktl::vector<HandleInfo> handles;
    KTEST_REQUIRE_TRUE(shell->handles().snapshot(handles));
    size_t views = 0, directories = 0, inputs = 0, outputs = 0, controls = 0;
    for (const auto& handle : handles) {
        if (handle.type_id == ABI_TYPE_REGISTRY_VIEW) {
            ++views;
            KTEST_EXPECT_EQUAL(handle.rights, RIGHT_READ);
        } else if (handle.type_id == ABI_TYPE_CHANNEL) {
            ++directories;
        } else if (handle.type_id == ABI_TYPE_SOCKET) {
            if (handle.rights == (RIGHT_WAIT | RIGHT_READ | RIGHT_WRITE)) { ++controls; }
            if (handle.rights == (RIGHT_WAIT | RIGHT_DUPLICATE | RIGHT_READ)) { ++inputs; }
            if (handle.rights == (RIGHT_WAIT | RIGHT_DUPLICATE | RIGHT_WRITE)) { ++outputs; }
        }
    }
    KTEST_EXPECT_ALL(views == 1, directories == 1, inputs == 1, outputs == 2, controls == 1);
    streams.input.reset();
    for (int i = 0; i < 2000 && shell->state() != task_state::TERMINATED; ++i) { sleep_ticks(1); }
    KTEST_EXPECT_TRUE(shell->state() == task_state::TERMINATED);
    KTEST_EXPECT_TRUE(task_kill(coordinator).is_ok());
}

// Drive the shell over real socket ends. Buffered input must drain before EOF,
// and a command error must leave the next command and its output intact.
KTEST_CASE(userspace_shell_interactive) {
    ConsoleStreams streams;
    KTEST_UNWRAP(coordinator, launch_coordinator(&streams));
    constexpr char commands[] =
        "ls\rls /boot/bin\r\ncat /boot/missing\rwrite /note first line\r"
        "append /note second line\rcat /notx\be\r";
    auto wrote = streams.input->write(commands, sizeof(commands) - 1);
    KTEST_REQUIRE_TRUE(wrote.is_ok());
    KTEST_REQUIRE_EQUAL(wrote.unwrap(), sizeof(commands) - 1);
    streams.input.reset();

    using kernel::obj::Socket;
    for (int i = 0; i < 2000 && !(streams.output->signals() & Socket::SIGNAL_PEER_CLOSED); ++i) { sleep_ticks(1); }
    KTEST_EXPECT_TRUE(streams.output->signals() & Socket::SIGNAL_PEER_CLOSED);
    char bytes[1024];
    auto out = streams.output->read(bytes, sizeof(bytes));
    KTEST_REQUIRE_TRUE(out.is_ok());
    ktl::string_view text(bytes, out.unwrap());
    KTEST_EXPECT_TRUE(text.starts_with("Archipelago userspace shell."));
    const char* expected[] = {"archipelago> ls\nboot/\narchipelago> ls /boot/bin\n", "shell.elf\n",
                              "cat /boot/missing\nshell: not found\narchipelago> write",
                              "first line\nsecond line\narchipelago> "};
    for (const auto needle : expected) {
        bool found = false;
        for (size_t i = 0; i < text.size() && !found; ++i) { found = text.substr(i).starts_with(needle); }
        KTEST_EXPECT_TRUE(found);
    }
    KTEST_EXPECT_TRUE(task_kill(coordinator).is_ok());
}

// Route typed bytes through the same control state as the UART relay. Only
// the foreground task receives the interrupt, and ordinary input stays queued.
KTEST_CASE(userspace_shell_interrupt) {
    using kernel::obj::Socket;
    ConsoleStreams streams;
    KTEST_UNWRAP(coordinator, launch_coordinator(&streams));
    KTEST_REQUIRE_TRUE(streams.control);
    auto type = [&](const char* line) {
        for (; *line; ++line) {
            if (!streams.route_input(*line)) { return false; }
        }
        return true;
    };
    auto marker = [&](ktl::string_view expected) {
        for (int i = 0; i < 2000 && !(streams.error->signals() & Socket::SIGNAL_READABLE); ++i) { sleep_ticks(1); }
        char data[32];
        auto result = streams.error->read(data, sizeof(data));
        return result.is_ok() && ktl::string_view(data, result.unwrap()) == expected;
    };
    // Ctrl-C at the editor clears a partial line. It must not stop the next child.
    KTEST_REQUIRE_TRUE(type("bad\003/boot/tests/foreground spin\r"));
    KTEST_REQUIRE_TRUE(marker("spinning\n"));
    auto child = find_task_named("app:foreground");
    auto echo  = find_task_named("echo");
    KTEST_REQUIRE_TRUE(child && echo);
    streams.refresh_foreground();
    const auto old = streams.foreground;
    KTEST_REQUIRE_TRUE(old);
    KTEST_REQUIRE_TRUE(type("pwd\r/boot/tests/foreground wait\r"));
    KTEST_REQUIRE_TRUE(streams.route_input(3));
    KTEST_REQUIRE_TRUE(marker("ready\n"));
    KTEST_EXPECT_TRUE(child->state() == task_state::TERMINATED);
    KTEST_EXPECT_EQUAL(child->exit_code() >> 32, ABI_TASK_EXIT_KILLED);
    KTEST_EXPECT_TRUE(echo->state() == task_state::RUNNING);
    streams.refresh_foreground();
    KTEST_REQUIRE_TRUE(streams.foreground && streams.foreground != old);
    // A second notification from the old launch arrives while the new child waits.
    KTEST_UNWRAP(sent, streams.control->write(&old, sizeof(old)));
    KTEST_REQUIRE_EQUAL(sent, sizeof(old));
    KTEST_REQUIRE_TRUE(type("xpwd\r"));
    streams.input.reset();
    for (int i = 0; i < 3000 && !(streams.output->signals() & Socket::SIGNAL_PEER_CLOSED); ++i) { sleep_ticks(1); }
    KTEST_REQUIRE_TRUE(streams.output->signals() & Socket::SIGNAL_PEER_CLOSED);
    char output[1024];
    KTEST_UNWRAP(size, streams.output->read(output, sizeof(output)));
    constexpr char expected[] =
        "^C\narchipelago> /boot/tests/foreground spin\nshell: program stopped\n"
        "archipelago> pwd\n/\narchipelago> /boot/tests/foreground wait\nfinished\n"
        "shell: program exited 37\narchipelago> pwd\n/\narchipelago> \n";
    KTEST_EXPECT_TRUE(size >= sizeof(expected) - 1 &&
                      ktl::string_view(output, size).substr(size - (sizeof(expected) - 1)) == expected);
    KTEST_EXPECT_TRUE(echo->state() == task_state::RUNNING);
    KTEST_EXPECT_TRUE(task_kill(coordinator).is_ok());
}

// The app reports its last operation immediately before returning. Either
// side can win the race, but the next foreground command must always finish.
KTEST_CASE(userspace_shell_interrupt_exit_race) {
    using kernel::obj::Socket;
    ConsoleStreams streams;
    KTEST_UNWRAP(coordinator, launch_coordinator(&streams));
    constexpr size_t attempts = 6;
    constexpr char command[]  = "/boot/tests/foreground race\r";
    for (size_t n = 0; n < attempts; ++n) {
        KTEST_UNWRAP(written, streams.input->write(command, sizeof(command) - 1));
        KTEST_REQUIRE_EQUAL(written, sizeof(command) - 1);
        for (int i = 0; i < 2000 && !(streams.error->signals() & Socket::SIGNAL_READABLE); ++i) { sleep_ticks(1); }
        char bytes[16];
        KTEST_UNWRAP(read, streams.error->read(bytes, sizeof(bytes)));
        KTEST_REQUIRE_TRUE(ktl::string_view(bytes, read) == "exiting\n");
        KTEST_REQUIRE_TRUE(streams.route_input(3));
        KTEST_UNWRAP(next, streams.input->write("pwd\r", 4));
        KTEST_REQUIRE_EQUAL(next, 4u);
    }
    streams.input.reset();
    for (int i = 0; i < 2000 && !(streams.output->signals() & Socket::SIGNAL_PEER_CLOSED); ++i) { sleep_ticks(1); }
    KTEST_REQUIRE_TRUE(streams.output->signals() & Socket::SIGNAL_PEER_CLOSED);
    char bytes[1024];
    KTEST_UNWRAP(size, streams.output->read(bytes, sizeof(bytes)));
    ktl::string_view output(bytes, size);
    size_t completed = 0;
    for (size_t i = 0; i < size; ++i) {
        if (output.substr(i).starts_with("archipelago> pwd\n/\n")) { ++completed; }
    }
    KTEST_EXPECT_EQUAL(completed, attempts);
    KTEST_EXPECT_TRUE(task_kill(coordinator).is_ok());
}

KTEST_CASE(userspace_shell_directory) {
    using kernel::obj::Socket;
    ConsoleStreams streams;
    KTEST_UNWRAP(coordinator, launch_coordinator(&streams));
    constexpr char commands[] =
        "cd /boot/data\rpwd\rls\rcat file_service.txt\rcd ..\rcd hello.txt\rcd missing\rpwd\r"
        "cd ./bin//\r/boot/bin/pwd\r./pwd\rcd ../../..\rwrite note first\rcd note\rwrite child second\r"
        "append child third\rcat child\rcd\rcat note/child\rexit\r";
    KTEST_UNWRAP(sent, streams.input->write(commands, sizeof(commands) - 1));
    KTEST_REQUIRE_EQUAL(sent, sizeof(commands) - 1);
    streams.input.reset();
    for (int i = 0; i < 3000 && !(streams.output->signals() & Socket::SIGNAL_PEER_CLOSED); ++i) { sleep_ticks(1); }
    KTEST_REQUIRE_TRUE(streams.output->signals() & Socket::SIGNAL_PEER_CLOSED);
    char output[1024];
    KTEST_UNWRAP(size, streams.output->read(output, sizeof(output)));
    ktl::string_view text(output, size);
    constexpr char expected[] =
        "archipelago> cd /boot/data\narchipelago> pwd\n/boot/data\n"
        "archipelago> ls\nfile_service.txt\narchipelago> cat file_service.txt\nArchipelago file service\n"
        "archipelago> cd ..\narchipelago> cd hello.txt\nshell: wrong file type\n"
        "archipelago> cd missing\nshell: not found\narchipelago> pwd\n/boot\n"
        "archipelago> cd ./bin//\narchipelago> /boot/bin/pwd\n/boot/bin\narchipelago> ./pwd\n/boot/bin\n"
        "archipelago> cd ../../..\narchipelago> write note first\narchipelago> cd note\n"
        "archipelago> write child second\narchipelago> append child third\narchipelago> cat child\nsecond\nthird\n"
        "archipelago> cd\narchipelago> cat note/child\nsecond\nthird\narchipelago> exit\n";
    KTEST_EXPECT_TRUE(text.size() >= sizeof(expected) - 1 &&
                      text.substr(text.size() - (sizeof(expected) - 1)) == expected);
    KTEST_EXPECT_TRUE(task_kill(coordinator).is_ok());
}

// Check prompt recovery and stream routing after application and launch failures.
KTEST_CASE(userspace_shell_foreground) {
    using kernel::obj::Socket;
    ConsoleStreams streams;
    KTEST_UNWRAP(coordinator, launch_coordinator(&streams));
    constexpr char commands[] =
        "pwd\rpwd extra\rmissing\r/boot/hello.txt\r"
        "/boot/tests/unavailable\r/boot/tests/denied\r/boot/tests/foreground arguments first second\r"
        "/boot/tests/foreground fault\r/boot/bin/pwd\rexit\r";
    auto wrote = streams.input->write(commands, sizeof(commands) - 1);
    KTEST_REQUIRE_TRUE(wrote.is_ok());
    KTEST_REQUIRE_EQUAL(wrote.unwrap(), sizeof(commands) - 1);
    streams.input.reset();
    for (int i = 0; i < 3000 && !(streams.output->signals() & Socket::SIGNAL_PEER_CLOSED); ++i) { sleep_ticks(1); }
    KTEST_REQUIRE_TRUE(streams.output->signals() & Socket::SIGNAL_PEER_CLOSED);
    char bytes[1024];
    auto out = streams.output->read(bytes, sizeof(bytes));
    KTEST_REQUIRE_TRUE(out.is_ok());
    ktl::string_view text(bytes, out.unwrap());
    constexpr char expected[] =
        "archipelago> pwd\n/\narchipelago> pwd extra\nshell: program exited 1\n"
        "archipelago> missing\nshell: executable not found\n"
        "archipelago> /boot/hello.txt\nshell: invalid executable\n"
        "archipelago> /boot/tests/unavailable\nshell: missing service\n"
        "archipelago> /boot/tests/denied\nshell: launch denied\n"
        "archipelago> /boot/tests/foreground arguments first second\narguments ok\n"
        "archipelago> /boot/tests/foreground fault\nshell: program faulted\n"
        "archipelago> /boot/bin/pwd\n/\narchipelago> exit\n";
    KTEST_EXPECT_TRUE(text.size() >= sizeof(expected) - 1 &&
                      text.substr(text.size() - (sizeof(expected) - 1)) == expected);
    auto diagnostic = streams.error->read(bytes, sizeof(bytes));
    KTEST_REQUIRE_TRUE(diagnostic.is_ok());
    KTEST_EXPECT_TRUE(ktl::string_view(bytes, diagnostic.unwrap()) == "pwd: expected no arguments\n");
    KTEST_EXPECT_FALSE(find_task_named("app:pwd"));
    KTEST_EXPECT_TRUE(task_kill(coordinator).is_ok());
}

// Run more commands than the namespace daemon has endpoint slots. Each RUN
// must return its temporary directory and loader resources for the next one.
KTEST_CASE(userspace_shell_repeated_launch) {
    using kernel::obj::Socket;
    ConsoleStreams streams;
    KTEST_UNWRAP(coordinator, launch_coordinator(&streams));
    constexpr size_t commands = 72;
    constexpr char input[]    = "pwd\r";
    for (size_t i = 0; i < commands; ++i) {
        KTEST_UNWRAP(written, streams.input->write(input, sizeof(input) - 1));
        KTEST_REQUIRE_EQUAL(written, sizeof(input) - 1);
    }
    streams.input.reset();
    for (int i = 0; i < 6000 && !(streams.output->signals() & Socket::SIGNAL_PEER_CLOSED); ++i) { sleep_ticks(1); }
    KTEST_REQUIRE_TRUE(streams.output->signals() & Socket::SIGNAL_PEER_CLOSED);
    char output[1536];
    KTEST_UNWRAP(size, streams.output->read(output, sizeof(output)));
    ktl::string_view text(output, size);
    size_t completed = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        if (text.substr(i).starts_with("archipelago> pwd\n/\n")) { ++completed; }
    }
    KTEST_EXPECT_EQUAL(completed, commands);
    KTEST_EXPECT_TRUE(task_kill(coordinator).is_ok());
}

// Alter only a unique fixture string in this guest's copy of the archive.
// The installed image stays intact and ELF/manifest decoding stays in userspace.
KTEST_CASE(userspace_application_invalid_manifest) {
    using kernel::obj::Socket;
    auto* module = kernel::boot::find_module("initrd");
    KTEST_REQUIRE_TRUE(module && module->data);
    auto* archive = const_cast<char*>(static_cast<const char*>(module->data));
    ktl::string_view bytes(archive, module->size);
    size_t replaced = 0;
    for (size_t i = 0; i < bytes.size(); ++i) {
        if (bytes[i] == 'F' && bytes.substr(i).starts_with("Foreground fixture")) {
            archive[i] = '\0';
            ++replaced;
        }
    }
    KTEST_REQUIRE_EQUAL(replaced, 1u);
    ConsoleStreams streams;
    KTEST_UNWRAP(coordinator, launch_coordinator(&streams));
    constexpr char command[] = "/boot/tests/foreground\rpwd\rexit\r";
    KTEST_UNWRAP(written, streams.input->write(command, sizeof(command) - 1));
    KTEST_REQUIRE_EQUAL(written, sizeof(command) - 1);
    streams.input.reset();
    for (int i = 0; i < 2000 && !(streams.output->signals() & Socket::SIGNAL_PEER_CLOSED); ++i) { sleep_ticks(1); }
    KTEST_REQUIRE_TRUE(streams.output->signals() & Socket::SIGNAL_PEER_CLOSED);
    char output[512];
    KTEST_UNWRAP(count, streams.output->read(output, sizeof(output)));
    constexpr char suffix[] = "shell: invalid manifest\narchipelago> pwd\n/\narchipelago> exit\n";
    KTEST_EXPECT_TRUE(count >= sizeof(suffix) - 1 &&
                      ktl::string_view(output, count).substr(count - (sizeof(suffix) - 1)) == suffix);
    KTEST_EXPECT_TRUE(task_kill(coordinator).is_ok());
}

// Wait for the application's own ready marker, then release it only after both
// the shell and the executor are gone. Its stream ends and task remain usable.
KTEST_CASE(userspace_application_outlives_launcher) {
    using kernel::obj::Socket;
    ConsoleStreams streams;
    KTEST_UNWRAP(coordinator, launch_coordinator(&streams));
    constexpr char command[] = "/boot/tests/foreground wait\r";
    KTEST_UNWRAP(written, streams.input->write(command, sizeof(command) - 1));
    KTEST_REQUIRE_EQUAL(written, sizeof(command) - 1);
    for (int i = 0; i < 2000 && !(streams.error->signals() & Socket::SIGNAL_READABLE); ++i) { sleep_ticks(1); }
    char bytes[512];
    KTEST_UNWRAP(ready, streams.error->read(bytes, sizeof(bytes)));
    KTEST_REQUIRE_TRUE(ktl::string_view(bytes, ready) == "ready\n");
    auto child = find_task_named("app:foreground");
    KTEST_REQUIRE_TRUE(child);
    const char* owners[] = {"shell", "executor"};
    for (auto name : owners) {
        auto owner = find_task_named(name);
        KTEST_REQUIRE_TRUE(owner);
        KTEST_REQUIRE_TRUE(task_kill(owner).is_ok());
        for (int i = 0; i < 2000 && owner->state() != task_state::TERMINATED; ++i) { sleep_ticks(1); }
        KTEST_REQUIRE_TRUE(owner->state() == task_state::TERMINATED);
    }
    KTEST_REQUIRE_TRUE(child->state() == task_state::RUNNING);
    KTEST_UNWRAP(released, streams.input->write("x", 1));
    KTEST_REQUIRE_EQUAL(released, 1u);
    for (int i = 0; i < 2000 && child->state() != task_state::TERMINATED; ++i) { sleep_ticks(1); }
    KTEST_REQUIRE_TRUE(child->state() == task_state::TERMINATED);
    KTEST_EXPECT_EQUAL(child->exit_code(), uint64_t{37});
    KTEST_UNWRAP(output, streams.output->read(bytes, sizeof(bytes)));
    constexpr char suffix[] = "finished\n";
    KTEST_EXPECT_TRUE(output >= sizeof(suffix) - 1 &&
                      ktl::string_view(bytes, output).substr(output - (sizeof(suffix) - 1)) == suffix);
    KTEST_EXPECT_TRUE(task_kill(coordinator).is_ok());
}

// Observe real command output without making the kernel parse the archive or ELF.
// Other boot clients can log between any two shell lines.
KTEST_CASE(userspace_shell_batch) {
    auto cursor   = g_log.for_each(0, [](const kernel::log_message*) {});
    auto launched = launch_coordinator();
    KTEST_REQUIRE_TRUE(launched.is_ok());
    auto coordinator                      = launched.unwrap();
    constexpr ktl::string_view expected[] = {"shell: reading /boot/etc/shell.rc",
                                             "shell.elf",
                                             "shell: not found",
                                             "/",
                                             "/boot/data",
                                             "Archipelago file service",
                                             "shell: batch complete"};
    constexpr size_t count                = sizeof(expected) / sizeof(expected[0]);
    size_t seen                           = 0;
    for (int i = 0; i < 500 && seen < count; ++i) {
        sleep_ticks(1);
        cursor = g_log.for_each(cursor, [&](const kernel::log_message* message) {
            const ktl::string_view line(message->text.c_str());
            if (seen < count && line.starts_with("user: ") && line.substr(6) == expected[seen]) { ++seen; }
        });
    }
    KTEST_EXPECT_EQUAL(seen, count);
    KTEST_EXPECT_TRUE(task_kill(coordinator).is_ok());
}

// Corrupt opaque boot bytes without teaching the kernel their format. Init must reject the
// archive before starting even a short-lived bootstrap task, then release its archive mapping.
KTEST_CASE(coordinator_rejects_corrupt_initrd) {
    namespace sys      = kernel::syscall;
    const auto* module = kernel::boot::find_module("initrd");
    KTEST_REQUIRE_TRUE(module != nullptr && module->data != nullptr && module->size != 0);
    auto* bytes            = const_cast<uint8_t*>(static_cast<const uint8_t*>(module->data));
    const uint8_t original = bytes[0];
    const uint64_t before  = stats_snapshot().spawned;
    bytes[0]               = static_cast<uint8_t>(original ^ 0x80);

    auto launched          = launch_coordinator();
    if (launched.is_err()) {
        bytes[0] = original;
        KTEST_REQUIRE_TRUE(launched.is_ok());
    }
    auto coordinator = launched.unwrap();
    for (int i = 0; i < 2000 && coordinator->state() != task_state::TERMINATED; ++i) { sleep_ticks(1); }
    const bool exited         = coordinator->state() == task_state::TERMINATED;
    ktl::ref<Task> children[] = {find_task_named("elf_loader"), find_task_named("echo"), find_task_named("selftest")};
    if (!exited) {
        (void)task_kill(coordinator);
        for (int i = 0; i < 2000 && coordinator->state() != task_state::TERMINATED; ++i) { sleep_ticks(1); }
    }
    for (auto& child : children) {
        if (child) { (void)task_kill(child); }
    }
    if (coordinator->state() != task_state::TERMINATED) {
        // Even timeout cleanup failed. Keep the damaged byte intact instead of racing a live
        // archive reader; the failed test's isolated QEMU instance will be discarded.
        KTEST_REQUIRE_TRUE(coordinator->state() == task_state::TERMINATED);
    }
    bytes[0] = original;

    KTEST_REQUIRE_TRUE(exited);
    KTEST_EXPECT_ALL(coordinator->exit_code() >> 32 == sys::TASK_EXIT_EXITED,
                     (coordinator->exit_code() & 0xFFFFFFFF) == 1);
    KTEST_EXPECT_TRUE(coordinator->aspace() == nullptr);
    KTEST_EXPECT_EQUAL(stats_snapshot().spawned, before + 1);
    for (const auto& child : children) { KTEST_EXPECT_FALSE(static_cast<bool>(child)); }
}

// An empty port will never wake this victim on its own.
KTEST_CASE(user_task_kill_blocked) {
    using namespace kernel::obj;
    namespace sys = kernel::syscall;
    kernel::testing::UserProgram program;
    program.block_on_port();
    auto created = program.start("ukill");
    KTEST_REQUIRE_TRUE(created.is_ok());
    ktl::ref<Task> task = created.unwrap();
    uint64_t owner      = pack_handle(task->owner_handle());

    uint64_t keeper     = syscall_dispatch(sys::SYS_HANDLE_DUPLICATE, owner, RIGHT_READ | RIGHT_WAIT, 0, 0, 0, 0);
    KTEST_REQUIRE_TRUE(static_cast<int64_t>(keeper) >= 0);

    auto port = parked_port(*task);
    KTEST_UNWRAP(writer, kernel_task()->handles().duplicate(task->owner_handle(), RIGHT_WRITE));
    KTEST_EXPECT_EQUAL(syscall_dispatch(sys::SYS_TASK_KILL, pack_handle(writer), 0, 0, 0, 0, 0), uint64_t{0});

    for (int i = 0; i < 2000 && task->state() != task_state::TERMINATED; ++i) { sleep_ticks(1); }
    KTEST_REQUIRE_TRUE(task->state() == task_state::TERMINATED);
    KTEST_EXPECT_EQUAL(task->thread_count(), 0u);
    KTEST_EXPECT_TRUE(task->aspace() == nullptr);
    KTEST_EXPECT_FALSE(port->waiters().has_waiters());
    KTEST_EXPECT_EQUAL(syscall_dispatch(sys::SYS_TASK_STATUS, pack_handle(writer), 0, 0, 0, 0, 0),
                       static_cast<uint64_t>(ktl::errc::rights_violation));
    KTEST_EXPECT_TRUE(kernel_task()->handles().close(writer).is_ok());

    uint64_t sig = syscall_dispatch(sys::SYS_OBJECT_WAIT, keeper, sys::TASK_SIGNAL_TERMINATED, 0, 0, 0, 0);
    KTEST_EXPECT_TRUE((sig & sys::TASK_SIGNAL_TERMINATED) != 0);
    uint64_t status = syscall_dispatch(sys::SYS_TASK_STATUS, keeper, 0, 0, 0, 0, 0);
    KTEST_EXPECT_ALL((status >> 32) == sys::TASK_EXIT_KILLED, (status & 0xFFFFFFFF) == 0);

    // The keeper deliberately lacks the write right, so kill through it is refused by the
    // pipeline; killing the already-dead task through the kernel API is a polite no-op that does
    // not rewrite how the task died.
    KTEST_EXPECT_TRUE(syscall_dispatch(sys::SYS_TASK_KILL, keeper, 0, 0, 0, 0, 0) ==
                      static_cast<uint64_t>(ktl::errc::rights_violation));
    KTEST_EXPECT_TRUE(task_kill(task).is_ok());
    KTEST_EXPECT_EQUAL(syscall_dispatch(sys::SYS_TASK_STATUS, keeper, 0, 0, 0, 0, 0), status);

    KTEST_EXPECT_TRUE(syscall_dispatch(sys::SYS_HANDLE_CLOSE, keeper, 0, 0, 0, 0, 0) == 0);
}

// The kernel delivers exactly one opaque read-only archive, independent of its member count.
// A bare task lets the test own the child endpoint without a user program racing the reads.
KTEST_CASE(boot_module_endowment) {
    using namespace kernel::obj;
    KTEST_REQUIRE_EQUAL(kernel::boot::collect().module_count, size_t{2});
    const auto* module = kernel::boot::find_module("initrd");
    KTEST_REQUIRE_TRUE(module != nullptr);
    KTEST_REQUIRE_TRUE(kernel::boot::find_module("init") != nullptr);

    auto task = ktl::make_ref<Task>();
    KTEST_REQUIRE_TRUE(task);
    KTEST_UNWRAP(ends, Channel::create());
    task->set_mailbox(ends.first);
    KTEST_REQUIRE_TRUE(endow_initrd(task).is_ok());
    KTEST_UNWRAP(mail, ends.second->read(Channel::MAX_MESSAGE_BYTES, MessageBuffer::MAX_HANDLES));
    KTEST_REQUIRE_EQUAL(mail.size(), sizeof(abi_message_header) + sizeof(abi_image_payload));

    abi_message_header header;
    abi_image_payload payload;
    __builtin_memcpy(&header, mail.data(), sizeof(header));
    __builtin_memcpy(&payload, mail.data() + sizeof(header), sizeof(payload));
    KTEST_EXPECT_ALL(header.opcode == ::abi::message::COORD_OP_INITRD, header.status == 0, header.txid == 0);
    KTEST_EXPECT_EQUAL(payload.size_bytes, module->size);

    HandleId escrowed[MessageBuffer::MAX_HANDLES];
    KTEST_REQUIRE_EQUAL(mail.detach_handles(escrowed), 1u);
    KTEST_UNWRAP(moved, kernel_task()->handles().take(escrowed[0]));
    KTEST_EXPECT_ALL(moved.object->type_id() == type_ids::VMO, moved.rights == RIGHT_READ);
    KTEST_EXPECT_TRUE(ktl::string_view(moved.object->name()) == "initrd");
    auto image   = ktl::static_ref_cast<kernel::mm::vmo>(moved.object);
    size_t pages = (module->size + KERNEL_MINIMUM_PAGE_SIZE - 1) / KERNEL_MINIMUM_PAGE_SIZE;
    KTEST_EXPECT_EQUAL(image->size_pages(), pages);
    // Translation-only fill: no mapping exists, and the frame must be the original module RAM.
    KTEST_UNWRAP(frame, image->get_or_fill_page(0));
    KTEST_EXPECT_EQUAL(frame, kernel::mm::direct_map_physical(module->data).value());
    KTEST_EXPECT_TRUE(ends.second->read(Channel::MAX_MESSAGE_BYTES, MessageBuffer::MAX_HANDLES).is_err());
    task->set_mailbox({});
    KTEST_EXPECT_TRUE(endow_initrd(task).is_err());
}

KTEST_CASE(boot_terminal_endowment) {
    using namespace kernel::obj;
    auto task = ktl::make_ref<Task>();
    KTEST_REQUIRE_TRUE(task);
    KTEST_UNWRAP(ends, Channel::create());
    task->set_mailbox(ends.first);
    ConsoleStreams streams;
    KTEST_REQUIRE_TRUE(endow_initrd(task, &streams).is_ok());
    KTEST_UNWRAP(archive, ends.second->read(Channel::MAX_MESSAGE_BYTES, MessageBuffer::MAX_HANDLES));
    KTEST_REQUIRE_EQUAL(archive.handle_count(), 4u);
    KTEST_UNWRAP(frame, ends.second->read(sizeof(abi_message_header), 1));
    KTEST_REQUIRE_EQUAL(frame.size(), sizeof(abi_message_header));
    abi_message_header header;
    __builtin_memcpy(&header, frame.data(), sizeof(header));
    KTEST_EXPECT_ALL(header.opcode == ABI_COORD_OP_TERMINAL, header.status == 0, header.txid == 0);
    HandleId handles[MessageBuffer::MAX_HANDLES];
    KTEST_REQUIRE_EQUAL(frame.detach_handles(handles), 1u);
    KTEST_UNWRAP(control, kernel_task()->handles().take(handles[0]));
    KTEST_REQUIRE_TRUE(control.object->type_id() == Socket::TYPE_ID);
    KTEST_EXPECT_EQUAL(control.rights, RIGHT_READ | RIGHT_WRITE | RIGHT_WAIT);
    auto endpoint = ktl::static_ref_cast<Socket>(control.object);
    // Even with no stdin capacity, the next Ctrl-C uses the control socket.
    char chunk[128]{};
    for (size_t i = 0; i < Socket::BUFFER_BYTES; i += sizeof(chunk)) {
        KTEST_UNWRAP(size, streams.input->write(chunk, sizeof(chunk)));
        KTEST_REQUIRE_EQUAL(size, sizeof(chunk));
    }
    const uint64_t generation = 91;
    KTEST_UNWRAP(sent, endpoint->write(&generation, sizeof(generation)));
    KTEST_REQUIRE_EQUAL(sent, sizeof(generation));
    KTEST_EXPECT_FALSE(streams.route_input('z'));
    KTEST_REQUIRE_TRUE(streams.route_input(3));
    uint64_t received;
    KTEST_UNWRAP(read, endpoint->read(&received, sizeof(received)));
    KTEST_EXPECT_EQUAL(read, sizeof(received));
    KTEST_EXPECT_EQUAL(received, generation);
    task->set_mailbox({});
}

// SYS_OBJECT_WAIT through the real dispatch path from kernel context, on a channel pair in task
// zero's table. Every wait here targets a signal that is already asserted, so nothing can block;
// the genuinely-blocking wake path is sched_test's territory (wait_signals with a signaling
// thread). What this adds is the syscall layer: poll semantics, mask validation, and the rights
// check.
KTEST_CASE(object_wait_syscall) {
    using namespace kernel::obj;
    namespace sys = kernel::syscall;

    auto& table   = kernel::sched::kernel_task()->handles();
    KTEST_UNWRAP(pair, Channel::create());
    KTEST_UNWRAP(first_id, table.insert(pair.first, Channel::DEFAULT_RIGHTS));
    auto wait = [&](uint64_t mask, time_ns_t timeout = 0) {
        return syscall_dispatch(sys::SYS_OBJECT_WAIT, pack_handle(first_id), mask, static_cast<uint64_t>(timeout), 0, 0,
                                0);
    };
    KTEST_EXPECT_EQUAL(wait(0), Channel::SIGNAL_WRITABLE);
    KTEST_EXPECT_EQUAL(wait(Channel::SIGNAL_WRITABLE, 1), Channel::SIGNAL_WRITABLE);
    KTEST_EXPECT_EQUAL(wait(1ull << 32), static_cast<uint64_t>(ktl::errc::out_of_range));
    KTEST_UNWRAP(no_wait_id, table.insert(pair.second, RIGHT_READ | RIGHT_WRITE));
    auto refused = syscall_dispatch(sys::SYS_OBJECT_WAIT, pack_handle(no_wait_id), 0, 0, 0, 0, 0);
    KTEST_EXPECT_EQUAL(refused, static_cast<uint64_t>(ktl::errc::rights_violation));

    // A quiet channel times out, then a real signal beats the next deadline.
    auto before  = kernel::time::now();
    auto expired = wait(Channel::SIGNAL_READABLE, kernel::time::ktime_to_ns(3));
    KTEST_EXPECT_EQUAL(expired, static_cast<uint64_t>(ktl::errc::timed_out));
    KTEST_EXPECT_TRUE(kernel::time::now() - before >= 3);
    auto write_soon = [&] {
        sleep_ticks(2);
        (void)pair.second->write(MessageBuffer{});
    };
    KTEST_UNWRAP(writer, kernel::testing::spawn_fn("utest-writer", write_soon));
    auto woken = wait(Channel::SIGNAL_READABLE, kernel::time::ktime_to_ns(500));
    writer->wait_signals(Thread::SIGNAL_TERMINATED);
    KTEST_EXPECT_TRUE(woken <= UINT32_MAX && (woken & Channel::SIGNAL_READABLE));
    KTEST_EXPECT_TRUE(table.close(first_id).is_ok());
    KTEST_EXPECT_TRUE(table.close(no_wait_id).is_ok());
}

KTEST_CASE(user_task_unresolved_fault_terminates_task) {
    using namespace kernel::obj;
    kernel::testing::UserProgram program;
    program.fault();
    KTEST_UNWRAP(task, program.start("ufault"));
    KTEST_YIELD_UNTIL(task->signals() & Task::SIGNAL_TERMINATED);

    KTEST_REQUIRE_TRUE(task->state() == task_state::TERMINATED);
    KTEST_EXPECT_EQUAL(task->thread_count(), 0u);
    KTEST_EXPECT_TRUE(task->aspace() == nullptr);
    auto& table = kernel_task()->handles();
    KTEST_UNWRAP(reader, table.insert(task, RIGHT_READ));
    auto status       = [&] { return syscall_dispatch(ABI_SYS_TASK_STATUS, pack_handle(reader), 0, 0, 0, 0, 0); };
    const auto result = status();
    KTEST_EXPECT_EQUAL(result >> 32, ABI_TASK_EXIT_FAULTED);
#if defined(ARCH_X86_64)
    KTEST_EXPECT_EQUAL(static_cast<uint32_t>(result), 14u);  // #PF
#elif defined(ARCH_RISCV64)
    KTEST_EXPECT_EQUAL(static_cast<uint32_t>(result), 15u);  // Store page fault
#endif
    KTEST_EXPECT_EQUAL(status(), result);
    KTEST_EXPECT_TRUE(table.close(reader).is_ok());
    // The abandoned fault stack must not pin the task after observers release their handles.
    KTEST_YIELD_UNTIL(task.ref_count() == 1);
    // Returning a passing test result makes the harness wait for the next shell-ready record,
    // proving the kernel remained live and the shell stayed reachable after the fault.
}
