# SPDX-License-Identifier: GPL-2.0
#
# Userspace helpers for the multikernel console.
#
# Host side, runs on Android against the DRM device and the shared region:
#   mkfb       take the DRM master and keep the shared framebuffer on the panel
#   mkbridge   bridge a UART to an instance console and append to the ring
#   mkdump     inspect the shared header, ring counters and frames
#
# Spawn side, runs from the initramfs inside the instance:
#   mkfbfeed   parse the ring as a VT stream and paint the text grid
#   init       mount the pseudo filesystems, start mkfbfeed, respawn the shell
#
# The two sides belong to different builds on purpose.
#
#   Android / Kleaf
#     cd $(KDIR)/../../k3_kernel_ws
#     tools/bazel build //common:kernel_riscv64_k3
#     BUILD.bazel asks kbuild for Image/Image.gz/modules only, and no part of
#     the kernel build refers to this Makefile, so that flow produces neither
#     /init nor an initramfs.  It builds the kernel the host boots and hands to
#     the spawn; the spawn side is not needed to produce it.
#
#   standalone, in this tree
#     make -C tools/multikernel spawnconfig
#     make -C $(KDIR) ARCH=riscv -j$(nproc) Image dtbs modules
#     make -C tools/multikernel CROSS_COMPILE=riscv64-linux-gnu- spawn
#     The same fragment on the plain riscv defconfig instead of gki_defconfig,
#     for a kernel built in place rather than through Kleaf.  Here the spawn
#     side is what you came for, so `spawn` builds it, and it insists on
#     CONFIG_MKTTY=y and CONFIG_DMABUF_HEAPS=y in the tree's .config: without
#     the driver the instance boots with no console, and without the heap mkfb
#     has no /dev/dma_heap/multikernel to allocate the shared frame from.
#
# The binaries are linked statically: the host side runs on Android, the spawn
# side from an initramfs, and neither shares the other's libc.
#
#   make -C tools/multikernel headers
#   make -C tools/multikernel CROSS_COMPILE=riscv64-linux-gnu- all
#   make -C tools/multikernel CROSS_COMPILE=riscv64-linux-gnu- spawn

KDIR		:= $(abspath $(CURDIR)/../..)
ARCH		?= riscv
HDRS		?= $(KDIR)/usr/include
OUT		?= $(CURDIR)/out
SPAWN		:= $(CURDIR)/spawn
ROOT		:= $(OUT)/spawn/root

# A static riscv64 busybox for the spawn rootfs.  Not carried in the tree: it is
# a build product, 1.9 MB of it.
BUSYBOX		?=

# CC defaults to "cc" in make itself, so ?= never picks up CROSS_COMPILE.
ifeq ($(origin CC),default)
CC		:= $(CROSS_COMPILE)gcc
endif
CFLAGS		+= -O2 -Wall -static

HOST_PROGS	:= mkfb mkbridge mkdump
BINARIES	:= $(addprefix $(OUT)/,$(HOST_PROGS)) $(OUT)/mkfbfeed

NO_HEADER_GOALS	:= clean help headers k3config spawnconfig spawn check-spawn
ifneq ($(filter-out $(NO_HEADER_GOALS),$(MAKECMDGOALS)),)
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

# ---------------------------------------------------------------- k3 config
#
# k3_defconfig is a fragment, not a defconfig.  It carries the board deltas and
# expects a base under it; on its own it configures nothing, because
# `make k3_defconfig` replaces .config rather than merging, and the settings
# MULTIKERNEL/MKTTY depend on (KEXEC_CORE, MEMORY_HOTPLUG/HOTREMOVE,
# CONTIG_ALLOC, OF_EARLY_FLATTREE) come from the base.
#
# Two bases work, and both are produced the same way: make the base, then merge
# the fragment into it with merge_config.sh, the script Kleaf's
# post_defconfig_fragments runs for //common:kernel_riscv64_k3.
#
#   k3config     gki_defconfig + k3_defconfig, the config Android builds
#   spawnconfig  defconfig + k3_defconfig, for a kernel built in this tree
#
# The fragment carries the subsystem enablement both bases need at that point
# (DMABUF_HEAPS, DRM/CRYPTO/BACKLIGHT as y, CMA under DMA_CMA, USB_DWC3,
# SCSI_UFSHCD, REMOTEPROC, the netfilter legacy chain), so neither base needs a
# follow-up pass to make the entries stick: merged into gki_defconfig the result
# is byte for byte the config Android has today, and merged into the plain
# defconfig every entry lands except REALTEK_PHY, which r8169 selects to y
# there, and RISCV_ISA_V_UCOPY_THRESHOLD, which needs a toolchain with the V
# extension.
#
# -m stops the script after the merge, and that is deliberate.  Without it the
# script finishes with `make alldefconfig`, which recomputes the whole config
# from defaults and throws most of the base away - measured 1635 symbols moved
# and 53 fragment entries dropped when applied to defconfig + k3_defconfig.
# The merge alone is complete; kbuild resolves it on the next make, which is
# also why there is no olddefconfig here.

