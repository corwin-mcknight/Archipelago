#include <kernel/sched/ipc_buffer.h>
#include <kernel/testing/test_objects.h>
#include <kernel/testing/testing.h>

#include "../syscalls/internal.h"

namespace kernel::testing {

// Supply frame addresses directly to test range arithmetic without a VM address space.
struct IpcBufferFixture {
    static constexpr size_t PAGE = KERNEL_MINIMUM_PAGE_SIZE;
    alignas(PAGE) uint8_t frames[3][PAGE]{};
    sched::ipc_buffer buffer;

    IpcBufferFixture() {
        buffer.m_pages     = 2;
        buffer.m_frames[0] = reinterpret_cast<uintptr_t>(frames[0]);
        buffer.m_frames[1] = reinterpret_cast<uintptr_t>(frames[2]);
    }
};

}  // namespace kernel::testing

KTEST_MODULE("sched/ipc_range");

using kernel::testing::IpcBufferFixture;

KTEST_CASE(ipc_range_copies_across_noncontiguous_frames) {
    constexpr size_t page = IpcBufferFixture::PAGE;
    IpcBufferFixture fixture;
    auto& first                = fixture.frames[0];
    auto& second               = fixture.frames[2];
    constexpr uint8_t source[] = {11, 22, 33, 44};
    first[page - 3]            = 55;
    fixture.frames[1][0]       = 66;
    second[2]                  = 77;

    KTEST_UNWRAP(range, fixture.buffer.range(page - 2, sizeof(source)));
    auto cursor = range;
    auto tail   = cursor.next();
    auto head   = cursor.next();
    KTEST_EXPECT_ALL(tail.size() == 2, tail.data() == first + page - 2, head.size() == 2, head.data() == second,
                     cursor.next().empty(), cursor.size() == 0);

    range.write(source, sizeof(source));
    KTEST_EXPECT_ALL(first[page - 3] == 55, first[page - 2] == 11, first[page - 1] == 22, fixture.frames[1][0] == 66,
                     second[0] == 33, second[1] == 44, second[2] == 77);

    // Change one backing page before reading to check that reads use the live mapping.
    second[0]             = 88;
    uint8_t destination[] = {0, 0, 0, 99};
    range.read(destination, 3);
    KTEST_EXPECT_ALL(destination[0] == 11, destination[1] == 22, destination[2] == 88, destination[3] == 99,
                     range.size() == sizeof(source));
}

KTEST_CASE(ipc_range_checks_empty_and_out_of_bounds_ranges) {
    IpcBufferFixture fixture;
    const size_t size = fixture.buffer.size_bytes();
    KTEST_UNWRAP(empty, fixture.buffer.range(size, 0));
    KTEST_EXPECT_ALL(empty.size() == 0, empty.next().empty());

    KTEST_EXPECT_ERR(fixture.buffer.range(size, 1), ktl::errc::out_of_range);
    KTEST_EXPECT_ERR(fixture.buffer.range(size + 1, 0), ktl::errc::out_of_range);
    KTEST_EXPECT_ERR(fixture.buffer.range(size - 1, UINT64_MAX), ktl::errc::out_of_range);
    KTEST_EXPECT_ERR(fixture.buffer.range(UINT64_MAX, 1), ktl::errc::out_of_range);
    const kernel::sched::ipc_buffer uninitialized;
    KTEST_EXPECT_ERR(uninitialized.range(0, 0), ktl::errc::out_of_range);
}

KTEST_CASE(ipc_range_install_pair_publishes_both_handles_or_neither) {
    using namespace kernel::testing;
    using namespace kernel::obj;
    register_all_test_types();
    IpcBufferFixture fixture;
    HandleTable table;
    constexpr uint64_t sentinel[] = {UINT64_MAX, UINT64_MAX};
    KTEST_UNWRAP(output, fixture.buffer.range(IpcBufferFixture::PAGE - sizeof(uint64_t), sizeof(sentinel)));
    output.write(sentinel, sizeof(sentinel));
    auto first  = ktl::make_ref<TestObjA>();
    auto second = ktl::make_ref<TestObjB>();
    uint64_t handles[2]{};
    for (unsigned missing = 0; missing < 2; ++missing) {
        ktl::ref<Object> a = first;
        ktl::ref<Object> b = second;
        if (missing == 0) {
            a.reset();
        } else {
            b.reset();
        }
        KTEST_EXPECT_EQUAL(kernel::syscalls::install_pair(table, a, b, RIGHT_READ, output),
                           static_cast<uint64_t>(ktl::errc::null_argument));
        output.read(handles, sizeof(handles));
        KTEST_EXPECT_ALL(table.count() == 0, handles[0] == sentinel[0], handles[1] == sentinel[1]);
    }
    KTEST_EXPECT_EQUAL(kernel::syscalls::install_pair(table, first, second, RIGHT_READ, output), 0u);
    output.read(handles, sizeof(handles));
    KTEST_UNWRAP(a, table.get<TestObjA>(unpack_handle(handles[0]), RIGHT_READ));
    KTEST_UNWRAP(b, table.get<TestObjB>(unpack_handle(handles[1]), RIGHT_READ));
    KTEST_EXPECT_ALL(a == first, b == second, table.count() == 2);
    KTEST_EXPECT_ERR(table.verify(unpack_handle(handles[0]), RIGHT_WRITE), ktl::errc::rights_violation);
}
