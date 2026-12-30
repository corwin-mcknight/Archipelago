#include "../bootstrap.h"

#include <kernel/testing/testing.h>

#include "../catalog.h"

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

namespace {
using bootstrap::Catalog;
using elf::Field;
void declare(elf::Manifest& manifest, Field kind, const char* key, const char* value = nullptr, uint8_t flags = 0) {
    manifest.entries[manifest.count++] = {kind, flags, 0, key, value};
}
}  // namespace

KTEST_CASE(catalog_resolves_exact_alias_and_live_state) {
    Catalog catalog{};
    catalog.count = 1;
    auto& files   = catalog.programs[0];
    files.name    = "files";
    declare(files.manifest, Field::PROVIDER, "files.v1");
    elf::Manifest client{};
    declare(client, Field::SERVICE, "storage", "files.v1");
    declare(client, Field::SERVICE, "newer", "files.v2");
    declare(client, Field::SERVICE, "run", "com.archipelago.executable.run");
    using Status = Catalog::Status;
    KTEST_EXPECT_TRUE(catalog.lookup(client, "files.v1").status == Status::DENIED);
    KTEST_EXPECT_TRUE(catalog.lookup(client, "newer").status == Status::MISSING);
    KTEST_EXPECT_TRUE(catalog.lookup(client, "storage").status == Status::OFFLINE);
    files.ready = true;
    auto found  = catalog.lookup(client, "storage");
    KTEST_EXPECT_TRUE(found.status == Status::READY && found.program == &files);
    auto denied = catalog.lookup(client, "private");
    KTEST_EXPECT_TRUE(denied.status == Status::DENIED && !denied.program);
    KTEST_EXPECT_TRUE(catalog.lookup(client, "run").status == Status::MISSING);
    auto& worker = catalog.programs[catalog.count++];
    worker.name  = "executor";
    declare(worker.manifest, Field::PROVIDER, "com.archipelago.executable.run");
    KTEST_EXPECT_TRUE(catalog.lookup(client, "run").status == Status::OFFLINE);
    worker.ready = true;
    KTEST_EXPECT_TRUE(catalog.lookup(client, "run").program == &worker);
    files.ready = false;
    KTEST_EXPECT_TRUE(catalog.lookup(client, "storage").status == Status::OFFLINE);
}

KTEST_CASE(catalog_validates_dependencies_before_launch) {
    bootstrap::Configuration config{};
    constexpr char phases[] = "phase elf_loader\nphase a\nphase b";
    KTEST_REQUIRE_TRUE(config.parse(phases, sizeof(phases) - 1));
    Catalog catalog{};
    catalog.count = 2;
    auto& a       = catalog.programs[0];
    auto& b       = catalog.programs[1];
    a.name        = "a";
    b.name        = "b";
    declare(a.manifest, Field::PROVIDER, "a.v1");
    declare(b.manifest, Field::PROVIDER, "b.v1");
    declare(b.manifest, Field::SERVICE, "a", "a.v1");
    declare(a.manifest, Field::SERVICE, "extra", "missing", elf::Declaration::OPTIONAL);
    KTEST_EXPECT_FALSE(catalog.validate(config));
    auto error = [&](const char* expected) {
        auto* actual = catalog.validate(config);
        return actual && bootstrap::equal(actual, expected);
    };
    auto& edge = a.manifest.entries[1];
    edge.flags = 0;
    KTEST_EXPECT_TRUE(error("missing required provider"));
    edge.value = "b.v1";
    KTEST_EXPECT_TRUE(error("provider dependency cycle"));
    b.manifest.count = 1;
    KTEST_EXPECT_TRUE(error("required provider not scheduled earlier"));
    a.manifest.count = 1;
    declare(b.manifest, Field::PROVIDER, "a.v1");
    KTEST_EXPECT_TRUE(error("ambiguous provider"));
    b.manifest.count = 1;
    declare(b.manifest, Field::ACTIVATION, "activation", "on-launch");
    KTEST_EXPECT_TRUE(error("activation conflicts with boot configuration"));
    b.manifest.entries[1].value = "on-demand";
    KTEST_EXPECT_TRUE(error("activation conflicts with boot configuration"));
    b.manifest.entries[1].value = "boot";
    KTEST_EXPECT_FALSE(catalog.validate(config));
}
