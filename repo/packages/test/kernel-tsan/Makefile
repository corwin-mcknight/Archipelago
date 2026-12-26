# Host TSan lane: real-thread concurrency stress over ktl::atomic. Separate package from the host
# runner and the fuzzer because TSan cannot co-instrument with ASan or libFuzzer. Build tool: stays
# on the host, not installed into the sysroot.

CUSTOM_BUILD := yes
include $(FILESDIR)/../../shared/live.mk

KSRC   := $(LIVE_SOURCES)
OBJDIR := $(BUILD_DIR)/obj/test/kernel-tsan
TSAN_ATOMIC   := $(OBJDIR)/tsan-atomic
TSAN_LOG_RING := $(OBJDIR)/tsan-log-ring

INC_KERNEL := -I $(KSRC)/includes/std -I $(KSRC)/includes

# Kernel dialect (no exceptions/rtti, strict aliasing) but NOT -ffreestanding: this is a hosted driver
# whose main()/pthreads/stdio are the test harness, and -ffreestanding makes the compiler mangle main
# so the C runtime can't find it. The only code under test is the ktl::atomic header -- pure __atomic_*
# builtins TSan instruments identically with or without freestanding, so no fidelity is lost. Targets
# only lock-free KTL data structures; the sync primitives stay on the QEMU tier.
SAN   := -fsanitize=thread -fno-sanitize-recover=all
FLAGS := -std=c++20 -g -O1 -fno-exceptions -fno-rtti \
	-fno-omit-frame-pointer -fvisibility=hidden -fvisibility-inlines-hidden -fstrict-aliasing $(SAN)

ifeq ($(shell uname -s),Darwin)
HOST_LINK_FLAGS :=
else
HOST_LINK_FLAGS := -fuse-ld=lld
endif

pkg_build:
	mkdir -p $(OBJDIR)
	$(CXX) $(FLAGS) $(INC_KERNEL) $(HOST_LINK_FLAGS) $(KSRC)/tests/tsan/atomic_tsan.cpp -pthread -o $(TSAN_ATOMIC)
	$(CXX) $(FLAGS) $(INC_KERNEL) $(HOST_LINK_FLAGS) $(KSRC)/tests/tsan/log_ring_tsan.cpp -pthread -o $(TSAN_LOG_RING)

pkg_install:
	mkdir -p $(TOOL_INSTALL)/kernel-tsan
	cp $(TSAN_ATOMIC) $(TSAN_LOG_RING) $(TOOL_INSTALL)/kernel-tsan/
