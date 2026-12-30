#include <kernel/testing/user_program.h>
#include <kernel/time.h>

#include "../channel_context_cases.h"

using namespace kernel::testing::channel_context;

KTEST_MODULE("kernel/channel_context");

KTEST_CASE(channel_context_survives_transfer_and_sender_exit) {
    kernel::mm::vm_aspace space;
    KTEST_REQUIRE(space.init());
    KTEST_UNWRAP(a, ipc_buffer::create(space, 1, 0));
    KTEST_UNWRAP(b, ipc_buffer::create(space, 1, 1));
    KTEST_UNWRAP(c, ipc_buffer::create(space, 1, 2));
    moved_endpoint(a, b, c);
}

KTEST_CASE(channel_context_revocation_and_full_cargo) {
    kernel::mm::vm_aspace space;
    KTEST_REQUIRE(space.init());
    KTEST_UNWRAP(a, ipc_buffer::create(space, 1, 0));
    KTEST_UNWRAP(b, ipc_buffer::create(space, 1, 1));
    queued_revoke(a, b);
}

KTEST_CASE(channel_context_user_entry_passes_six_arguments) {
    kernel::testing::UserProgram probe;
    probe.exit_with_bootstrap_sender();
    KTEST_UNWRAP(child, probe.start("sender-probe"));
    KTEST_REQUIRE(child->wait_signals_deadline(Task::SIGNAL_TERMINATED, kernel::time::now() + 2000));
    KTEST_EXPECT_EQUAL(child->exit_code(), (ABI_TASK_EXIT_EXITED << 32) | static_cast<uint32_t>(kernel_task()->id()));
}

KTEST_CASE(channel_context_failures_release_escrow_and_sender) {
    kernel::mm::vm_aspace space;
    KTEST_REQUIRE(space.init());
    KTEST_UNWRAP(a, ipc_buffer::create(space, 1, 0));
    KTEST_UNWRAP(b, ipc_buffer::create(space, 1, 1));
    dropped_messages(a, b);
}
