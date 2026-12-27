#include <kernel/testing/testing.h>
#include <kernel/testing/tracking_value.h>

#include <ktl/maybe>
#include <ktl/result>
#include <ktl/utility>

using namespace kernel::testing;

// The result suite below keeps its own module name via explicit KTEST.
KTEST_MODULE("ktl/maybe");

static_assert(!ktl::maybe<int>{} && *ktl::maybe<int>{5} == 5);
static_assert(static_cast<int>(ktl::errc::oom) == -4);
static_assert(static_cast<int>(ktl::errc::registry_full) == -9);

KTEST_CASE(ktl_maybe_basic_operations) {
    ktl::maybe<int> empty;
    ktl::maybe<int> value{5};

    KTEST_EXPECT_VALUE(value.map([](int v) { return v * 2; }), 10);
    KTEST_EXPECT_FALSE(empty.map([](int v) { return v + 1; }).has_value());

    KTEST_EXPECT_VALUE(empty.or_else([] { return ktl::maybe<int>(99); }), 99);
    KTEST_EXPECT_VALUE(value.or_else([] { return ktl::maybe<int>(111); }), 5);

    // map_or returns the default untouched when empty; the function only ever sees a real value.
    KTEST_EXPECT_EQUAL(empty.map_or([](int v) { return v * 3; }, 7), 7);
    KTEST_EXPECT_EQUAL(value.map_or([](int v) { return v * 3; }, 7), 15);

    int seen = 0;
    value.inspect([&](int& v) { seen = v++; });
    empty.inspect([&](int) { seen = -1; });
    KTEST_EXPECT_ALL(seen == 5, value.value() == 6);
    value.expect("mutable access") = 7;
    KTEST_EXPECT_EQUAL(*value, 7);
    value.reset();
    KTEST_EXPECT_FALSE(value);
}

KTEST_CASE(ktl_maybe_move_construction) {
    tracking_value tv{7};
    ktl::maybe<tracking_value> moved_in{ktl::move(tv)};

    KTEST_REQUIRE_TRUE(moved_in.has_value());
    const auto& view = moved_in;
    KTEST_EXPECT_ALL(view->value == 7, (*view).move_observed, tv.value == -1);
}

KTEST_CASE(ktl_maybe_ref_basics) {
    int x = 5;
    ktl::maybe<int&> ref{x};
    ktl::maybe<int&> empty;

    KTEST_EXPECT_ALL(ref.has_value(), !empty.has_value());
    KTEST_EXPECT_ALL(static_cast<bool>(ref), ref.value() == 5, *ref == 5);

    // maybe<T&> aliases the referent: writes through it land at the origin.
    ref.value() = 7;
    KTEST_EXPECT_EQUAL(x, 7);

    KTEST_EXPECT_EQUAL(ref.expect("present"), 7);
    KTEST_EXPECT_VALUE(ref.map([](int& v) { return v * 2; }), 14);
    KTEST_EXPECT_FALSE(empty.map([](int& v) { return v * 2; }).has_value());

    int seen = 0;
    ref.inspect([&](int& v) { seen = v; });
    KTEST_EXPECT_EQUAL(seen, 7);

    int y          = 1;
    auto recovered = empty.or_else([&]() -> ktl::maybe<int&> { return ktl::maybe<int&>(y); });
    KTEST_REQUIRE_TRUE(recovered.has_value());
    KTEST_EXPECT_TRUE(&recovered.value() == &y);

    ref.reset();
    KTEST_EXPECT_FALSE(ref.has_value());
}

// results with trivially copyable payloads must stay trivially copyable (register-passable).
static_assert(__is_trivially_copyable(ktl::result<int>));
static_assert(__is_trivially_copyable(ktl::result<void>));

KTEST(ktl_result_errc_default, "ktl/result") {
    auto good = ktl::result<int>::ok(3);
    KTEST_EXPECT_ALL(good.is_ok(), good.expect("ok") == 3, good.unwrap() == 3);
    ktl::result<void> fail = ktl::err(ktl::errc::oom);
    KTEST_EXPECT_ERR(fail, ktl::errc::oom);
    auto ok = ktl::result<void>::ok();
    ok.expect("void ok");
    ok.unwrap();
}

KTEST(ktl_result_self_move_assignment, "ktl/result") {
    using Result    = ktl::result<tracking_value, tracking_value>;
    auto ok         = Result::ok(tracking_value{41});
    auto err        = Result::err(tracking_value{-4});
    auto* ok_alias  = &ok;
    auto* err_alias = &err;
    ok              = ktl::move(*ok_alias);
    err             = ktl::move(*err_alias);

    KTEST_REQUIRE_TRUE(ok.is_ok());
    KTEST_REQUIRE_TRUE(err.is_err());
    KTEST_EXPECT_EQUAL(ok.unwrap().value, 41);
    KTEST_EXPECT_EQUAL(err.unwrap_err().value, -4);
}

KTEST(ktl_result_void_self_move_assignment, "ktl/result") {
    using Result    = ktl::result<void, tracking_value>;
    auto ok         = Result::ok();
    auto err        = Result::err(tracking_value{-4});
    auto* ok_alias  = &ok;
    auto* err_alias = &err;
    ok              = ktl::move(*ok_alias);
    err             = ktl::move(*err_alias);

    KTEST_EXPECT_TRUE(ok.is_ok());
    KTEST_REQUIRE_TRUE(err.is_err());
    KTEST_EXPECT_EQUAL(err.unwrap_err().value, -4);
}

KTEST(ktl_result_assigns_across_active_members, "ktl/result") {
    using Result = ktl::result<tracking_value, tracking_value>;
    auto success = Result::ok(tracking_value{42});
    auto failure = Result::err(tracking_value{17});
    Result copy(success);
    copy = failure;
    KTEST_REQUIRE_TRUE(copy.is_err());
    KTEST_EXPECT_EQUAL(copy.unwrap_err().value, 17);
    copy = ktl::move(success);
    KTEST_REQUIRE_TRUE(copy.is_ok());
    KTEST_EXPECT_EQUAL(copy.unwrap().value, 42);
    Result moved(ktl::move(failure));
    KTEST_REQUIRE_TRUE(moved.is_err());
    KTEST_EXPECT_EQUAL(moved.unwrap_err().value, 17);
}

KTEST(ktl_result_void_assigns_across_active_members, "ktl/result") {
    using Result = ktl::result<void, tracking_value>;
    auto failure = Result::err(tracking_value{23});
    Result copy(failure);
    auto target = Result::ok();
    target      = copy;
    KTEST_REQUIRE_TRUE(target.is_err());
    KTEST_EXPECT_EQUAL(target.unwrap_err().value, 23);
    target = Result::ok();
    KTEST_EXPECT_TRUE(target.is_ok());
    Result moved(ktl::move(copy));
    KTEST_REQUIRE_TRUE(moved.is_err());
    KTEST_EXPECT_EQUAL(moved.unwrap_err().value, 23);
}
