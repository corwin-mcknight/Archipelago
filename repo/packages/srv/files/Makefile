.PHONY: pkg_get_source pkg_configure pkg_build pkg_install

pkg_get_source pkg_configure:
	@true

pkg_build: files ramfs initrd_fs

.PHONY: files ramfs initrd_fs
files ramfs initrd_fs:
	mkdir -p $(OBJ_DIR)
	cd $(LIVE_SOURCES) && $(MAKE) -j$(MAKE_JOBS) BUILD_DIR=$(BUILD_DIR) OBJ_DIR=$(OBJ_DIR)/$@ SYSROOT=$(SYSROOT) TARGET_EXEC=$@.elf

pkg_install:
	mkdir -p $(D)/usr/share/initrd/bootstrap $(D)/usr/share/initrd/data $(D)/usr/include/fileservice
	cp $(OBJ_DIR)/files/files.elf $(OBJ_DIR)/ramfs/ramfs.elf $(OBJ_DIR)/initrd_fs/initrd_fs.elf $(D)/usr/share/initrd/bootstrap/
	cp $(LIVE_SOURCES)/file_service.txt $(D)/usr/share/initrd/data/
	cp $(LIVE_SOURCES)/hello.txt $(D)/usr/share/initrd/
	cp $(LIVE_SOURCES)/include/fileservice/protocol.h $(D)/usr/include/fileservice/
