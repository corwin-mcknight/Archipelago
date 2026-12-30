# The boot-only init image, loaded through the kernel's fixed-layout bootstrap path. Built against the
# installed public ABI headers, so it depends on sys/kernel-headers being in the sysroot first.
#
# No board facts are compiled in, so unlike the kernel this builds once per architecture.

include $(FILESDIR)/../../shared/live.mk

pkg_install:
	mkdir -p $(D)/boot $(D)/usr/share/initrd/etc
	cp $(LIVE_SOURCES)/bootstrap.conf $(D)/usr/share/initrd/etc/bootstrap.conf
	cp $(OBJ_DIR)/$(PN).bin $(D)/boot/$(PN).bin
