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
#     make -C tools/multikernel spawnkernel
#     make -C tools/multikernel CROSS_COMPILE=riscv64-linux-gnu- spawn
#     The same fragment on the plain riscv defconfig instead of gki_defconfig,
#     for a kernel built in place rather than through Kleaf.  Here the spawn
#     side is what you came for, so `spawn` builds it, and it insists on
#     CONFIG_MKTTY=y and CONFIG_DMABUF_HEAPS=y in the tree's .config: without
#     the driver the instance boots with no console, and without the heap mkfb
#     has no /dev/dma_heap/multikernel to allocate the shared frame from.
#
# Both flows build the kernel with clang, LLVM=1, the same compiler the Kleaf
# build uses.  The K3 has the V extension and riscv64-linux-gnu-gcc does not
# accept -march=rv64imv, so a gcc build leaves TOOLCHAIN_HAS_V off, drops
# RISCV_ISA_V without a word, and produces a spawn kernel that differs from
# the one Android builds for no stated reason.  Put the AOSP clang on PATH:
#
#   export PATH=$(AOSP)/prebuilts/clang/host/linux-x86/clang-r596125/bin:$PATH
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

# A static riscv64 busybox for the spawn rootfs.  Built from the official
# busybox.net release tarball (downloaded on demand and SHA-256 verified) plus
# the config carried in $(SPAWN)/busybox/; the tarball itself is not tracked in
# git.  Override BUSYBOX=/path on the command line only for a quick local test;
# the default is built by the busybox target below.
BUSYBOX_SRC	:= $(SPAWN)/busybox
BUSYBOX_VER	:= 1.38.0
BUSYBOX_URL	:= https://busybox.net/downloads/busybox-$(BUSYBOX_VER).tar.bz2
BUSYBOX_SHA256	:= 34f9ea6ff8636f2c9241153b9114eefa9e65674a45318ae1ef95bb5f31c53bb2
BUSYBOX_TAR	:= $(OUT)/dl/busybox-$(BUSYBOX_VER).tar.bz2
BUSYBOX_CFG	:= $(BUSYBOX_SRC)/busybox.config
BUSYBOX		?= $(OUT)/busybox

# The kernel side is built with clang.  TOOLCHAIN=gcc still works for a quick
# check, but it cannot enable the V extension, so the config it resolves is not
# the one the board runs.
TOOLCHAIN	?= llvm
ifeq ($(TOOLCHAIN),gcc)
KBUILD_TC	:= CROSS_COMPILE=$(CROSS_COMPILE)
else
KBUILD_TC	:= LLVM=1
endif

# CC defaults to "cc" in make itself, so ?= never picks up CROSS_COMPILE.
ifeq ($(origin CC),default)
CC		:= $(CROSS_COMPILE)gcc
endif
CFLAGS		+= -O2 -Wall -static

HOST_PROGS	:= mkfb mkbridge mkdump mkkey

# Where the Android tree keeps its copy of the three host tools, the one an
# Android.bp builds into /vendor/bin.
ANDROID_MK_DIR	?= $(HOME)/k3_android_17/android/device/rise/common/multikernel
BINARIES	:= $(addprefix $(OUT)/,$(HOST_PROGS)) $(OUT)/mkfbfeed

NO_HEADER_GOALS	:= clean help headers k3config spawnconfig spawnkernel spawn \
		   check-spawn check-clang android board-dtbs host-tools busybox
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

# No DRM headers: this one only reads evdev and writes the tty.
$(OUT)/mkkey: mkkey.c | $(OUT)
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
# Both run with the same toolchain as the build, because the base config alone
# decides TOOLCHAIN_HAS_V: kbuild asks the compiler whether it takes
# -march=rv64imv, and only then does RISCV_ISA_V default to y.  Configure with
# gcc here and the tree ends up with no vector support even if it is compiled
# with clang afterwards.
#
# The fragment carries the subsystem enablement both bases need at that point
# (DMABUF_HEAPS, DRM/CRYPTO/BACKLIGHT as y, CMA under DMA_CMA, USB_DWC3,
# SCSI_UFSHCD, REMOTEPROC, the netfilter legacy chain), so neither base needs a
# follow-up pass to make the entries stick: merged into gki_defconfig the result
# is byte for byte the config Android has today, and merged into the plain
# defconfig every entry lands except REALTEK_PHY, which r8169 selects to y
# there.
#
# -m stops the script after the merge, and that is deliberate.  Without it the
# script finishes with `make alldefconfig`, which recomputes the whole config
# from defaults and throws most of the base away - measured 1635 symbols moved
# and 53 fragment entries dropped when applied to defconfig + k3_defconfig.
# The merge alone is complete; kbuild resolves it on the next make, which is
# also why there is no olddefconfig here.

k3config:
	$(MAKE) -C $(KDIR) ARCH=$(ARCH) $(KBUILD_TC) gki_defconfig
	cd $(KDIR) && ./scripts/kconfig/merge_config.sh -m -O . .config arch/riscv/configs/k3_defconfig
	@echo "config: gki_defconfig + k3_defconfig, as //common:kernel_riscv64_k3"

spawnconfig:
	$(MAKE) -C $(KDIR) ARCH=$(ARCH) $(KBUILD_TC) defconfig
	cd $(KDIR) && ./scripts/kconfig/merge_config.sh -m -O . .config arch/riscv/configs/k3_defconfig
	@echo "config: defconfig + k3_defconfig, for building in this tree"

