#include <kernel/testing/testing.h>

#include <ktl/ref>

using namespace kernel::testing;

KTEST_MODULE("ktl/ref");

namespace {

struct test_target {
    bool* destroyed;
    explicit test_target(bool* flag) : destroyed(flag) {}
    ~test_target() {
        if (destroyed) { *destroyed = true; }
    }
    test_target(const test_target&)            = delete;
    test_target& operator=(const test_target&) = delete;
};

}  // namespace

KTEST_CASE(ktl_ref_copy_lifecycle) {
    bool destroyed = false;
    auto owner     = ktl::make_ref<test_target>(&destroyed);
    KTEST_REQUIRE_TRUE(owner && owner.ref_count() == 1);
    KTEST_EXPECT_ALL(owner->destroyed == &destroyed, (*owner).destroyed == &destroyed);
    {
        auto copy  = owner;
        auto moved = ktl::move(copy);
        KTEST_EXPECT_ALL(!copy, moved == owner, owner.ref_count() == 2);
    }
    KTEST_EXPECT_ALL(owner.ref_count() == 1, !destroyed);
    owner.reset();
    KTEST_EXPECT_ALL(!owner, owner.get() == nullptr, destroyed);
}

KTEST_CASE(ktl_ref_copy_assignment) {
    bool first = false, second = false;
    {
        auto a = ktl::make_ref<test_target>(&first);
        auto b = ktl::make_ref<test_target>(&second);
        KTEST_EXPECT_FALSE(a == b);
        a = b;
        KTEST_EXPECT_ALL(first, !second, a.get() == b.get(), a.ref_count() == 2);
    }
    KTEST_EXPECT_TRUE(second);
}

KTEST_CASE(ktl_ref_self_assignment_safe) {
    bool destroyed     = false;
    auto r             = ktl::make_ref<test_target>(&destroyed);
    const auto* target = r.get();
    auto* alias        = &r;
    *alias             = r;
    KTEST_REQUIRE_TRUE(!destroyed && r.get() == target && r.ref_count() == 1);
    r = ktl::move(*alias);
    KTEST_EXPECT_ALL(!destroyed, r.get() == target, r.ref_count() == 1);
}
