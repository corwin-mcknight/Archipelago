CUSTOM_BUILD := yes
include $(FILESDIR)/../../shared/live.mk

pkg_install:
	@echo "[plume] Installing $(CATEGORY)/$(PN) for $(ARCH)"
	cp -r $(LIVE_SOURCES)/boot $(D)/
	cp $(LIVE_SOURCES)/$(ARCH).conf $(D)/limine.conf
