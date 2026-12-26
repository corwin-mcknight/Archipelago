# The user-mode self-check payload, loaded from the initrd by the userspace ELF loader. Built against the
# installed public ABI headers, so it depends on sys/kernel-headers being in the sysroot first.
#
# No board facts are compiled in, so unlike the kernel this builds once per architecture.

CUSTOM_BUILD := yes
include $(FILESDIR)/../../shared/live.mk

pkg_build:
	mkdir -p $(OBJ_DIR)
	$(build_live)
	$(build_live) SRC_DIRS=writer TARGET_EXEC=writer.elf
	$(build_live) SRC_DIRS=probe TARGET_EXEC=probe.elf

pkg_install:
	mkdir -p $(D)/usr/share/initrd/bootstrap
	cp $(OBJ_DIR)/$(PN).elf $(D)/usr/share/initrd/bootstrap/$(PN).elf
	cp $(OBJ_DIR)/writer.elf $(D)/usr/share/initrd/bootstrap/writer.elf
	mkdir -p $(D)/usr/share/initrd/bin
	cp $(OBJ_DIR)/probe.elf $(D)/usr/share/initrd/bin/probe.elf
