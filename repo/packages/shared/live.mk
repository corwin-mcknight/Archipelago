# Keep nested Make invocations on Plume's package and board paths.
.PHONY: pkg_get_source pkg_configure pkg_build pkg_install
pkg_get_source pkg_configure:
	@true

build_live = $(MAKE) -C $(LIVE_SOURCES) -j$(MAKE_JOBS) BUILD_DIR=$(BUILD_DIR) OBJ_DIR=$(OBJ_DIR) SYSROOT=$(SYSROOT)

ifndef CUSTOM_BUILD
pkg_build:
	mkdir -p $(OBJ_DIR)
	$(build_live)
endif
