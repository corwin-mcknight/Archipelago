# Host-tier test runner package.
#
# Builds a native binary that runs kernel logic tests on the host under ASan/UBSan with fork-per-test
# isolation. This is a build tool: it stays on the host and is not installed into the sysroot.
#
# Two compile groups:
#   group A (code under test + the kernel logic it links against) -- the "amplifier": kernel
#     language/semantics flags mirrored, bare-metal ABI/codegen flags dropped, sanitizers on, NO
#     -ftrivial-auto-var-init so uninitialised reads are caught. Compiled with the kernel include path.
#   group B (harness) -- ordinary host C++; uses libc (fork/wait/longjmp/stdio). Compiled WITHOUT the
#     kernel <std> include path so its <cstdio>/<cstdlib> resolve to the system headers.

CUSTOM_BUILD := yes
include $(FILESDIR)/../../shared/live.mk

KSRC    := $(LIVE_SOURCES)/sys/kernel
ELFSRC  := $(LIVE_SOURCES)/lib/elf
INITRDSRC := $(LIVE_SOURCES)/lib/initrd
FILESSRC := $(LIVE_SOURCES)/srv/files
OBJDIR  := $(BUILD_DIR)/obj/test/kernel-testrunner
RUNNER  := $(OBJDIR)/host-test-runner

INC_KERNEL := -I $(OBJDIR) -I $(ELFSRC)/include -I $(INITRDSRC)/include -I $(FILESSRC)/include -I $(KSRC)/includes/std -I $(KSRC)/includes
INC_CRT    := -I $(LIVE_SOURCES)/lib/crt/include
INC_HOST   := -I $(KSRC)/includes

SAN := -fsanitize=address,undefined -fno-sanitize-recover=all

# Host line-coverage build (opt-in via COVERAGE=1 from tools/host-coverage.py). Only the amplifier
# group (kernel logic under test) is instrumented; the harness is not. Linked into the runner so the
# profile runtime is present; the runner flushes each forked child's counters before _exit.
COV_FLAGS :=
ifdef COVERAGE
COV_FLAGS := -fprofile-instr-generate -fcoverage-mapping
endif

# The host tier is logic-authoritative, NOT the target ABI: we deliberately do not pretend to be
# x86_64 here (this host may be aarch64). Both are LP64 little-endian, so the integer type model the
# logic depends on is identical; ABI/codegen fidelity is the QEMU tier's job.
AMP_FLAGS := -std=c++20 -g -O1 -ffreestanding -nostdinc++ -fno-builtin -fno-exceptions -fno-rtti \
	-fno-omit-frame-pointer -fvisibility=hidden -fvisibility-inlines-hidden \
	-fstrict-aliasing -Wstrict-aliasing=2 -Werror=unused-result -Werror=unused-value $(SAN) $(COV_FLAGS)

HARNESS_FLAGS := -std=c++20 -g -O1 -fno-omit-frame-pointer $(SAN) $(if $(COV_FLAGS),-DKTEST_HOST_COVERAGE,)

RUNNER_DIR := $(KSRC)/tests/runner
HOSTED_DIR := $(KSRC)/tests
FRAGMENT   := $(RUNNER_DIR)/ktests_brackets.ld

# Mach-O provides section boundary symbols; ELF needs the registry linker fragment.
ifeq ($(shell uname -s),Darwin)
HOST_LINK_FLAGS :=
else
HOST_LINK_FLAGS := -fuse-ld=lld -Wl,-T,$(FRAGMENT)
endif

