# Multikernel console tools

Userspace side of the console that `drivers/tty/mktty.c` exposes to a spawn
instance, and the helpers that put it on a panel.

| file | runs on | role |
|---|---|---|
| `mkfb.c` | host | takes the DRM master, keeps the shared framebuffer on the panel |
| `mkbridge.c` | host | bridges a UART to an instance console, appends its output to the shared ring, answers the terminal |
| `mkkey.c` | host | hands the board's own keyboard to the console, and gives it back |
| `mkdump.c` | host | dumps the shared header, the ring counters and the frames |
| `mkfbfeed.c` | spawn | parses the ring as a VT stream and paints the text grid |
| `spawn/spawn_shell_init.c` | spawn | PID 1: mounts the pseudo filesystems, starts the feed, respawns the shell |
| `spawn/pack_initramfs.py` | host | packs the spawn rootfs into a gzipped newc cpio |
| `spawn/rootfs/` | spawn | `/etc/profile`, `/etc/motd` of the initramfs |
| `mkfb_shared.h` | both | layout of the shared allocation |
| `font8x16.h` | spawn | 8x16 glyphs, extracted from a PSF console font by `mkfont.py` |
| `android/sync-aosp.sh` | host | copies the host tools into the Android tree |

The host allocates one region from its multikernel DMA heap and passes the
physical address on the spawn kernel command line:

	mkfb=<phys>,<size>,<w>,<h>

	0x0000  struct mkfb_hdr
	0x1000  console byte ring (32 KiB): host writes, spawn reads
	0x10000 frame 0, then frame 1

The spawn publishes a frame by bumping `seq` and setting `frame`; the host
copies only the rows marked in `dirty_y0/y1` into both DRM buffers, flips, and
writes back `ack`.  A frame is only published when something was drawn, so an
idle console costs nothing.

Both sides reach the region through `/dev/mem`: a dmabuf mapping of the same
pages is not coherent with it, and writing through that pfnmap needs byte
access, not `memcpy()`.

## Build

Static binaries, so they run from an Android host and from an initramfs.

Host side:

	make -C tools/multikernel headers
	make -C tools/multikernel CROSS_COMPILE=riscv64-linux-gnu- all

`headers` exports the uapi headers this tree ships (`drm.h`, `drm_mode.h`)
into `usr/include`; `mkfb` must be built against those, not the build host's.

Spawn side, the initramfs that boots as PID 1 inside the instance:

	make -C tools/multikernel spawnconfig
	make -C tools/multikernel CROSS_COMPILE=riscv64-linux-gnu- \
		BUSYBOX=/path/to/static-riscv64-busybox spawn

That writes `out/initramfs.cpio.gz`: busybox plus `/init`, `/bin/mkfbfeed`,
`/etc/profile` and `/etc/motd`.  Busybox is a 1.6 MB build product and is not
carried in the tree, so it is passed in.

The two compilers are not the same compiler, and that is intentional:
`riscv64-linux-gnu-gcc` builds these static user binaries, while everything on
the kernel side is built with clang.  See the next section for why.

## The four host tools are also in the Android image

`mkfb`, `mkbridge`, `mkdump` and `mkkey` are built by the Android tree as
well, so they are in `/vendor/bin` from boot instead of having to be pushed
first:

	cd <aosp> && m mkfb mkbridge mkdump mkkey

Those are bionic dynamic binaries, about 14 KB each, against ~1 MB for the
static glibc ones this Makefile produces.  Both work on the board; the static
ones stay because they also run from an initramfs and from a plain shell with
no vendor partition mounted.

Soong cannot compile sources outside its own tree, so
`device/rise/common/multikernel` carries a copy of the five files and a small
`Android.bp`.  After changing them here, refresh that copy:

	make -C tools/multikernel android

`mkfbfeed` is not part of that copy.  It only ever runs inside the spawn
instance, out of the initramfs.

## The board's own keyboard can drive the console

A UART is not the only way in.  `mkkey` listens on the keyboard that is
plugged into the board and only takes it when the console should get the keys:

	Ctrl+Alt+M	grab or release, from either side
	Esc Esc		release, while the console has the keys
	Ctrl+]		release, same thing

	mkkey ctl toggle	what a launcher icon would call
	mkkey list		which device it would use

EVIOCGRAB is what makes it exclusive: while it is held Android sees no key
events from that device at all, and when it is dropped Android carries on from
where the stream is.  Esc alone cannot be the release key, every arrow key
starts with one, so it is two of them within half a second.

The keys do not go to `/dev/mktty`.  Only one connection on that device
receives the console output and it is the most recently bound one, so a second
connection would silently take the panel's text away the moment it opened.
`mkbridge` keeps the single connection and listens on
`/data/local/tmp/mk/mkbridge.sock` for input; `mkkey` is one client of it, and
`mkkey ctl` is another way in for anything that cannot hold a keyboard.

## busybox asks the terminal where the cursor is, and waits

`ESC[6n` is the one thing that has to be answered.  busybox's line editor
sends it on every redraw and reads the reply before it does anything else.  A
serial terminal answers it; the panel cannot, it only paints.  Unanswered, the
very first key press disappears into that read and the console sits there: it
is not hung, it is waiting.

