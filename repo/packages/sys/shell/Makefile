.PHONY: pkg_get_source pkg_configure pkg_build pkg_install

pkg_get_source pkg_configure:
	@true

pkg_build:
	mkdir -p $(OBJ_DIR)
	cd $(LIVE_SOURCES) && $(MAKE) -j$(MAKE_JOBS) BUILD_DIR=$(BUILD_DIR) OBJ_DIR=$(OBJ_DIR) SYSROOT=$(SYSROOT)

pkg_install:
	mkdir -p $(D)/usr/share/initrd/bin $(D)/usr/share/initrd/etc
	cp $(OBJ_DIR)/shell.elf $(D)/usr/share/initrd/bin/
	cp $(LIVE_SOURCES)/shell.rc $(D)/usr/share/initrd/etc/
