#include <stddef.h>
#include <stdint.h>

#include "kernel/config.h"
#include "kernel/mm/page.h"
#include "kernel/mm/page_descriptor.h"
#include "kernel/mm/physmap.h"
#include "kernel/mm/pmm.h"
#include "kernel/testing/testing.h"

KTEST_MODULE("mm/pmm");

namespace {

constexpr size_t PAGE_SIZE = KERNEL_MINIMUM_PAGE_SIZE;

// Reads a freshly allocated page through the HHDM mapping and reports whether
// every byte is zero.
bool page_is_zeroed(kernel::mm::vm_paddr_t addr) {
    auto* words = reinterpret_cast<volatile uint64_t*>(
        kernel::mm::unsafe::direct_map_address(kernel::mm::physical_address(addr)));
    for (size_t i = 0; i < PAGE_SIZE / sizeof(uint64_t); ++i) {
        if (words[i] != 0) { return false; }
    }
    return true;
}

void dirty_page(kernel::mm::vm_paddr_t addr) {
    auto* words = reinterpret_cast<volatile uint64_t*>(
        kernel::mm::unsafe::direct_map_address(kernel::mm::physical_address(addr)));
    for (size_t i = 0; i < PAGE_SIZE / sizeof(uint64_t); ++i) { words[i] = 0xDEADBEEFCAFEF00DULL; }
}

}  // namespace

// Exercise both inline recycling and a drained pool. Pool order varies with
// the background zeroer, so hold frames until the dirtied one comes back.
KTEST_CASE(pmm_allocation_lifecycle) {
    auto& pmm = kernel::mm::g_page_frame_allocator;
    for (int pass = 0; pass < 2; ++pass) {
        auto before = pmm.stats();
        KTEST_EXPECT_TRUE(before.free_pages + before.reserved_pages <= before.total_pages);
        KTEST_EXPECT_TRUE(before.zeroed_pooled + before.zeroed_region_tail <= before.free_pages);
        KTEST_REQUIRE_VALUE(addr, pmm.alloc());
        KTEST_REQUIRE_TRUE(addr != 0);
        KTEST_EXPECT_ALIGNED(addr, PAGE_SIZE);
        KTEST_EXPECT_TRUE(page_is_zeroed(addr));
        KTEST_EXPECT_EQUAL(pmm.free_pages(), before.free_pages - 1);
        KTEST_REQUIRE_VALUE(other, pmm.alloc());
        KTEST_REQUIRE_TRUE(other != addr);
        dirty_page(addr);
        pmm.free(addr);
        if (pass == 1) {
            while (pmm.zero_one_page()) {}
            KTEST_EXPECT_TRUE(pmm.zeroed_pages() >= pmm.free_pages() / 2);
            KTEST_EXPECT_EQUAL(kernel::mm::g_page_descriptors.count(kernel::mm::page_state::ZEROED),
                               pmm.zeroed_pages());
        }

        static kernel::mm::vm_paddr_t taken[256];
        size_t count = 0;
        for (auto& frame : taken) {
            KTEST_REQUIRE_VALUE(page, pmm.alloc());
            KTEST_EXPECT_TRUE(page_is_zeroed(page));
            KTEST_EXPECT_TRUE(page != other);
            frame = page;
            ++count;
            if (page == addr) { break; }
        }
        KTEST_EXPECT_EQUAL(taken[count - 1], addr);
        for (size_t i = 0; i < count; ++i) { pmm.free(taken[i]); }
        pmm.free(other);
        auto after = pmm.stats();
        KTEST_EXPECT_EQUAL(after.alloc_count, before.alloc_count + count + 2);
        KTEST_EXPECT_EQUAL(after.free_count, before.free_count + count + 2);
        KTEST_EXPECT_EQUAL(after.free_pages, before.free_pages);
    }
}
