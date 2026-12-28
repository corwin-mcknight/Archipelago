#include <kernel/testing/testing.h>

#include <ktl/ranges>
#include <ktl/span>
#include <ktl/string_view>

namespace {
constexpr int values[] = {10, 20, 30, 40, 50};
constexpr ktl::span<const int> view(values);
static_assert(view.size() == 5 && !view.empty() && view[0] == 10 && view[4] == 50);
static_assert(ktl::span(values, 3).size() == 3);
static_assert(view.first(2).size() == 2 && view.first(2)[1] == 20 && view.first(99).size() == 5);
static_assert([] {
    int sum = 0;
    for (int v : view) { sum += v; }
    return sum == 150;
}());

constexpr bool enumerate_aliases_elements() {
    int arr[]   = {7, 8, 9};
    size_t next = 0;
    for (auto [i, v] : ktl::views::enumerate(ktl::span(arr))) {
        if (i != next++ || v != 7 + static_cast<int>(i)) { return false; }
        v = static_cast<int>(i);
    }
    return next == 3 && arr[0] == 0 && arr[1] == 1 && arr[2] == 2;
}
static_assert(enumerate_aliases_elements());

constexpr bool filter_selects_matches() {
    int arr[]    = {1, 2, 3, 4, 5, 6};
    int expected = 2;
    for (int v : ktl::span(arr) | ktl::views::filter([](int x) { return x % 2 == 0; })) {
        if (v != expected) { return false; }
        expected += 2;
    }
    for ([[maybe_unused]] int v : ktl::span(arr) | ktl::views::filter([](int) { return false; })) { return false; }
    return expected == 8;
}
static_assert(filter_selects_matches());

constexpr bool enumerate_then_filter_keeps_index() {
    size_t next = 3;
    auto high   = ktl::views::filter([](const auto& e) { return e.second >= 40; });
    for (auto [i, v] : view | ktl::views::enumerate | high) {
        if (i != next++ || v != values[i]) { return false; }
    }
    return next == 5;
}
static_assert(enumerate_then_filter_keeps_index());
}  // namespace

KTEST(ktl_filtered_views_keep_bounded_references, "ktl/ranges") {
    // Exercise lazy traversal under ASan with no terminator after the last field.
    const char raw[]          = {'x', '=', 'a', 'x', '=', 'b'};
    ktl::string_view fields[] = {"skip", {raw, 3}, "x", {raw + 3, 3}};
    auto matches              = ktl::views::filter([](ktl::string_view field) { return field.starts_with("x="); });
    size_t count              = 0;
    for (auto [i, field] : ktl::span(fields) | matches | ktl::views::enumerate) {
        KTEST_EXPECT_EQUAL(i, count++);
        field = field.substr(2);
    }
    KTEST_EXPECT_EQUAL(count, 2u);
    KTEST_EXPECT_TRUE(fields[1] == "a" && fields[2] == "x" && fields[3] == "b");
}
