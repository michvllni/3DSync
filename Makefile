TARGET := 3DS

NAME := 3DSync

BUILD_DIR := build
OUTPUT_DIR := output
INCLUDE_DIRS := include
SOURCE_DIRS := source
ROMFS_DIR := romfs

LIBRARY_DIRS += $(DEVKITPRO)/libctru $(DEVKITPRO)/portlibs/armv6k $(DEVKITPRO)/portlibs/3ds
LIBRARIES += smb2 curl mbedtls mbedx509 mbedcrypto z ctru m

EXTRA_OUTPUT_FILES := 

# source/libs/inih/ini.{c,h} are upstream-verbatim, so inih's compile-time
# options are set here rather than by editing them.  Upstream's INI_MAX_LINE
# default of 200 is far too small: a pasted "Token=" is an OAuth access token
# and Google's run past a kilobyte, and an over-long line is cut at the buffer
# with its tail parsed as the next line -- the credential reaches the handler
# truncated, and the only complaint is a syntax error blamed on the fragment.
# A CACert= line is a CA certificate in base64, about 2.6 KB for an RSA-4096
# one and more for two, so the buffer holds 16 KB, and is on the heap rather
# than taking that much of the main thread's stack.  Not INI_ALLOW_REALLOC:
# its code does not compile as C++, which the host tests build ini.c as.
BUILD_FLAGS := -Wno-format-truncation -DINI_MAX_LINE=16384 -DINI_USE_STACK=0 \
	-DINI_INITIAL_ALLOC=16384

# getsockopt is wrapped for SO_ERROR, which libctru passes through in the
# console's own numbering; see source/utils/sockopt.cpp.  The build passes
# CXX_FLAGS to the link step as well, which is the only way
# buildtools/make_base offers to add a linker option; the compiler ignores
# -Wl, when it only compiles.
BUILD_FLAGS_CXX := -Wl,--wrap=getsockopt

# The version comes from source/version.h, not from `git describe`: the number
# on screen has to be a property of the source, so a shallow clone or a tarball
# build shows the same thing a tagged release does.  The release workflow checks
# the tag against this same line.
APP_VERSION := $(shell sed -n 's/^.*#define[[:space:]]*APP_VERSION[[:space:]]*"\([^"]*\)".*/\1/p' source/version.h)

ifeq ($(strip $(APP_VERSION)),)
    $(error Could not read APP_VERSION from source/version.h)
endif

VERSION_PARTS := $(subst ., ,$(APP_VERSION))

VERSION_MAJOR := $(word 1, $(VERSION_PARTS))
VERSION_MINOR := $(word 2, $(VERSION_PARTS))
VERSION_MICRO := $(word 3, $(VERSION_PARTS))

DESCRIPTION := Sync your saves
AUTHOR := michvllni

PRODUCT_CODE := CTR-K-SYNC
UNIQUE_ID := 0xF5555

BANNER_AUDIO := meta/audio_3ds.wav
BANNER_IMAGE := meta/banner_3ds.png
ICON := meta/icon_3ds.png

# INTERNAL #

include buildtools/make_base
