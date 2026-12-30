#include "../bootstrap.h"

#include <kernel/testing/testing.h>

KTEST_MODULE("userspace/bootstrap");

KTEST_CASE(bootstrap_groups_configured_programs) {
    bootstrap::Configuration plan{};
    constexpr char first[] =
        "# system\r\nphase elf_loader\nphase ramfs\tinitrd_fs # independent\nphase files\nbatch writer selftest";
    KTEST_REQUIRE_TRUE(plan.parse(first, sizeof(first) - 1));
    KTEST_EXPECT_EQUAL(plan.count, 6u);
    KTEST_EXPECT_EQUAL(plan.phases, 3u);
    KTEST_EXPECT_EQUAL(plan.members[1].phase, plan.members[2].phase);
    KTEST_EXPECT_EQUAL(plan.find("selftest")->phase, 0u);
    KTEST_EXPECT_FALSE(plan.find("echo"));
    constexpr char second[] = "phase elf_loader\nphase echo\nphase initrd_fs\nphase ramfs\nphase files\n";
    KTEST_REQUIRE_TRUE(plan.parse(second, sizeof(second) - 1));
    KTEST_EXPECT_EQUAL(plan.phases, 5u);
    KTEST_EXPECT_EQUAL(plan.find("files")->phase, 5u);
    KTEST_EXPECT_FALSE(plan.find("selftest"));
}

KTEST_CASE(bootstrap_rejects_invalid_configuration) {
    bootstrap::Configuration plan{};
    const char* cases[] = {"",
                           "# no phases",
                           "phase",
                           "phase ramfs",
                           "phase elf_loader echo",
                           "phase elf_loader\nphase init",
                           "phase elf_loader\nphase /a",
                           "phase elf_loader\nphase a b b",
                           "phase elf_loader\nphase a\nbatch a",
                           "phase elf_loader\nphase echo\nphase echo",
                           "phase elf_loader\nphase # empty",
                           "phase elf_loader\nbatch a\nphase b",
                           "phase elf_loader\nphase b#comment",
                           "phase elf_loader\nrun anything",
                           "phase elf_loader\nphase 1test",
                           "phase elf_loader\nphase abcdefghijklmnopqrstuvwxyzabcdef",
                           "phase elf_loader\nphase a b c d e f g h i j k l m n o p q"};
    for (auto s : cases) {
        KTEST_EXPECT_FALSE(plan.parse(s, __builtin_strlen(s)));
        KTEST_EXPECT_TRUE(plan.error_line > 0);
    }
    constexpr char invalid[] = "phase elf_loader\nphase a\0b";
    KTEST_EXPECT_FALSE(plan.parse(invalid, sizeof(invalid) - 1));
    KTEST_EXPECT_EQUAL(plan.error_line, 2u);
    KTEST_EXPECT_FALSE(plan.parse("x", bootstrap::MAX_CONFIG_BYTES + 1));
}
