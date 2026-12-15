/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Shared layout of the multikernel framebuffer that the host allocates from
 * its DMA heap and a spawn instance paints into.
 *
 *   mkfb=<phys>,<size>,<w>,<h>   on the spawn kernel command line
 *
 * Layout, all offsets from the base of the allocation:
 *
 *   0x0000  struct mkfb_hdr
 *   0x1000  console byte ring (MKFB_RING_SIZE), host writes, spawn reads
 *   0x10000 frame 0 (BGRA8888, stride = width * 4)
 *   0x10000 + w*h*4  frame 1
 *
 * The ring is a plain byte stream: the host appends everything that crosses
 * the instance console, the spawn runs a small VT parser over it and paints
 * the text grid into the frames.  Both counters are free-running 32-bit
 * values, so the ring is full when (head - tail) == size and never uses the
 * last byte.
 *
 * Both sides map the region uncached (/dev/mem, O_SYNC): the header and the
 * pixels are shared through plain loads and stores, so a dma-buf mapping on
 * one side and /dev/mem on the other are not coherent.  Copies out of the
 * frames move 32-bit words; memcpy() on this mapping faults.
 */
#ifndef MKFB_SHARED_H
#define MKFB_SHARED_H

#include <stdint.h>

#define MKFB_MAGIC	0x32464b4d	/* 'MKF2' */
#define MKFB_HDR_OFF	0x0000
#define MKFB_RING_OFF	0x1000
#define MKFB_RING_SIZE	0x8000		/* 32 KiB, power of two */
#define MKFB_PIX_OFF	0x10000

struct mkfb_hdr {
	uint32_t magic;
	uint32_t width;
	uint32_t height;
	uint32_t stride;
	uint32_t format;	/* 0 = BGRA8888 */
	uint32_t seq;		/* bumped by the writer after every frame */
	uint32_t frame;		/* published buffer: 0 or 1 */
	uint32_t fps;		/* stage marker, not a real frame rate */

	/* console ring */
	uint32_t con_off;	/* byte offset of the ring from the base */
	uint32_t con_size;	/* capacity in bytes, power of two */
	uint32_t con_head;	/* bytes produced by the host (monotonic) */
	uint32_t con_tail;	/* bytes consumed by the spawn (monotonic) */

	/* text grid the spawn renders, for the host's benefit */
	uint32_t cols;
	uint32_t rows;
	uint32_t cell;		/* pixel cell size: width | height << 16 */
	uint32_t ack;		/* seq the host has finished copying */
	uint32_t dirty_y0;	/* rows [y0, y1) changed since the last publish */
	uint32_t dirty_y1;
};

/* How many bytes are queued in the ring. */
static inline uint32_t mkfb_con_avail(const struct mkfb_hdr *h)
{
	return h->con_head - h->con_tail;
}

#endif /* MKFB_SHARED_H */
