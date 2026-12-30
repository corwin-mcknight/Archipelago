CUSTOM_BUILD := yes
include $(FILESDIR)/../../shared/live.mk

pkg_build: files ramfs initrd_fs

.PHONY: files ramfs initrd_fs
files ramfs initrd_fs:
	mkdir -p $(OBJ_DIR)
	cd $(LIVE_SOURCES) && $(MAKE) -j$(MAKE_JOBS) BUILD_DIR=$(BUILD_DIR) OBJ_DIR=$(OBJ_DIR)/$@ SYSROOT=$(SYSROOT) TARGET_EXEC=$@.elf

pkg_install:
	mkdir -p $(D)/usr/share/initrd/bootstrap $(D)/usr/share/initrd/data $(D)/usr/include/fileservice
	$(call install_program,files/files.elf,bootstrap/files.elf,manifest.json)
	cp $(OBJ_DIR)/ramfs/ramfs.elf $(OBJ_DIR)/initrd_fs/initrd_fs.elf $(D)/usr/share/initrd/bootstrap/
	cp $(LIVE_SOURCES)/file_service.txt $(D)/usr/share/initrd/data/
	cp $(LIVE_SOURCES)/hello.txt $(D)/usr/share/initrd/
	cp $(LIVE_SOURCES)/include/fileservice/protocol.h $(D)/usr/include/fileservice/
