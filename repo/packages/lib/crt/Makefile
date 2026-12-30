# The user-program C runtime: _start, syscall stubs, the user linker script, and the sys.h
# surface, installed as a static archive next to the public ABI headers. Deliberately not a libc.
#
# No board facts are compiled in, so like init this builds once per architecture.

include $(FILESDIR)/../../shared/live.mk

pkg_install:
	mkdir -p $(D)/usr/lib $(D)/usr/include
	cp $(OBJ_DIR)/libcrt.a $(D)/usr/lib/libcrt.a
	cp $(addprefix $(LIVE_SOURCES)/,user.ld user.mk arch.mk) $(D)/usr/lib/
	cp $(addprefix $(LIVE_SOURCES)/include/,sys.h snapshot.h streams.h startup.h) $(D)/usr/include/
