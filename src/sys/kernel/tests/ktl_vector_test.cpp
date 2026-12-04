#include <kernel/testing/testing.h>
#include <kernel/testing/tracking_value.h>

#include <ktl/maybe>
#include <ktl/vector>

using namespace kernel::testing;

KTEST_MODULE("ktl/vector");

KTEST_CASE(ktl_vector_push_and_index) {
    ktl::vector<int> vec;
    KTEST_REQUIRE_TRUE(vec.empty());

    KTEST_REQUIRE_TRUE(vec.push_back(1));
    KTEST_REQUIRE_TRUE(vec.push_back(2));
    KTEST_REQUIRE_TRUE(vec.push_back(3));

    KTEST_EXPECT_ALL(vec.size() == 3, vec.capacity() >= vec.size());
    KTEST_EXPECT_ALL(vec[0] == 1, vec[1] == 2, vec[2] == 3);

    KTEST_EXPECT_VALUE(vec.back(), 3);
    KTEST_EXPECT_FALSE(vec.at(10).has_value());
}

KTEST_CASE(ktl_vector_checked_access_borrows_elements) {
    struct Element {
        explicit Element(int v) : value(v) {}
        Element(const Element&) = delete;
        Element(Element&&)      = default;
        int value;
    };

    ktl::vector<Element> vec;
    const auto& read_only = vec;
    static_assert(ktl::is_same_v<decltype(vec.at(0)), ktl::maybe<Element&>>);
    static_assert(ktl::is_same_v<decltype(vec.front()), ktl::maybe<Element&>>);
    static_assert(ktl::is_same_v<decltype(vec.back()), ktl::maybe<Element&>>);
    static_assert(ktl::is_same_v<decltype(read_only.at(0)), ktl::maybe<const Element&>>);
    static_assert(ktl::is_same_v<decltype(read_only.front()), ktl::maybe<const Element&>>);
    static_assert(ktl::is_same_v<decltype(read_only.back()), ktl::maybe<const Element&>>);

    KTEST_EXPECT_ALL(!vec.front(), !vec.back(), !vec.at(0));
    KTEST_EXPECT_ALL(!read_only.front(), !read_only.back(), !read_only.at(0));
    KTEST_REQUIRE_TRUE(vec.push_back(Element{1}));
    KTEST_REQUIRE_TRUE(vec.push_back(Element{2}));

    auto first = vec.front();
    auto last  = vec.back();
    KTEST_REQUIRE_TRUE(first.has_value() && last.has_value());
    first->value = 10;
    last->value  = 20;
    KTEST_EXPECT_ALL(vec[0].value == 10, vec[1].value == 20);
    KTEST_EXPECT_ALL(!vec.at(vec.size()), !read_only.at(vec.size()));
    KTEST_EXPECT_TRUE(&vec.at(0).value() == &vec[0]);
    KTEST_EXPECT_ALL(&read_only.at(1).value() == &vec[1], &read_only.front().value() == &vec[0],
                     &read_only.back().value() == &vec[1]);
}

KTEST_CASE(ktl_vector_emplace_constructs_in_place) {
    struct Counts {
        int live        = 0;
        int constructed = 0;
        int moved       = 0;
    } counts;
    struct Element {
        Counts& counts;
        int value;

        Element(Counts& c, const int& v) : counts(c), value(v) {
            ++counts.live;
            ++counts.constructed;
        }
        Element(const Element&) = delete;
        Element(Element&& other) : counts(other.counts), value(other.value) {
            ++counts.live;
            ++counts.moved;
            other.value = -1;
        }
        ~Element() { --counts.live; }
    };

    ktl::vector<Element> vec;
    KTEST_REQUIRE_TRUE(vec.reserve(1));
    KTEST_REQUIRE_TRUE(vec.emplace_back(counts, 42));
    KTEST_EXPECT_ALL(counts.live == 1, counts.constructed == 1, counts.moved == 0);

    // Growth must not invalidate constructor arguments before using them.
    KTEST_REQUIRE_TRUE(vec.emplace_back(counts, vec[0].value));
    KTEST_EXPECT_ALL(vec.size() == 2, vec[0].value == 42, vec[1].value == 42);
    KTEST_EXPECT_ALL(counts.live == 2, counts.constructed == 2, counts.moved == 1);

    vec.clear();
    KTEST_EXPECT_EQUAL(counts.live, 0);
}

KTEST_CASE(ktl_vector_pop_and_clear) {
    ktl::vector<int> vec;
    for (int i = 0; i < 5; ++i) { KTEST_REQUIRE_TRUE(vec.push_back(i)); }

    KTEST_EXPECT_VALUE(vec.pop_back(), 4);
    KTEST_EXPECT_TRUE(vec.size() == 4);

    vec.clear();
    KTEST_EXPECT_ALL(vec.size() == 0, vec.empty());
    KTEST_EXPECT_FALSE(vec.pop_back().has_value());
}

