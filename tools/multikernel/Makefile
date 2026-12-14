# SPDX-License-Identifier: GPL-2.0
#
# Userspace helpers for the multikernel console.
#
#   mkfb       host side: take the DRM master and keep the shared framebuffer
#              on the panel, copying only the rows the spawn marked dirty
#   mkbridge   host side: bridge a UART to a spawn instance console and
#              append what the instance writes to the shared byte ring
#   mkdump     host side: inspect the shared header, ring counters and frames
#   mkfbfeed   spawn side: parse the ring as a VT stream and paint it
#
# The binaries are linked statically: the host side runs on Android, the spawn
# side runs from an initramfs, and neither is built against the other's libc.
#
#   make -C tools/multikernel headers
#   make -C tools/multikernel CROSS_COMPILE=riscv64-linux-gnu- all

KDIR		:= $(abspath $(CURDIR)/../..)
ARCH		?= riscv
HDRS		?= $(KDIR)/usr/include
OUT		?= $(CURDIR)/out

# CC defaults to "cc" in make itself, so ?= never picks up CROSS_COMPILE.
ifeq ($(origin CC),default)
CC		:= $(CROSS_COMPILE)gcc
endif
CFLAGS		+= -O2 -Wall -static

PROGS		:= mkfb mkbridge mkdump mkfbfeed
BINARIES	:= $(addprefix $(OUT)/,$(PROGS))

ifneq ($(filter-out clean,$(MAKECMDGOALS)),)
ifeq ($(wildcard $(HDRS)/drm/drm_mode.h),)
$(warning $(HDRS)/drm/drm_mode.h not found, run: make -C tools/multikernel headers)
endif
endif

all: $(BINARIES)

# mkfb needs the DRM uapi headers, and only this tree has the ones that match
# the kernel it will talk to.
headers:
	$(MAKE) -C $(KDIR) ARCH=$(ARCH) headers_install INSTALL_HDR_PATH=$(KDIR)/usr

$(OUT):
	mkdir -p $@

$(OUT)/mkfb: mkfb.c mkfb_shared.h | $(OUT)
	$(CC) $(CFLAGS) -I$(HDRS) -o $@ $<

$(OUT)/mkbridge: mkbridge.c mkfb_shared.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ $<

$(OUT)/mkdump: mkdump.c mkfb_shared.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ $<

$(OUT)/mkfbfeed: mkfbfeed.c mkfb_shared.h font8x16.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -rf $(OUT)

.PHONY: all headers clean
