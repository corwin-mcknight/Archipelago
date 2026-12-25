#include <kernel/symbols.h>
#include <kernel/testing/testing.h>

#include <ktl/span>
#include <ktl/string_view>

KTEST_MODULE("symbols");

// The supported mangled-name forms: nested namespaces, anonymous namespaces, and unscoped names.
KTEST_CASE(symbols_demangle_supported_forms) {
    char buf[128];
    KTEST_REQUIRE_TRUE(kernel::symbols::demangle("_ZN6kernel5shell10shell_mainEv", ktl::span(buf)));
    KTEST_EXPECT_TRUE(ktl::string_view(buf) == "kernel::shell::shell_main()");

    KTEST_REQUIRE_TRUE(kernel::symbols::demangle(
        "_ZN12_GLOBAL__N_112execute_testERN6kernel5shell11ShellOutputERNS0_7testing5ktestE", ktl::span(buf)));
    KTEST_EXPECT_TRUE(ktl::string_view(buf) == "(anonymous namespace)::execute_test()");

    KTEST_REQUIRE_TRUE(kernel::symbols::demangle("_Z9vsnprintfPcmPKc", ktl::span(buf)));
    KTEST_EXPECT_TRUE(ktl::string_view(buf) == "vsnprintf()");
}

// Unsupported inputs must fail gracefully rather than emit garbage.
KTEST_CASE(symbols_demangle_rejects_unsupported) {
    char buf[64];
    // Plain (non-mangled) symbols.
    KTEST_EXPECT_FALSE(kernel::symbols::demangle("_start", ktl::span(buf)));
    KTEST_EXPECT_FALSE(kernel::symbols::demangle("init_global_constructors_array", ktl::span(buf)));
    // Contains a destructor token (`D1`) we don't support; expect graceful fail.
    KTEST_EXPECT_FALSE(kernel::symbols::demangle("_ZN6kernelD1Ev", ktl::span(buf)));
}
