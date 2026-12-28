#include "kernel/mm/vm_aspace.h"
#include "kernel/sched/ipc_buffer.h"
#include "kernel/testing/testing.h"

KTEST_MODULE("sched/ipc_buffer");

namespace { using namespace kernel::sched; }  // namespace

// The host suite covers range arithmetic and copying across noncontiguous frames.
// Here exercise real VMO mappings, including collision and reuse after unmapping.
KTEST_CASE(ipc_buffer_maps_and_reads_back) {
    kernel::mm::vm_aspace aspace;
    KTEST_REQUIRE_TRUE(aspace.init());
    KTEST_EXPECT_ALL(ipc_buffer::create(aspace, IPC_BUFFER_MAX_PAGES + 1, 0).is_err(),
                     ipc_buffer::create(aspace, 0, 0).is_err(),
                     ipc_buffer::create(aspace, 1, IPC_BUFFER_MAX_SLOTS).is_err());

    constexpr size_t page = KERNEL_MINIMUM_PAGE_SIZE;
    KTEST_UNWRAP(buffer, ipc_buffer::create(aspace, 3, 1));
    KTEST_EXPECT_ALL(buffer.valid(), buffer.size_bytes() == 3 * page,
                     buffer.user_base() == IPC_BUFFER_REGION_BASE + IPC_BUFFER_SLOT_BYTES);
    KTEST_UNWRAP(whole, buffer.range(0, 3 * page));
    for (uint8_t i = 0; i < 3; ++i) {
        auto chunk = whole.next();
        KTEST_REQUIRE_EQUAL(chunk.size(), page);
        for (auto byte : chunk) { KTEST_REQUIRE_EQUAL(byte, 0u); }
        chunk[0] = static_cast<uint8_t>(i + 1);
    }
    KTEST_EXPECT_TRUE(whole.next().empty());

    KTEST_UNWRAP(range, buffer.range(page - 11, page + 29));
    KTEST_EXPECT_EQUAL(range.next().size(), 11u);
    auto middle = range.next();
    auto tail   = range.next();
    KTEST_REQUIRE_EQUAL(middle.size(), page);
    KTEST_REQUIRE_EQUAL(tail.size(), 18u);
    KTEST_EXPECT_ALL(middle[0] == 2, tail[0] == 3, range.next().empty());
    KTEST_EXPECT_TRUE(ipc_buffer::create(aspace, 1, 1).is_err());
    KTEST_REQUIRE_TRUE(aspace.root().unmap(buffer.user_base(), buffer.size_bytes()).is_ok());
    KTEST_EXPECT_TRUE(ipc_buffer::create(aspace, 1, 1).is_ok());
}
