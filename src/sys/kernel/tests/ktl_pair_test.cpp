#include <kernel/testing/testing.h>
#include <kernel/testing/tracking_value.h>

#include <ktl/utility>

using namespace kernel::testing;

KTEST_MODULE("ktl/pair");

static_assert(ktl::pair<int, char>{7, 'a'}.first == 7);
static_assert(ktl::pair<int, char>{7, 'a'}.second == 'a');
static_assert(ktl::pair<int, char>{}.first == 0);
static_assert(ktl::pair{1, 2} == ktl::pair{1, 2});
static_assert(ktl::pair{1, 2} != ktl::pair{1, 3});
static_assert([] {
    int x = 5;
    ktl::pair<size_t, int&> ref(7u, x);
    ref.second = 9;
    return ref.first == 7 && x == 9;
}());

KTEST_CASE(ktl_pair_move) {
    ktl::pair<tracking_value, int> src{tracking_value{42}, 5};
    ktl::pair<tracking_value, int> dst{ktl::move(src)};
    KTEST_EXPECT_ALL(dst.first.value == 42, dst.first.move_observed, dst.second == 5);
}
