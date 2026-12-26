include $(FILESDIR)/../../shared/live.mk

pkg_install:
	mkdir -p $(D)/usr/lib $(D)/usr/include
	cp $(OBJ_DIR)/libinitrd.a $(D)/usr/lib/libinitrd.a
	cp -r $(LIVE_SOURCES)/include/initrd $(D)/usr/include/
