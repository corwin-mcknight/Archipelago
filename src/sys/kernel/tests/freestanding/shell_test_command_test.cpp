#include <kernel/testing/testing.h>

#include "shell_capture.h"

KTEST(shell_test_unknown_name_escaped, "shell/test") {
    auto line = run_shell("test run a\"b\\c\n\r\x01");
    KTEST_EXPECT_TRUE(line ==
                      "@@HARNESS {\"event\":\"error\",\"message\":\"Test not found: a\\\"b\\\\c\\n\\r\\u0001\"}\n");
}

KTEST(shell_scheduler_snapshot, "shell/sched") {
    auto help = run_shell("help");
    KTEST_EXPECT_FALSE(contains(help, "  crash --"));
    KTEST_EXPECT_FALSE(contains(help, "  top --"));
    KTEST_EXPECT_FALSE(contains(help, "  ppeek --"));
    KTEST_EXPECT_FALSE(contains(help, "  ppoke --"));
    KTEST_EXPECT_TRUE(contains(run_shell("sched top"), "CPU-TIME"));
}
