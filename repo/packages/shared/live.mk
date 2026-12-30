# Keep nested Make invocations on Plume's package and board paths.
.PHONY: pkg_get_source pkg_configure pkg_build pkg_install
pkg_get_source pkg_configure:
	@true

build_live = $(MAKE) -C $(LIVE_SOURCES) -j$(MAKE_JOBS) BUILD_DIR=$(BUILD_DIR) OBJ_DIR=$(OBJ_DIR) SYSROOT=$(SYSROOT)

# Install a normal program from its linked image and a human-readable descriptor.
# Keep build outputs untouched so editing the descriptor never requires a relink.
define install_program
	mkdir -p $(dir $(D)/usr/share/initrd/$(2))
	cp $(OBJ_DIR)/$(1) $(D)/usr/share/initrd/$(2)
	python3 $(FILESDIR)/../../shared/mantool.py attach $(D)/usr/share/initrd/$(2) $(LIVE_SOURCES)/$(3)
endef

ifndef CUSTOM_BUILD
pkg_build:
	mkdir -p $(OBJ_DIR)
	$(build_live)
endif