# Every .cpp directly under tests/ is host-tier: the directory is the routing, so there is no list to
# keep in sync with the kernel build. Tests that need the kernel environment live in tests/freestanding/
# (compiled only by the kernel); the harness lives in tests/runner/ (compiled with host flags below).
HOSTED_SRCS := $(wildcard $(HOSTED_DIR)/*.cpp) $(LIVE_SOURCES)/sys/init/tests/bootstrap_test.cpp \
	$(LIVE_SOURCES)/sys/shell/tests/path_test.cpp $(LIVE_SOURCES)/lib/crt/tests/startup_test.cpp $(ELFSRC)/tests/elf_loader_test.cpp $(INITRDSRC)/tests/initrd_test.cpp $(FILESSRC)/tests/namespace_test.cpp

# Kernel logic the hosted tests link against, compiled with the amplifier. Pure data structures and
# freestanding helpers only -- anything hardware-coupled must be a freestanding (QEMU-tier) test instead.
# core/std/stdlib.cpp also supplies itoa for the formatter the assertion machinery uses.
SUPPORT_SRCS := $(KSRC)/core/std/stdlib.cpp $(KSRC)/obj/object.cpp $(KSRC)/obj/handle_table.cpp \
	$(KSRC)/obj/channel.cpp $(KSRC)/obj/socket.cpp $(KSRC)/obj/type_registry.cpp $(KSRC)/task/task.cpp \
	$(KSRC)/obj/registry_view.cpp $(KSRC)/syscalls/registry.cpp $(KSRC)/syscalls/channel.cpp \
	$(KSRC)/task/sync/execution_context.cpp $(KSRC)/task/sync/lockdep.cpp \
	$(KSRC)/task/sync/mutex.cpp $(ELFSRC)/parse.cpp $(ELFSRC)/manifest.cpp $(KSRC)/syscalls/handle.cpp $(KSRC)/syscalls/common.cpp $(KSRC)/task/ipc_range.cpp \
	$(KSRC)/obj/entitlement.cpp $(KSRC)/syscalls/grant.cpp \
	$(KSRC)/obj/port.cpp $(KSRC)/mm/slab_heap.cpp $(KSRC)/mm/object_arena.cpp \
	$(INITRDSRC)/reader.cpp $(FILESSRC)/archive.cpp

AMP_SRCS := $(HOSTED_SRCS) $(SUPPORT_SRCS)
# Preserve paths so obj/channel.cpp and syscalls/channel.cpp can share a basename.
AMP_OBJS := $(patsubst $(LIVE_SOURCES)/%.cpp,$(OBJDIR)/%.o,$(AMP_SRCS))

pkg_build:
	@echo "[plume] Building host test runner"
	mkdir -p $(OBJDIR)
	python3 $(FILESDIR)/../../shared/mantool.py compile $(ELFSRC)/tests/manifest.json $(OBJDIR)/manifest.bin
	python3 -c 'import sys; print(",".join(map(str, sys.stdin.buffer.read())))' < $(OBJDIR)/manifest.bin > $(OBJDIR)/manifest.inc
	@for src in $(AMP_SRCS); do \
		relative=$${src#$(LIVE_SOURCES)/}; \
		obj=$(OBJDIR)/$${relative%.cpp}.o; \
		mkdir -p "$${obj%/*}" || exit 1; \
		echo "  CXX (amplifier) $$src"; \
		$(CXX) $(AMP_FLAGS) $(INC_KERNEL) $(INC_CRT) -c $$src -o $$obj || exit 1; \
	done
	$(CC) -std=c11 -O1 -g -ffreestanding $(SAN) $(COV_FLAGS) $(INC_CRT) -c $(LIVE_SOURCES)/lib/crt/record.c -o $(OBJDIR)/record.o
	$(CXX) $(AMP_FLAGS) $(INC_KERNEL) $(INC_CRT) -Dmain=files_daemon_main -c $(FILESSRC)/main.cpp -o $(OBJDIR)/files_daemon.o
	$(CXX) $(AMP_FLAGS) $(INC_KERNEL) $(INC_CRT) -Dmain=ram_provider_main -DINITRD_PROVIDER=0 -c $(FILESSRC)/provider/main.cpp -o $(OBJDIR)/ram_provider.o
	$(CXX) $(AMP_FLAGS) $(INC_KERNEL) $(INC_CRT) -Dmain=initrd_provider_main -DINITRD_PROVIDER=1 -c $(FILESSRC)/provider/main.cpp -o $(OBJDIR)/initrd_provider.o
	$(CXX) $(HARNESS_FLAGS) $(INC_HOST) -c $(RUNNER_DIR)/host_runner.cpp -o $(OBJDIR)/host_runner.o
	$(CXX) $(SAN) $(COV_FLAGS) $(HOST_LINK_FLAGS) $(AMP_OBJS) $(OBJDIR)/record.o $(OBJDIR)/files_daemon.o $(OBJDIR)/ram_provider.o $(OBJDIR)/initrd_provider.o $(OBJDIR)/host_runner.o -o $(RUNNER)

pkg_install:
	@echo "[plume] Installing host test runner"
	mkdir -p $(TOOL_INSTALL)/kernel-testrunner
	cp $(RUNNER) $(TOOL_INSTALL)/kernel-testrunner/host-test-runner
