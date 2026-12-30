# Host TSan lane: real-thread concurrency stress. Separate package from the host
# runner and the fuzzer because TSan cannot co-instrument with ASan or libFuzzer. Build tool: stays
# on the host, not installed into the sysroot.

CUSTOM_BUILD := yes
include $(FILESDIR)/../../shared/live.mk

KSRC   := $(LIVE_SOURCES)
OBJDIR := $(BUILD_DIR)/obj/test/kernel-tsan
TSAN_ATOMIC   := $(OBJDIR)/tsan-atomic
TSAN_LOG_RING := $(OBJDIR)/tsan-log-ring
TSAN_ENTITLEMENT := $(OBJDIR)/tsan-entitlement
ENTITLEMENT_SRCS := $(KSRC)/tests/tsan/entitlement_tsan.cpp $(KSRC)/obj/entitlement.cpp $(KSRC)/obj/object.cpp \
	$(KSRC)/obj/type_registry.cpp $(KSRC)/obj/port.cpp $(KSRC)/mm/object_arena.cpp $(KSRC)/task/sync/lockdep.cpp

INC_KERNEL := -I $(KSRC)/includes/std -I $(KSRC)/includes

# Kernel dialect (no exceptions/rtti, strict aliasing) but NOT -ffreestanding: this is a hosted driver
# whose main()/pthreads/stdio are the test harness, and -ffreestanding makes the compiler mangle main
# so the C runtime cannot find it. The grant harness substitutes hosted contention for
# scheduler parking and disables per-CPU lockdep. Kernel locking runs in QEMU.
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
	$(CXX) $(FLAGS) -DNDEBUG $(INC_KERNEL) $(HOST_LINK_FLAGS) $(ENTITLEMENT_SRCS) -pthread -o $(TSAN_ENTITLEMENT)

pkg_install:
	mkdir -p $(TOOL_INSTALL)/kernel-tsan
	cp $(TSAN_ATOMIC) $(TSAN_LOG_RING) $(TSAN_ENTITLEMENT) $(TOOL_INSTALL)/kernel-tsan/
