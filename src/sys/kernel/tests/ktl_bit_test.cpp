#include <stdint.h>

#include <ktl/bit>

static_assert(ktl::is_power_of_two(uint32_t{1}));
static_assert(ktl::is_power_of_two(uint32_t{0x4000}));
static_assert(!ktl::is_power_of_two(uint32_t{0}));
static_assert(!ktl::is_power_of_two(uint32_t{3}));
static_assert(ktl::is_power_of_two(size_t{4096}));
static_assert(!ktl::is_power_of_two(size_t{4095}));
static_assert(ktl::is_power_of_two(uint64_t{1} << 47));

static_assert(ktl::align_up(uintptr_t{0x1000}, 0x1000) == uintptr_t{0x1000});
static_assert(ktl::align_up(uintptr_t{0x1001}, 0x1000) == uintptr_t{0x2000});
static_assert(ktl::align_up(uintptr_t{0x1FFF}, 0x1000) == uintptr_t{0x2000});
static_assert(ktl::align_up(uintptr_t{0x1234}, 0) == uintptr_t{0x1234});
static_assert(ktl::align_up(uintptr_t{0x1234}, 1) == uintptr_t{0x1234});

static_assert(ktl::align_down(uintptr_t{0x1FFF}, 0x1000) == uintptr_t{0x1000});
static_assert(ktl::align_down(uintptr_t{0x2000}, 0x1000) == uintptr_t{0x2000});
static_assert(ktl::align_down(uintptr_t{0x1234}, 0) == uintptr_t{0x1234});
static_assert(ktl::align_down(uintptr_t{0x1234}, 1) == uintptr_t{0x1234});
static_assert(ktl::align_up(uintptr_t{17}, 8) == 24);
static_assert(ktl::is_unsigned_v<decltype(ktl::align_up(uintptr_t{17}, 8))>);
