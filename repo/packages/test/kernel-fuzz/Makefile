# Host-only libFuzzer targets use separate instrumentation from kernel-testrunner.

CUSTOM_BUILD := yes
include $(FILESDIR)/../../shared/live.mk

KSRC   := $(LIVE_SOURCES)/sys/kernel
ELFSRC := $(LIVE_SOURCES)/lib/elf
OBJDIR := $(BUILD_DIR)/obj/test/kernel-fuzz
FUZZERS := fmt json elf-loader rbtree
FUZZ_SRC := $(KSRC)/tests/fuzz

INC_KERNEL := -I $(ELFSRC)/include -I $(KSRC)/includes/std -I $(KSRC)/includes

# Same amplifier dialect as the host runner, plus libFuzzer (brings coverage instrumentation and its
# own main()) and ASan/UBSan. The host is logic-authoritative, not the target ABI -- bare-metal codegen
# flags are dropped, matching kernel-testrunner.
SAN   := -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=all
FLAGS := -std=c++20 -g -O1 -ffreestanding -nostdinc++ -fno-builtin -fno-exceptions -fno-rtti \
	-fno-omit-frame-pointer -fvisibility=hidden -fvisibility-inlines-hidden -fstrict-aliasing $(SAN)

# Use LLVM's native linker on both hosts. Older Apple ld versions reject
# LLVM's libFuzzer-instrumented Mach-O objects (invalid r_symbolnum).
HOST_LINK_FLAGS := -fuse-ld=lld

fuzz = $(CXX) $(FLAGS) $(INC_KERNEL) $(HOST_LINK_FLAGS)

pkg_build:
	mkdir -p $(OBJDIR)
	$(fuzz) $(FUZZ_SRC)/fmt_fuzz.cpp $(KSRC)/core/std/stdlib.cpp -o $(OBJDIR)/fuzz-fmt
	$(fuzz) $(FUZZ_SRC)/json_escape_fuzz.cpp -o $(OBJDIR)/fuzz-json
	$(fuzz) $(ELFSRC)/tests/elf_loader_fuzz.cpp $(ELFSRC)/parse.cpp $(ELFSRC)/manifest.cpp -o $(OBJDIR)/fuzz-elf-loader
	$(fuzz) $(FUZZ_SRC)/rb_tree_fuzz.cpp -o $(OBJDIR)/fuzz-rbtree

pkg_install:
	mkdir -p $(TOOL_INSTALL)/kernel-fuzz
	cp $(addprefix $(OBJDIR)/fuzz-,$(FUZZERS)) $(TOOL_INSTALL)/kernel-fuzz/
