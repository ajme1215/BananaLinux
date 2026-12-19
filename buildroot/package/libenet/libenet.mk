################################################################################
#
# libenet
#
################################################################################

LIBENET_VERSION = 1.3.18
LIBENET_SITE = $(call github,lsalzman,enet,v$(LIBENET_VERSION))
LIBENET_LICENSE = MIT
LIBENET_LICENSE_FILES = LICENSE
LIBENET_AUTORECONF = YES
LIBENET_INSTALL_STAGING = YES
LIBENET_INSTALL_TARGET = NO
LIBENET_CONF_ENV = CFLAGS="$(TARGET_CFLAGS) -fPIC"
LIBENET_CONF_OPTS = --enable-static --disable-shared

$(eval $(autotools-package))
