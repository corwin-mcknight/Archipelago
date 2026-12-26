# Host fuzz lane: libFuzzer over pure kernel parsers/serializers (demangler, ktl::format brace parser,
# JSON string escaper, both ELF parsers). A separate package from kernel-testrunner because the fuzzer/coverage
# instrumentation is its own build mode (ASan/fuzzer/TSan don't co-instrument). Build tool: stays on
# the host, not installed into the sysroot.

CUSTOM_BUILD := yes
include $(FILESDIR)/../../shared/live.mk

KSRC   := $(LIVE_SOURCES)/sys/kernel
ELFSRC := $(LIVE_SOURCES)/lib/elf
OBJDIR := $(BUILD_DIR)/obj/test/kernel-fuzz
FUZZERS := demangle fmt json elf elf-loader rbtree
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
	$(fuzz) $(FUZZ_SRC)/demangle_fuzz.cpp $(KSRC)/crash/demangle.cpp -o $(OBJDIR)/fuzz-demangle
	$(fuzz) $(FUZZ_SRC)/fmt_fuzz.cpp $(KSRC)/core/std/stdlib.cpp -o $(OBJDIR)/fuzz-fmt
	$(fuzz) $(FUZZ_SRC)/json_escape_fuzz.cpp -o $(OBJDIR)/fuzz-json
	$(fuzz) $(FUZZ_SRC)/elf_symbols_fuzz.cpp $(KSRC)/crash/symbols.cpp -o $(OBJDIR)/fuzz-elf
	$(fuzz) $(ELFSRC)/tests/elf_loader_fuzz.cpp $(ELFSRC)/parse.cpp -o $(OBJDIR)/fuzz-elf-loader
	$(fuzz) $(FUZZ_SRC)/rb_tree_fuzz.cpp -o $(OBJDIR)/fuzz-rbtree

pkg_install:
	mkdir -p $(TOOL_INSTALL)/kernel-fuzz
	cp $(addprefix $(OBJDIR)/fuzz-,$(FUZZERS)) $(TOOL_INSTALL)/kernel-fuzz/
