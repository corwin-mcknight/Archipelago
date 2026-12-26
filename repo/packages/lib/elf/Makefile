include $(FILESDIR)/../../shared/live.mk

pkg_install:
	mkdir -p $(D)/usr/lib $(D)/usr/include
	cp $(OBJ_DIR)/libelf.a $(D)/usr/lib/libelf.a
	cp -r $(LIVE_SOURCES)/include/elf $(D)/usr/include/
