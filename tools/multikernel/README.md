# Multikernel console tools

Userspace side of the console that `drivers/tty/mktty.c` exposes to a spawn
instance, and the helpers that put it on a panel.

| file | runs on | role |
|---|---|---|
| `mkfb.c` | host | takes the DRM master, keeps the shared framebuffer on the panel |
| `mkbridge.c` | host | bridges a UART to an instance console, appends its output to the shared ring |
| `mkdump.c` | host | dumps the shared header, the ring counters and the frames |
| `mkfbfeed.c` | spawn | parses the ring as a VT stream and paints the text grid |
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

Static binaries, so they run from an Android host and from an initramfs:

	make -C tools/multikernel headers
	make -C tools/multikernel CROSS_COMPILE=riscv64-linux-gnu- all

`headers` exports the uapi headers this tree ships (`drm.h`, `drm_mode.h`)
into `usr/include`; `mkfb` must be built against those, not the build host's.
