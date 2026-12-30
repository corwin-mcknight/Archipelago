#include "../path.h"

#include <kernel/testing/testing.h>

KTEST_MODULE("userspace/shell");

KTEST_CASE(shell_path_resolves_relative_and_absolute_names) {
    shell::Path path;
    KTEST_EXPECT_TRUE(__builtin_strcmp(path.text, "/") == 0);
    auto check = [&](const char* input, const char* expected) {
        KTEST_EXPECT_TRUE(path.resolve(path.text, input));
        KTEST_EXPECT_TRUE(__builtin_strcmp(path.text, expected) == 0);
    };
    check("boot//bin/", "/boot/bin");
    check("./../data/./a file", "/boot/data/a file");
    check("/elsewhere/../.hidden/.../", "/.hidden/...");
    check("..", "/.hidden");
    check("../../..", "/");
    check(" /x ", "/ /x ");
    check("///", "/");
}

KTEST_CASE(shell_path_rejects_invalid_or_oversized_paths_without_changing_cwd) {
    shell::Path path;
    KTEST_REQUIRE_TRUE(path.resolve("/", "boot"));
    const char* invalid[] = {"", "a\\b", "x\n", "\x01", "\x7f", "\x80", "\xc3\xa9"};
    for (auto* value : invalid) { KTEST_EXPECT_FALSE(path.resolve(path.text, value)); }
    const char* bad_cwd[] = {"", "boot", "/boot/", "//boot", "/./boot", "/boot/..", "/a\\b"};
    for (auto* cwd : bad_cwd) { KTEST_EXPECT_FALSE(path.resolve(cwd, "file")); }
    KTEST_EXPECT_TRUE(__builtin_strcmp(path.text, "/boot") == 0);

    char name[257];
    __builtin_memset(name, 'a', sizeof(name));
    name[256] = 0;
    KTEST_EXPECT_FALSE(path.resolve("/", name));
    KTEST_REQUIRE_TRUE(path.resolve("/", name + 1));
    KTEST_EXPECT_EQUAL(__builtin_strlen(path.text), 256u);
    KTEST_EXPECT_FALSE(path.resolve(path.text, "b"));
    KTEST_EXPECT_TRUE(__builtin_strcmp(path.text + 1, name + 1) == 0);
    KTEST_REQUIRE_TRUE(path.resolve(path.text, "../b"));
    KTEST_EXPECT_TRUE(__builtin_strcmp(path.text, "/b") == 0);
    KTEST_EXPECT_FALSE(path.resolve(path.text, name + 2));
    KTEST_REQUIRE_TRUE(path.resolve(path.text, name + 3));
    KTEST_EXPECT_EQUAL(__builtin_strlen(path.text), 256u);
}