k3config:
	$(MAKE) -C $(KDIR) ARCH=$(ARCH) gki_defconfig
	cd $(KDIR) && ./scripts/kconfig/merge_config.sh -m -O . .config arch/riscv/configs/k3_defconfig
	@echo "config: gki_defconfig + k3_defconfig, as //common:kernel_riscv64_k3"

spawnconfig:
	$(MAKE) -C $(KDIR) ARCH=$(ARCH) defconfig
	cd $(KDIR) && ./scripts/kconfig/merge_config.sh -m -O . .config arch/riscv/configs/k3_defconfig
	@echo "config: defconfig + k3_defconfig, for building in this tree"

# ------------------------------------------------------------------- spawn

spawn: check-spawn $(OUT)/initramfs.cpio.gz
	@echo "initramfs: $(OUT)/initramfs.cpio.gz"

check-spawn:
	@test -f $(KDIR)/.config || { \
		echo "error: $(KDIR)/.config is missing."; \
		echo "       run: make -C tools/multikernel spawnconfig"; exit 1; }
	@grep -q '^CONFIG_MKTTY=y' $(KDIR)/.config || { \
		echo "error: CONFIG_MKTTY is not enabled in $(KDIR)/.config."; \
		echo "       the spawn side only makes sense for a kernel built with"; \
		echo "       k3_defconfig merged in, see spawnconfig."; \
		echo "       a Kleaf build keeps its config under out/, it does not"; \
		echo "       produce a spawn initramfs."; exit 1; }
	@grep -q '^CONFIG_DMABUF_HEAPS=y' $(KDIR)/.config || { \
		echo "error: CONFIG_DMABUF_HEAPS is not enabled in $(KDIR)/.config."; \
		echo "       without it kernel/multikernel/dma_heap.o is not built,"; \
		echo "       so there is no /dev/dma_heap/multikernel for mkfb to"; \
		echo "       allocate the shared frame from."; \
		echo "       run: make -C tools/multikernel spawnconfig"; exit 1; }
	@test -n "$(BUSYBOX)" || { \
		echo "error: set BUSYBOX=/path/to/static-riscv64-busybox"; exit 1; }
	@test -x "$(BUSYBOX)" || { \
		echo "error: $(BUSYBOX) is not executable"; exit 1; }

$(OUT)/init: $(SPAWN)/spawn_shell_init.c | $(OUT)
	$(CC) $(CFLAGS) -o $@ $<

$(OUT)/initramfs.cpio.gz: $(OUT)/init $(OUT)/mkfbfeed \
			  $(SPAWN)/pack_initramfs.py \
			  $(SPAWN)/rootfs/etc/profile $(SPAWN)/rootfs/etc/motd
	rm -rf $(ROOT)
	mkdir -p $(ROOT)/bin $(ROOT)/sbin $(ROOT)/etc \
		 $(ROOT)/proc $(ROOT)/sys $(ROOT)/dev $(ROOT)/tmp $(ROOT)/root
	install -m 0755 $(BUSYBOX) $(ROOT)/bin/busybox
	ln -sf busybox $(ROOT)/bin/sh
	install -m 0755 $(OUT)/init $(ROOT)/init
	install -m 0755 $(OUT)/mkfbfeed $(ROOT)/bin/mkfbfeed
	install -m 0644 $(SPAWN)/rootfs/etc/profile $(ROOT)/etc/profile
	install -m 0644 $(SPAWN)/rootfs/etc/motd $(ROOT)/etc/motd
	python3 $(SPAWN)/pack_initramfs.py $(ROOT) $@
	gzip -t $@

clean:
	rm -rf $(OUT)

help:
	@echo "all            host tools (mkfb, mkbridge, mkdump) + mkfbfeed"
	@echo "headers        export this tree's uapi headers to usr/include"
	@echo "k3config       gki_defconfig + k3_defconfig (what Android uses)"
	@echo "spawnconfig    defconfig + k3_defconfig (build in this tree)"
	@echo "spawn          /init + initramfs for the spawn instance"
	@echo "clean          remove out/"

.PHONY: all headers k3config spawnconfig spawn check-spawn clean help
