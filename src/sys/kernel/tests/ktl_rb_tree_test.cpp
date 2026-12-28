#include <kernel/testing/testing.h>
#include <stddef.h>

#include <ktl/rb_tree>

using namespace kernel::testing;

KTEST_MODULE("ktl/rb_tree");

namespace {

struct item {
    int key = 0;
    ktl::rb_node hook;
};

// Heterogeneous "less": orders items by key and also answers item-vs-key probes so find/lower_bound
// can be driven by a bare int.
struct item_less {
    bool operator()(const item& a, const item& b) const { return a.key < b.key; }
    bool operator()(const item& a, int b) const { return a.key < b; }
    bool operator()(int a, const item& b) const { return a < b.key; }
};

using tree = ktl::rb_tree<item, &item::hook, item_less>;

}  // namespace

KTEST_CASE(ktl_rb_tree_find_and_bounds) {
    item nodes[10];
    tree t;
    KTEST_EXPECT_ALL(t.empty(), t.begin() == t.end(), t.validate(), t.find(42) == t.end());
    // Keys 0,10,20,...,90.
    for (size_t i = 0; i < 10; ++i) {
        nodes[i].key = static_cast<int>(i) * 10;
        KTEST_REQUIRE_TRUE(t.insert(nodes[i]));
    }

    KTEST_EXPECT_ALL(t.find(30) != t.end(), t.find(30)->key == 30, t.find(35) == t.end());

    // lower_bound: first key >= probe.
    KTEST_EXPECT_ALL(t.lower_bound(30)->key == 30, t.lower_bound(31)->key == 40, t.lower_bound(0)->key == 0,
                     t.lower_bound(90) != t.end(), t.lower_bound(91) == t.end());

    // find_le: last key <= probe.
    KTEST_EXPECT_ALL(t.find_le(30)->key == 30, t.find_le(35)->key == 30, t.find_le(95)->key == 90,
                     t.find_le(-1) == t.end());

    item duplicate;
    duplicate.key = 30;
    KTEST_EXPECT_ALL(!t.insert(duplicate), t.size() == 10u, t.validate());

    for (int key = 0; key < 100; key += 10) {
        KTEST_REQUIRE_TRUE(t.begin() != t.end());
        KTEST_EXPECT_EQUAL(t.begin()->key, key);
        t.erase(*t.begin());
        KTEST_REQUIRE_TRUE(t.validate());
    }
    KTEST_EXPECT_TRUE(t.empty());
}

KTEST_CASE(ktl_rb_tree_mixed_workload) {
    // Deterministic pseudo-random churn validated after every mutation, mirroring the fuzz oracle at a
    // fixed seed so the host tier alone exercises the balance paths.
    constexpr size_t kMax = 128;
    item nodes[kMax];
    for (size_t i = 0; i < kMax; ++i) { nodes[i].key = static_cast<int>(i); }

    bool present[kMax] = {};
    tree t;
    uint32_t state = 0x1234567u;
    for (int step = 0; step < 4000; ++step) {
        state       = state * 1664525u + 1013904223u;
        size_t idx  = (state >> 8) % kMax;
        bool insert = ((state >> 1) & 1u) != 0;

        if (insert && !present[idx]) {
            KTEST_REQUIRE_TRUE(t.insert(nodes[idx]));
            present[idx] = true;
        } else if (!insert && present[idx]) {
            t.erase(nodes[idx]);
            present[idx] = false;
        } else if (present[idx]) {
            // Redundant insert must be rejected; erase-of-absent is simply skipped.
            KTEST_EXPECT_FALSE(t.insert(nodes[idx]));
        }
        KTEST_REQUIRE_TRUE(t.validate());
    }

    // Final contents match the model set, in order.
    size_t model_count = 0;
    for (size_t i = 0; i < kMax; ++i) { model_count += present[i] ? 1 : 0; }
    KTEST_EXPECT_EQUAL(t.size(), model_count);

    int prev = -1;
    for (auto& e : t) {
        KTEST_EXPECT_ALL(e.key > prev, present[static_cast<size_t>(e.key)]);
        prev = e.key;
    }
}
