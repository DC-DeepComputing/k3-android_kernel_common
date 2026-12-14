# Multikernel console tools

Userspace side of the console that `drivers/tty/mktty.c` exposes to a spawn
instance, and the helpers that put it on a panel.

| file | runs on | role |
|---|---|---|
| `mkfb.c` | host | takes the DRM master, keeps the shared framebuffer on the panel |
| `mkbridge.c` | host | bridges a UART to an instance console, appends its output to the shared ring |
| `mkdump.c` | host | dumps the shared header, the ring counters and the frames |
| `mkfbfeed.c` | spawn | parses the ring as a VT stream and paints the text grid |
| `spawn/spawn_shell_init.c` | spawn | PID 1: mounts the pseudo filesystems, starts the feed, respawns the shell |
| `spawn/pack_initramfs.py` | host | packs the spawn rootfs into a gzipped newc cpio |
| `spawn/rootfs/` | spawn | `/etc/profile`, `/etc/motd` of the initramfs |
| `mkfb_shared.h` | both | layout of the shared allocation |
| `font8x16.h` | spawn | 8x16 glyphs, extracted from a PSF console font by `mkfont.py` |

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

	make -C tools/multikernel k3config-plain
	make -C tools/multikernel CROSS_COMPILE=riscv64-linux-gnu- \
		BUSYBOX=/path/to/static-riscv64-busybox spawn

That writes `out/initramfs.cpio.gz`: busybox plus `/init`, `/bin/mkfbfeed`,
`/etc/profile` and `/etc/motd`.  Busybox is a 1.6 MB build product and is not
carried in the tree, so it is passed in.

## The two build flows stay apart

Kleaf builds the kernel that the host boots and loads into the spawn:

	cd <aosp>/k3_kernel_ws && tools/bazel build //common:kernel_riscv64_k3

`BUILD.bazel` asks kbuild for `Image`, `Image.gz` and modules, and nothing on
that path refers to this directory, so a Kleaf build never produces `/init` or
an initramfs.  `spawn` also refuses to run unless the tree's `.config` has
`CONFIG_MKTTY=y`, and a Kleaf build keeps its config under its own out
directory.

Stand-alone, the same kernel can be built in place, and then the spawn side is
what you want, which is where `make spawn` comes in.

## k3_defconfig is a fragment, not a defconfig

`k3_defconfig` only carries the K3 deltas.  `MULTIKERNEL` depends on
`KEXEC_CORE`, `MEMORY_HOTPLUG`, `MEMORY_HOTREMOVE`, `CONTIG_ALLOC` and
`OF_EARLY_FLATTREE`, and `MKTTY` on `MULTIKERNEL`, all of which come from the
base config.  So this does not work:

	make defconfig && make k3_defconfig	# the second target replaces .config

It leaves ~1700 lines and silently drops both symbols.  Merge instead, which
is also what Kleaf's `post_defconfig_fragments` does:

	make k3config		# gki_defconfig + k3_defconfig, what Android builds
	make k3config-plain	# riscv defconfig + k3_defconfig, stand-alone
