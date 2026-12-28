#include <stddef.h>
#include <stdint.h>

#include "kernel/mm/early_heap.h"
#include "kernel/testing/testing.h"

KTEST_MODULE("mm/early_heap");

namespace {
alignas(max_align_t) uint8_t storage[4096];
constinit kernel::mm::early_heap heap;

void reset() {
    auto start = reinterpret_cast<uintptr_t>(storage);
    heap.on_boot(start, start + sizeof(storage));
}
}  // namespace

KTEST_CASE(early_heap_reuse_split_and_coalesce) {
    reset();
    heap.free(nullptr);
    KTEST_EXPECT_TRUE(heap.alloc(0, 16) == nullptr);
    void* a = heap.alloc(128, 16);
    void* b = heap.alloc(64, 16);
    KTEST_REQUIRE_TRUE(a && b && a != b);
    auto loaded = heap.stats();
    KTEST_EXPECT_ALL(loaded.alloc_calls == 2, loaded.used_bytes >= 192, loaded.blocks >= 2);

    heap.free(a);
    auto partial = heap.stats();
    KTEST_EXPECT_ALL(partial.free_calls == 1, partial.used_bytes < loaded.used_bytes);
    void* split = heap.alloc(32, 16);
    KTEST_REQUIRE_TRUE(split == a);
    KTEST_EXPECT_TRUE(heap.stats().blocks > loaded.blocks);
    heap.free(b);
    heap.free(split);
    KTEST_EXPECT_TRUE(heap.alloc(192, 16) == a);

    reset();
    auto fresh = heap.stats();
    KTEST_EXPECT_ALL(fresh.used_bytes == 0, fresh.alloc_calls == 0, fresh.blocks == 1);
}

KTEST_CASE(early_heap_alignment) {
    reset();
    constexpr size_t count = 48;
    void* blocks[count];
    for (size_t i = 0; i < count; ++i) {
        size_t alignment = size_t{1} << (i % 8);
        blocks[i]        = heap.alloc(8, alignment);
        KTEST_REQUIRE_TRUE(blocks[i] != nullptr);
        KTEST_EXPECT_ALIGNED(blocks[i], alignment < alignof(max_align_t) ? alignof(max_align_t) : alignment);
    }

    // Free alternating blocks to force fragmentation, then recover the whole heap.
    for (size_t i = 0; i < count; i += 2) { heap.free(blocks[i]); }
    for (size_t i = 1; i < count; i += 2) { heap.free(blocks[i]); }
    KTEST_EXPECT_TRUE(heap.stats().blocks == 1);
    KTEST_EXPECT_TRUE(heap.alloc(sizeof(storage) / 2, alignof(max_align_t)) == blocks[0]);
}
