include $(FILESDIR)/../../shared/live.mk

pkg_install:
	mkdir -p $(D)/usr/share/initrd/bin $(D)/usr/share/initrd/etc
	cp $(OBJ_DIR)/shell.elf $(D)/usr/share/initrd/bin/
	cp $(LIVE_SOURCES)/shell.rc $(D)/usr/share/initrd/etc/
