# The user-mode self-check payload, loaded from the initrd by the userspace ELF loader. Built against the
# installed public ABI headers, so it depends on sys/kernel-headers being in the sysroot first.
#
# No board facts are compiled in, so unlike the kernel this builds once per architecture.

.PHONY: pkg_get_source pkg_configure pkg_build pkg_install

pkg_get_source:
	@true

pkg_configure:
	@true

pkg_build:
	@echo "[plume] Building $(CATEGORY)/$(PN)"
	mkdir -p $(OBJ_DIR)
	cd $(LIVE_SOURCES) && $(MAKE) -j$(MAKE_JOBS) BUILD_DIR=$(BUILD_DIR) OBJ_DIR=$(OBJ_DIR) SYSROOT=$(SYSROOT)
	cd $(LIVE_SOURCES) && $(MAKE) -j$(MAKE_JOBS) BUILD_DIR=$(BUILD_DIR) OBJ_DIR=$(OBJ_DIR) SYSROOT=$(SYSROOT) SRC_DIRS=writer TARGET_EXEC=writer.elf
	cd $(LIVE_SOURCES) && $(MAKE) -j$(MAKE_JOBS) BUILD_DIR=$(BUILD_DIR) OBJ_DIR=$(OBJ_DIR) SYSROOT=$(SYSROOT) SRC_DIRS=probe TARGET_EXEC=probe.elf

pkg_install:
	@echo "[plume] Installing $(CATEGORY)/$(PN)"
	mkdir -p $(D)/usr/share/initrd/bootstrap
	cp $(OBJ_DIR)/$(PN).elf $(D)/usr/share/initrd/bootstrap/$(PN).elf
	cp $(OBJ_DIR)/writer.elf $(D)/usr/share/initrd/bootstrap/writer.elf
	mkdir -p $(D)/usr/share/initrd/bin
	cp $(OBJ_DIR)/probe.elf $(D)/usr/share/initrd/bin/probe.elf
