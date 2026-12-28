#include <kernel/testing/testing.h>

#include <ktl/deque>

KTEST_MODULE("ktl/deque_cycle");

// The run queue's exact regime: a bounded live population cycled through push_back/pop_front far
// past the block capacity, so blocks fill physically, drain, and rotate through compaction. This
// is the pattern that must never allocate after reserve() and must never lose or reorder an
// element -- the scheduler pushes from interrupt context on the strength of that promise.
KTEST_CASE(deque_cycle_through_block_rotation) {
    ktl::deque<uint64_t> queue;
    KTEST_REQUIRE_TRUE(queue.reserve(12));

    // The scheduler skips growth if capacity already covers the next population. The
    // partially consumed front block must not count towards that guarantee.
    if (queue.capacity() < 28) { KTEST_REQUIRE_TRUE(queue.reserve(28)); }
    const auto capacity = queue.capacity();
    KTEST_REQUIRE_TRUE(capacity >= 28);
    uint64_t next_in  = 0;
    uint64_t next_out = 0;
    for (size_t i = 0; i < 20; ++i) { KTEST_REQUIRE_TRUE(queue.push_back(next_in++)); }

    // FIFO invariant across 10k cycles: values come out exactly in the order they went in.
    for (size_t cycle = 0; cycle < 10000; ++cycle) {
        KTEST_REQUIRE_VALUE(out, queue.pop_front());
        KTEST_REQUIRE_EQUAL(out, next_out);
        next_out++;
        KTEST_REQUIRE_TRUE(queue.push_back(next_in++));
        KTEST_REQUIRE_EQUAL(queue.size(), 20u);
    }

    KTEST_EXPECT_EQUAL(queue.capacity(), capacity);
    while (!queue.empty()) { KTEST_EXPECT_VALUE(queue.pop_front(), next_out++); }
    KTEST_EXPECT_EQUAL(next_in, next_out);
}

// Repeated full drains must terminate, and rotated blocks must stay available for the next burst.
KTEST_CASE(deque_burst_within_reservation_never_allocates) {
    ktl::deque<uint64_t> queue;
    KTEST_REQUIRE_TRUE(queue.reserve(40));
    const auto capacity       = queue.capacity();
    constexpr size_t bursts[] = {40, 24, 40};
    for (auto count : bursts) {
        for (size_t i = 0; i < count; ++i) { KTEST_REQUIRE_TRUE(queue.push_back(i)); }
        KTEST_EXPECT_EQUAL(queue.capacity(), capacity);
        for (size_t i = 0; i < count; ++i) { KTEST_EXPECT_VALUE(queue.pop_front(), i); }
        KTEST_EXPECT_ALL(queue.empty(), !queue.pop_front());
    }
}
