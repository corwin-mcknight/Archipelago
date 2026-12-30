#pragma once

#include <kernel/sched/ipc_buffer.h>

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