So `mkbridge` answers it.  It already forwards every byte the instance writes,
so it follows them the way a terminal would - CR, LF, BS, TAB, wrapping at the
grid size from the shared header, and the CSI moves it makes itself - and
replies with the cursor it has.  The query is not forwarded to the UART, so a
terminal on the other end of the cable cannot answer it a second time.


## The kernel side is built with clang

The K3 has the V extension, and only clang enables it.  `TOOLCHAIN_HAS_V` is
`$(cc-option,-mabi=lp64 -march=rv64imv)`: clang answers yes, `riscv64-linux-gnu-gcc`
answers no.  With gcc, `RISCV_ISA_V` and the `RISCV_ISA_V_UCOPY_THRESHOLD`
below it drop out of the config without a warning, and the spawn kernel is no
longer the kernel the board runs.

Both flows therefore use the AOSP clang, the same one Kleaf picks:

	export PATH=<aosp>/prebuilts/clang/host/linux-x86/clang-r596125/bin:$PATH

`TOOLCHAIN=gcc` is still accepted for a quick build, and `check-clang` only
warns in that case, but the resulting config does not match Android's.

## The two build flows stay apart

Kleaf builds the kernel that the host boots and loads into the spawn:

	cd <aosp>/k3_kernel_ws && tools/bazel build //common:kernel_riscv64_k3

`BUILD.bazel` asks kbuild for `Image`, `Image.gz` and modules, and nothing on
that path refers to this directory, so a Kleaf build never produces `/init` or
an initramfs.  `spawn` also refuses to run unless the tree's `.config` has
`CONFIG_MKTTY=y`, and a Kleaf build keeps its config under its own out
directory.

Stand-alone, the same kernel can be built in place, and then the spawn side is
what you want:

	make -C tools/multikernel spawnconfig
	make -C tools/multikernel spawnkernel	# Image + dtbs
	make -C tools/multikernel CROSS_COMPILE=riscv64-linux-gnu- \
		BUSYBOX=/path/to/static-riscv64-busybox spawn

`spawnkernel` carries `ARCH=riscv LLVM=1` itself, so the compiler cannot drift
away from the one the config was resolved with.  `make spawn` is the initramfs
only; it does not build the kernel.

## k3_defconfig is a fragment, not a defconfig

`k3_defconfig` carries the board deltas and expects a base under it.  On its
own it configures nothing: `make k3_defconfig` replaces `.config` instead of
merging into it, and leaves ~1700 lines with `MULTIKERNEL` and `MKTTY`
silently dropped, because their dependencies (`KEXEC_CORE`, `MEMORY_HOTPLUG`,
`MEMORY_HOTREMOVE`, `CONTIG_ALLOC`, `OF_EARLY_FLATTREE`) come from the base.
So this does not work:

	make defconfig && make k3_defconfig	# the second target replaces .config

Both bases do work, and both are built the same way, by merging the fragment
into the base with `scripts/kconfig/merge_config.sh` - the script and the order
Kleaf's `post_defconfig_fragments` uses:

	make spawnconfig	# defconfig + k3_defconfig, build in this tree
	make k3config		# gki_defconfig + k3_defconfig, what Android builds

`spawnconfig` starts from the plain upstream riscv `defconfig`, which is the
base the fragment is written against, and is what an in-tree build uses.
`k3config` starts from the Android base; merging the same fragment into it
reproduces the config the board has today byte for byte, so both routes end up
with the same settings.

For that to hold, the fragment carries the subsystem enablement the board
settings need, rather than leaving it to a later pass: `DMABUF_HEAPS` (which is
what `kernel/multikernel/dma_heap.o` registers `/dev/dma_heap/multikernel`
with), `CMA` under `DMA_CMA`, `DRM`/`CRYPTO`/`BACKLIGHT_CLASS_DEVICE` as `y`
where the plain defconfig has them as `m`, `USB_DWC3`, `SCSI_UFSHCD`,
`REMOTEPROC`, `BT`/`CFG80211`/`MAC80211`/`RFKILL`, and the netfilter legacy
chain under `IP_NF_MATCH_RPFILTER`.  `gki_defconfig` already has every one of
them at the same value, which is why one fragment serves both bases.

Merged into the plain defconfig every entry lands but one, and it is not
something the fragment can fix: `REALTEK_PHY` comes out `y` rather than `m`,
because `r8169` is built in on the plain defconfig and selects it.

`RISCV_ISA_V` is not in the fragment either, but for a different reason: it
defaults to `y` once the compiler accepts `-march=rv64imv`.  That is a
property of the toolchain, not of the config, which is why `spawnconfig` runs
with the same clang the build uses.

`make check-spawn` refuses a `.config` without `CONFIG_MKTTY` or
`CONFIG_DMABUF_HEAPS`, which is what a half-applied fragment looks like.

One difference is not in the config at all: `CONFIG_LOCALVERSION` is empty
after either merge, where the board image reads `-mainline-maybe-dirty`.  That
string was set by hand when the image was built.

