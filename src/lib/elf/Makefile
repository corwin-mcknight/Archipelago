ifneq ($(filter default undefined,$(origin CXX)),)
CXX := clang++
endif
ifneq ($(filter default undefined,$(origin AR)),)
AR := llvm-ar
endif
ARCH ?= x86_64
BUILD_DIR ?= ./
OBJ_DIR ?= $(BUILD_DIR)/obj/lib/elf
SYSROOT ?= $(BUILD_DIR)/sysroot
include $(SYSROOT)/usr/lib/arch.mk

override CXXFLAGS += -std=c++20 -g -Og -ffreestanding -fno-builtin -nostdlib -nostdinc++ -fno-stack-protector \
    -fno-exceptions -fno-rtti -fno-PIE -fno-PIC $(ARCH_FLAGS) -I include -I $(SYSROOT)/usr/include -MMD -MP
OBJS := $(OBJ_DIR)/parse.o $(OBJ_DIR)/manifest.o $(OBJ_DIR)/spawn.o

$(OBJ_DIR)/libelf.a: $(OBJS)
	$(AR) rcs $@ $(OBJS)

$(OBJ_DIR)/%.o: %.cpp
	mkdir -p $(OBJ_DIR)
	$(CXX) $(CXXFLAGS) -Wall -Wextra -c $< -o $@

-include $(OBJS:.o=.d)
