TARGET_EXEC ?= files.elf
BUILD_DIR ?= ./
OBJ_DIR ?= $(BUILD_DIR)/obj/srv/$(basename $(TARGET_EXEC))
SYSROOT ?= $(BUILD_DIR)/sysroot
ifeq ($(TARGET_EXEC),files.elf)
override SRCS := main.cpp
else
override SRCS := provider/main.cpp archive.cpp
USER_LIBS := $(SYSROOT)/usr/lib/libinitrd.a
CPPFLAGS += -DINITRD_PROVIDER=$(if $(filter initrd_fs.elf,$(TARGET_EXEC)),1,0)
endif
CPPFLAGS += -I include
include $(SYSROOT)/usr/lib/user.mk
