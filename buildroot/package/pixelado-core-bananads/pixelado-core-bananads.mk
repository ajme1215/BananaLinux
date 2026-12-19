################################################################################
#
# pixelado-core-bananads: Multiplayer-enabled BananaDS core (melonDS + ENet LAN,
# DS Download Play, fast-forward lockout, and menu-pause sync). Built from the
# SuperDrastic and melonDS commits pinned in pixelado-cores' upstream.lock with
# all patch layers from $(PIXELADO_CORES_DIR)/cores/nds/bananads/patches/ applied
# in release-build.sh order. Installed alongside stock /usr/bin/bananads as
# /usr/bin/pixelado-core-bananads (launched by /usr/libexec/banana/run-nds-mp).
#
################################################################################

PIXELADO_CORE_BANANADS_VERSION = e54aaa8e2693352ad9f33a0d3d75ea4b887f1957
PIXELADO_CORE_BANANADS_SITE = https://github.com/JorreFog/SuperDrastic.git
PIXELADO_CORE_BANANADS_SITE_METHOD = git
PIXELADO_CORE_BANANADS_SUBDIR = bananads
PIXELADO_CORE_BANANADS_LICENSE = GPL-3.0+
PIXELADO_CORE_BANANADS_LICENSE_FILES = bananads/LICENSE
PIXELADO_CORE_BANANADS_SUPPORTS_IN_SOURCE_BUILD = NO
PIXELADO_CORE_BANANADS_DEPENDENCIES = libdrm alsa-lib zlib libenet host-pkgconf

PIXELADO_CORE_BANANADS_MELONDS_VERSION = 906e9ebb27da8c6a715cd7abab4abfe8a8d29427
PIXELADO_CORE_BANANADS_EXTRA_DOWNLOADS = https://github.com/melonDS-emu/melonDS/archive/$(PIXELADO_CORE_BANANADS_MELONDS_VERSION).tar.gz

PIXELADO_CORES_DIR ?= $(BR2_EXTERNAL_BANANA_PATH)/../../pixelado-cores
PIXELADO_CORE_BANANADS_PATCH_ROOT = $(PIXELADO_CORES_DIR)/cores/nds/bananads/patches

define PIXELADO_CORE_BANANADS_MELONDS_EXTRACT
	mkdir -p $(@D)/melonds
	$(call suitable-extractor,$(PIXELADO_CORE_BANANADS_MELONDS_VERSION).tar.gz) \
		$(PIXELADO_CORE_BANANADS_DL_DIR)/$(PIXELADO_CORE_BANANADS_MELONDS_VERSION).tar.gz | \
		$(TAR) --strip-components=1 -C $(@D)/melonds $(TAR_OPTIONS) -
endef
PIXELADO_CORE_BANANADS_POST_EXTRACT_HOOKS += PIXELADO_CORE_BANANADS_MELONDS_EXTRACT

# Apply the three patch layers in exact release-build.sh order:
#   1. pixelado-cores patches/bananads/*.patch onto SuperDrastic root
#   2. upstream bananads/patches/melonds/*.patch onto melonds/
#   3. pixelado-cores patches/melonds/*.patch onto melonds/
define PIXELADO_CORE_BANANADS_APPLY_PATCHES
	@test -d "$(PIXELADO_CORE_BANANADS_PATCH_ROOT)/bananads" -a -d "$(PIXELADO_CORE_BANANADS_PATCH_ROOT)/melonds" || { \
		echo "ERROR: pixelado-cores patches not found at $(PIXELADO_CORE_BANANADS_PATCH_ROOT) (set PIXELADO_CORES_DIR=<path>)"; \
		exit 1; \
	}
	LC_COLLATE=C; export LC_COLLATE; \
	for p in "$(PIXELADO_CORE_BANANADS_PATCH_ROOT)"/bananads/*.patch; do \
		test -f "$$p" || { echo "ERROR: no bananads patches in $(PIXELADO_CORE_BANANADS_PATCH_ROOT)/bananads"; exit 1; }; \
		echo "Applying pixelado bananads patch $$(basename "$$p")"; \
		patch -p1 -N --no-backup-if-mismatch -d "$(@D)" < "$$p" || exit 1; \
	done
	$(APPLY_PATCHES) $(@D)/melonds $(@D)/bananads/patches/melonds \*.patch
	$(APPLY_PATCHES) $(@D)/melonds $(PIXELADO_CORE_BANANADS_PATCH_ROOT)/melonds \*.patch
endef
PIXELADO_CORE_BANANADS_POST_PATCH_HOOKS += PIXELADO_CORE_BANANADS_APPLY_PATCHES

PIXELADO_CORE_BANANADS_CONF_OPTS = \
	-DBANANADS_MELONDS_DIR=$(@D)/melonds \
	-DBANANADS_MELONDS_PATCHES=OFF \
	-DBANANADS_JIT=melonds \
	-DBANANADS_SDL=OFF \
	-DBANANADS_ALSA=ON \
	-DBANANADS_KMS=ON \
	-DBANANADS_LAN=ON \
	-DBANANADS_CPU=cortex-a55 \
	-DBANANADS_LTO=ON

ifeq ($(BR2_TOOLCHAIN_EXTERNAL),y)
PIXELADO_CORE_BANANADS_CONF_OPTS += \
	-DCMAKE_AR=$(TOOLCHAIN_EXTERNAL_CROSS)gcc-ar \
	-DCMAKE_RANLIB=$(TOOLCHAIN_EXTERNAL_CROSS)gcc-ranlib
endif

PIXELADO_CORE_BANANADS_MAKE_OPTS = bananads

define PIXELADO_CORE_BANANADS_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(PIXELADO_CORE_BANANADS_BUILDDIR)/bananads $(TARGET_DIR)/usr/bin/pixelado-core-bananads
endef

$(eval $(cmake-package))
