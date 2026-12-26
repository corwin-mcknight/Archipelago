# Public kernel headers: the user/kernel contract, installed to /usr/include so user programs build
# against one copy of it instead of duplicating syscall numbers. Everything under includes/abi/ is
# public by definition; everything else in the kernel tree is not.

CUSTOM_BUILD := yes
include $(FILESDIR)/../../shared/live.mk

pkg_install:
	@echo "[plume] Installing $(CATEGORY)/$(PN)"
	mkdir -p $(D)/usr/include
	cp -r $(LIVE_SOURCES)/includes/abi $(D)/usr/include/
