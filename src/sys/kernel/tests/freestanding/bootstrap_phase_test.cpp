#include <kernel/boot.h>
#include <kernel/log.h>
#include <kernel/sched/scheduler.h>
#include <kernel/sched/task.h>
#include <kernel/sched/user_task.h>
#include <kernel/testing/testing.h>
#include <kernel/time.h>

#include <ktl/string_view>

using namespace kernel::sched;
KTEST_MODULE("kernel/bootstrap");

namespace {
// Substitute a fixed-size text fixture before the one-shot launch in this isolated
// guest. Neither the production kernel nor this helper needs a tar or ELF reader.
void configuration(ktl::string_view replacement) {
    auto* module = kernel::boot::find_module("initrd");
    KTEST_REQUIRE_TRUE(module && module->data);
    auto* data = const_cast<char*>(static_cast<const char*>(module->data));
    ktl::string_view bytes(data, module->size);
    constexpr ktl::string_view begin = "# Archipelago startup\n";
    constexpr ktl::string_view end   = "# End startup\n";
    size_t start = bytes.size(), limit = bytes.size();
    for (size_t i = 0; i < bytes.size(); ++i) {
        if (data[i] != '#') { continue; }
        if (bytes.substr(i).starts_with(begin.data())) { start = i + begin.size(); }
        if (start <= i && bytes.substr(i).starts_with(end.data())) {
            limit = i;
            break;
        }
    }
    KTEST_REQUIRE_TRUE(limit < bytes.size() && limit > start && replacement.size() <= limit - start);
    for (size_t i = start; i < limit; ++i) { data[i] = i - start < replacement.size() ? replacement[i - start] : ' '; }
}

template <size_t N> void phases(ktl::string_view replacement, const ktl::string_view (&expected)[N], bool success) {
    configuration(replacement);
    size_t seen   = 0;
    bool advanced = false;
    auto cursor   = g_log.for_each(0, [](const kernel::log_message*) {});
    KTEST_UNWRAP(init, launch_coordinator());
    const auto deadline = kernel::time::ns_since_boot() + 9'000'000'000ll;
    while (kernel::time::ns_since_boot() < deadline) {
        cursor = g_log.for_each(cursor, [&](const kernel::log_message* message) {
            ktl::string_view line(message->text.c_str());
            if (!line.starts_with("user: ")) { return; }
            line = line.substr(6);
            if (seen < N && line == expected[seen]) { ++seen; }
            if (!success && (line == "coord: spawned files" || line == "coord: initrd ready")) { advanced = true; }
        });
        if ((success && seen == N) || (!success && init->state() == task_state::TERMINATED && seen == N)) { break; }
        sleep_ticks(1);
    }
    KTEST_EXPECT_EQUAL(seen, N);
    KTEST_EXPECT_FALSE(advanced);
    if (success) {
        KTEST_EXPECT_TRUE(init->state() != task_state::TERMINATED);
        KTEST_EXPECT_TRUE(task_kill(init).is_ok());
    } else {
        KTEST_REQUIRE_TRUE(init->state() == task_state::TERMINATED);
        KTEST_EXPECT_EQUAL(init->exit_code(), uint64_t{1});
        const char* tasks[] = {"elf_loader", "early", "silent", "echo", "initrd_fs", "ramfs", "files", "executor"};
        ktl::vector<ktl::ref<Task>> remaining;
        KTEST_REQUIRE_TRUE(snapshot_tasks(remaining));
        for (auto& task : remaining) {
            if (!task->name()) { continue; }
            for (auto name : tasks) { KTEST_EXPECT_FALSE(ktl::string_view(task->name()) == name); }
        }
    }
}
}  // namespace

KTEST_CASE(bootstrap_waits_for_all_phase_members) {
    const ktl::string_view expected[] = {"coord: ready elf_loader", "coord: spawned slow",  "coord: spawned echo",
                                         "coord: ready slow",       "coord: ready echo",    "coord: spawned initrd_fs",
                                         "coord: ready initrd_fs",  "coord: spawned ramfs", "coord: ready ramfs",
                                         "coord: ready files",      "coord: initrd ready"};
    phases("phase elf_loader\nphase slow echo\nphase initrd_fs\nphase ramfs\nphase files\n", expected, true);
}

KTEST_CASE(bootstrap_registration_does_not_satisfy_ready) {
    const ktl::string_view expected[] = {"coord: registered silent", "coord: phase 2 silent: readiness timeout"};
    phases("phase elf_loader\nphase silent ramfs initrd_fs\nphase files\n", expected, false);
}

KTEST_CASE(bootstrap_early_exit_unwinds_siblings) {
    const ktl::string_view expected[] = {"coord: spawned early", "coord: spawned ramfs",
                                         "coord: phase 2 early: exited before READY"};
    phases("phase elf_loader\nphase early ramfs initrd_fs\nphase files\n", expected, false);
}

KTEST_CASE(bootstrap_invalid_order_rejected_before_launch) {
    const ktl::string_view expected[] = {"coord: phase 2 files: file providers must be ready first"};
    phases("phase elf_loader\nphase files\nphase initrd_fs ramfs\n", expected, false);
}

KTEST_CASE(bootstrap_requires_scheduled_catalog_provider) {
    const ktl::string_view expected[] = {"coord: required provider not scheduled earlier"};
    phases("phase elf_loader\nbatch selftest\n", expected, false);
}

KTEST_CASE(bootstrap_shell_requires_executor) {
    const ktl::string_view expected[] = {"coord: ready files", "coord: initrd ready", "coord: shell unavailable",
                                         "coord: serving"};
    phases("phase elf_loader\nphase ramfs initrd_fs\nphase files\n", expected, true);
}
