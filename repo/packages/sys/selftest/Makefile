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
	$(build_live) SRC_DIRS=foreground TARGET_EXEC=foreground.elf
	$(build_live) SRC_DIRS=boot OBJ_DIR=$(OBJ_DIR)/slow TARGET_EXEC=slow.elf
	$(build_live) SRC_DIRS=boot OBJ_DIR=$(OBJ_DIR)/silent TARGET_EXEC=silent.elf CPPFLAGS=-DREGISTER_ONLY
	$(build_live) SRC_DIRS=boot OBJ_DIR=$(OBJ_DIR)/early TARGET_EXEC=early.elf CPPFLAGS=-DEARLY_EXIT

pkg_install:
	mkdir -p $(D)/usr/share/initrd/bootstrap
	$(call install_program,$(PN).elf,bootstrap/$(PN).elf,manifest.json)
	cp $(OBJ_DIR)/writer.elf $(D)/usr/share/initrd/bootstrap/writer.elf
	cp $(OBJ_DIR)/slow/slow.elf $(OBJ_DIR)/silent/silent.elf $(OBJ_DIR)/early/early.elf $(D)/usr/share/initrd/bootstrap/
	$(call install_program,probe.elf,bin/probe,probe/manifest.json)
	$(call install_program,foreground.elf,tests/foreground,foreground/manifest.json)
	$(call install_program,foreground.elf,tests/denied,foreground/denied.json)
	$(call install_program,foreground.elf,tests/unavailable,foreground/unavailable.json)
