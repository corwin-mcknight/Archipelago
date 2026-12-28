#include <kernel/time.h>
#include <stdint.h>

using kernel::time_detail::divide_ceil;

static_assert(divide_ceil(0, 1000) == 0);
static_assert(divide_ceil(1, 1000) == 1);
static_assert(divide_ceil(1000, 1000) == 1);
static_assert(divide_ceil(1001, 1000) == 2);
static_assert(divide_ceil(UINT64_MAX, 1000) == UINT64_MAX / 1000 + 1);