# ------------------------------------------------------------------ kernel
#
# The in-tree build, for the spawn.  Same compiler and same flags as the Kleaf
# build so the two kernels are comparable; the config is the one spawnconfig
# left in $(KDIR)/.config.

spawnkernel: check-clang
	$(MAKE) -C $(KDIR) ARCH=$(ARCH) $(KBUILD_TC) -j$(shell nproc) Image dtbs
	@echo "kernel: $(KDIR)/arch/riscv/boot/Image"

check-clang:
ifeq ($(TOOLCHAIN),gcc)
	@echo "toolchain: gcc ($(CROSS_COMPILE)gcc) - no V extension, the config will not match Android"
else
	@command -v clang >/dev/null 2>&1 || { \
		echo "error: clang is not on PATH." >&2; \
		echo "       export PATH=<aosp>/prebuilts/clang/host/linux-x86/clang-r596125/bin:\$$PATH" >&2; \
		echo "       or run with TOOLCHAIN=gcc to accept a kernel without the V extension." >&2; \
		exit 1; }
	@command -v ld.lld >/dev/null 2>&1 || { \
		echo "error: ld.lld is not on PATH, LLVM=1 needs the whole clang bin directory." >&2; exit 1; }
endif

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

busybox: $(OUT)/busybox

$(BUSYBOX_TAR):
	mkdir -p $(dir $@)
	@ok=0; for i in 1 2 3; do \
		rm -f $@; \
		curl -fsSL --retry 5 --retry-delay 2 --connect-timeout 20 -o $@ $(BUSYBOX_URL) && { ok=1; break; }; \
		sleep 2; \
		done; [ "$$ok" = 1 ]
	echo "$(BUSYBOX_SHA256)  $@" | sha256sum -c -

$(OUT)/busybox: $(BUSYBOX_TAR) $(BUSYBOX_CFG) $(BUSYBOX_SRC)/build.sh | $(OUT)
	bash $(SPAWN)/busybox/build.sh $(OUT)/busybox $(BUSYBOX_TAR)


$(OUT)/init: $(SPAWN)/spawn_shell_init.c | $(OUT)
	$(CC) $(CFLAGS) -o $@ $<

$(OUT)/initramfs.cpio.gz: $(OUT)/init $(OUT)/mkfbfeed $(BUSYBOX) \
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

# Soong cannot read sources outside its own tree, so device/rise/common/
# multikernel in the Android tree carries a copy of the four files below and an
# Android.bp that builds mkfb, mkbridge and mkdump into /vendor/bin.  Those are
# bionic dynamic binaries of about 14 KB, against ~1 MB for the static glibc
# ones built here, and they are already in the image, so nothing has to be
# pushed to run them.  mkfbfeed is not part of that copy: it only ever runs
# Board deployment assets: the baseline resource split and the spawn0
# instance overlay.  The .dtb/.dtbo are what mk_up.sh writes to kernfs; keep
# them in the tree so a fresh flash does not depend on a scratch directory.
# AOSP's dtc is used: the host has no dtc installed.
DTC		?= $(HOME)/k3_android_17/android/prebuilts/misc/linux-x86/dtc/dtc
BOARD		:= $(CURDIR)/board
board-dtbs:
	$(DTC) -I dts -O dtb -o $(BOARD)/baseline.dtb $(BOARD)/baseline.dts
	$(DTC) -I dts -O dtb -o $(BOARD)/instance-create.dtbo $(BOARD)/instance-create.dts
	@echo "built $(BOARD)/baseline.dtb and instance-create.dtbo"

# kerf: minimal static riscv64 userspace for the multikernel kexec/reboot ABI.
# Built from source instead of depending on a scratch-tree binary; static so
# it runs before the spawn instance has any dynamic loader available.
# The binary is placed in board/kerf and picked up by mk_rebuild_all.sh.
host-tools:
	$(CC) -static -O2 -Wall -g -o $(BOARD)/kerf $(BOARD)/kerf.c
	@file $(BOARD)/kerf | grep -q 'RISC-V' || { \
		echo "error: kerf is not RISC-V; pass CROSS_COMPILE=riscv64-linux-gnu-" >&2; \
		exit 1; }
	@echo "built $(BOARD)/kerf"

# inside the spawn instance, out of the initramfs.
android:
	sh $(CURDIR)/android/sync-aosp.sh $(ANDROID_MK_DIR)

clean:
	@if ! rm -rf $(OUT) 2>/dev/null; then \
		echo "out/ has root-owned files, retrying with sudo"; \
		sudo -n rm -rf $(OUT); \
	fi
	@rm -rf $(OUT) 2>/dev/null || true

help:
	@echo "all            host tools (mkfb, mkbridge, mkdump) + mkfbfeed"
	@echo "headers        export this tree's uapi headers to usr/include"
	@echo "k3config       gki_defconfig + k3_defconfig (what Android uses)"
	@echo "spawnconfig    defconfig + k3_defconfig (build in this tree)"
	@echo "spawnkernel    Image + dtbs with clang, for the spawn"
	@echo "board-dtbs    compile baseline.dtb / instance-create.dtbo from board/*.dts"
	@echo "host-tools    build static riscv64 kerf from board/kerf.c"
	@echo "busybox        static riscv64 busybox from busybox.net $(BUSYBOX_VER) + $(SPAWN)/busybox/busybox.config"
	@echo "spawn          /init + initramfs for the spawn instance"
	@echo "android        copy the three host tools into the Android tree"
	@echo "clean          remove out/"

.PHONY: all headers k3config spawnconfig spawnkernel spawn check-spawn check-clang \
	android clean help host-tools board-dtbs busybox
