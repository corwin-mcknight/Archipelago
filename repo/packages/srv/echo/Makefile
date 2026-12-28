# The echo server, loaded from the initrd. Built in C against the installed public
# ABI headers and the lib/crt runtime, so it depends on both being in the sysroot first.
#
# No board facts are compiled in, so like init this builds once per architecture.

include $(FILESDIR)/../../shared/live.mk

pkg_install:
	mkdir -p $(D)/usr/share/initrd/bootstrap
	cp $(OBJ_DIR)/$(PN).elf $(D)/usr/share/initrd/bootstrap/$(PN).elf