KTEST_CASE(ktl_vector_swap_remove) {
    ktl::vector<int> vec;
    for (int i = 0; i < 4; ++i) { KTEST_REQUIRE_TRUE(vec.push_back(i)); }

    vec.swap_remove(1);  // middle: last element moves in
    KTEST_EXPECT_ALL(vec.size() == 3, vec[0] == 0, vec[1] == 3, vec[2] == 2);

    vec.swap_remove(10);  // out of range: ignored
    KTEST_EXPECT_TRUE(vec.size() == 3);

    // tracking_value's move-assignment corrupts on self-move, so this fails if
    // removing the last element routes through a self-move.
    ktl::vector<tracking_value> tracked;
    KTEST_REQUIRE_TRUE(tracked.push_back(tracking_value{1}));
    KTEST_REQUIRE_TRUE(tracked.push_back(tracking_value{2}));
    tracked.swap_remove(1);
    KTEST_EXPECT_ALL(tracked.size() == 1, tracked[0].value == 1);
    tracked.swap_remove(0);
    KTEST_EXPECT_TRUE(tracked.empty());
}

KTEST_CASE(ktl_vector_reserve_grows) {
    ktl::vector<int> vec;
    KTEST_REQUIRE_TRUE(vec.reserve(16));
    KTEST_EXPECT_TRUE(vec.capacity() >= 16);

    for (int i = 0; i < 10; ++i) { KTEST_REQUIRE_TRUE(vec.push_back(i)); }
    KTEST_EXPECT_ALL(vec.size() == 10, vec.capacity() >= 16);
}

KTEST_CASE(ktl_vector_move_semantics) {
    ktl::vector<tracking_value> vec;
    tracking_value original{42};

    KTEST_REQUIRE_TRUE(vec.emplace_back(ktl::move(original)));
    KTEST_EXPECT_ALL(original.value == -1, original.move_observed);

    ktl::vector<tracking_value> moved = ktl::move(vec);
    KTEST_EXPECT_ALL(vec.size() == 0, moved.size() == 1);
    KTEST_EXPECT_ALL(moved[0].value == 42, moved[0].move_observed);
}

KTEST_CASE(ktl_vector_self_move_assignment) {
    ktl::vector<tracking_value> vec;
    KTEST_REQUIRE_TRUE(vec.push_back(tracking_value{42}));
    KTEST_REQUIRE_TRUE(vec.push_back(tracking_value{17}));
    const auto capacity = vec.capacity();
    const auto* storage = vec.begin();

    auto* alias         = &vec;
    vec                 = ktl::move(*alias);

    KTEST_REQUIRE_EQUAL(vec.size(), 2u);
    KTEST_EXPECT_ALL(vec.capacity() == capacity, vec.begin() == storage, vec[0].value == 42, vec[1].value == 17);
}

KTEST_CASE(ktl_vector_iterators) {
    ktl::vector<int> vec;
    for (int i = 0; i < 8; ++i) { KTEST_REQUIRE_TRUE(vec.push_back(i)); }

    int expected = 0;
    for (auto it = vec.begin(); it != vec.end(); ++it) {
        KTEST_EXPECT_EQUAL(*it, expected);
        ++expected;
    }
    KTEST_EXPECT_EQUAL(expected, 8);

    ktl::vector<int>::const_iterator converted = vec.begin();
    KTEST_EXPECT_TRUE(converted == vec.begin());

    const auto& const_ref = vec;
    KTEST_EXPECT_EQUAL(static_cast<size_t>(const_ref.end() - const_ref.begin()), const_ref.size());
    KTEST_EXPECT_EQUAL(*(const_ref.begin() + 3), 3);
}

KTEST_CASE(ktl_vector_range_for) {
    ktl::vector<int> vec;
    for (int i = 0; i < 6; ++i) { KTEST_REQUIRE_TRUE(vec.push_back(i)); }

    int doubled_sum = 0;
    for (auto& value : vec) {
        value *= 2;
        doubled_sum += value;
    }
    KTEST_EXPECT_EQUAL(doubled_sum, 30);

    const auto& const_ref = vec;
    int expected          = 0;
    for (const auto& value : const_ref) {
        KTEST_EXPECT_EQUAL(value, expected * 2);
        ++expected;
    }
    KTEST_EXPECT_EQUAL(static_cast<size_t>(expected), const_ref.size());
}

KTEST_CASE(ktl_vector_growth_preserves_elements) {
    // Push far past the initial capacity so several reallocations happen mid-fill.
    ktl::vector<int> vec;
    for (int i = 0; i < 100; ++i) { KTEST_REQUIRE_TRUE(vec.push_back(i)); }

    KTEST_REQUIRE_TRUE(vec.size() == 100);
    for (int i = 0; i < 100; ++i) { KTEST_EXPECT_EQUAL(vec[static_cast<size_t>(i)], i); }
}

KTEST_CASE(ktl_vector_non_default_constructible) {
    struct wrapped {
        explicit wrapped(int v) : value(v) {}
        int value;
    };

    ktl::vector<wrapped> vec;
    for (int i = 0; i < 10; ++i) { KTEST_REQUIRE_TRUE(vec.push_back(wrapped(i))); }

    KTEST_REQUIRE_TRUE(vec.size() == 10);
    KTEST_EXPECT_EQUAL(vec[9].value, 9);
}

KTEST_CASE(ktl_vector_const_index) {
    ktl::vector<int> vec;
    KTEST_REQUIRE_TRUE(vec.push_back(7));
    const ktl::vector<int>& cref = vec;
    KTEST_EXPECT_EQUAL(cref[0], 7);
}
