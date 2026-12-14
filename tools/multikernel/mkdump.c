/*
 * mkdump - inspect the multikernel shared framebuffer from the host: print
 * the header (frame counters and console ring state) and optionally copy the
 * published frame to a file.
 *
 *   mkdump <phys> [out.raw|-] [len_mb]
 *
 * read(2) on /dev/mem is rejected for RAM ranges, but mmap(2) works, so map
 * the region and memcpy the frame the header points at (raw BGRA, stride w*4).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include "mkfb_shared.h"

int main(int argc, char **argv)
{
	unsigned long long phys;
	size_t len = 32u << 20;
	int fd, w, h;
	uint8_t *base, *pix, *ring;
	struct mkfb_hdr *hdr;
	FILE *out;
	size_t frame_sz;

	if (argc < 2) {
		fprintf(stderr, "usage: mkdump <phys> [out.raw|-] [len_mb]\n");
		return 1;
	}
	setvbuf(stdout, NULL, _IONBF, 0);
	phys = strtoull(argv[1], NULL, 0);
	if (argc > 3 && strcmp(argv[2], "poke"))
		len = (size_t)atoi(argv[3]) << 20;

	fd = open("/dev/mem", O_RDWR | O_SYNC);
	if (fd < 0) {
		/* /data is mounted nodev, so the node has to live elsewhere. */
		unlink("/tmp/.mem");
		if (mknod("/tmp/.mem", S_IFCHR | 0600, makedev(1, 1)) == 0)
			fd = open("/tmp/.mem", O_RDWR | O_SYNC);
	}
	if (fd < 0) {
		perror("open /dev/mem");
		return 1;
	}
	base = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)phys);
	if (base == MAP_FAILED) {
		perror("mmap");
		return 1;
	}

	hdr = (struct mkfb_hdr *)base;
	printf("magic=%08x w=%u h=%u stride=%u seq=%u frame=%u stage=%u\n",
	       hdr->magic, hdr->width, hdr->height, hdr->stride, hdr->seq,
	       hdr->frame, hdr->fps);
	printf("ring off=0x%x size=%u head=%u tail=%u queued=%u\n",
	       hdr->con_off, hdr->con_size, hdr->con_head, hdr->con_tail,
	       hdr->con_head - hdr->con_tail);
	printf("grid %ux%u cell=%ux%u ack=%u\n", hdr->cols, hdr->rows,
	       hdr->cell & 0xffff, hdr->cell >> 16, hdr->ack);
	if (hdr->magic != MKFB_MAGIC) {
		fprintf(stderr, "no frame published yet\n");
		return 1;
	}

	if (hdr->con_size && hdr->con_off + hdr->con_size <= len) {
		uint32_t avail = hdr->con_head - hdr->con_tail;
		uint32_t n = avail > 160 ? 160 : avail;
		uint32_t pos = hdr->con_tail & (hdr->con_size - 1);

		ring = base + hdr->con_off + pos;
		printf("ring tail: ");
		for (uint32_t i = 0; i < n; i++) {
			uint8_t c = ring[i];

			putchar(c >= 0x20 && c < 0x7f ? c : '.');
		}
		putchar('\n');
	}

	if (argc >= 4 && !strcmp(argv[2], "poke")) {
		/* mkdump <phys> poke <off> <hex> [len_mb]: can we write at all? */
		unsigned long off = strtoul(argv[3], NULL, 0);
		uint32_t val = (uint32_t)strtoul(argv[4], NULL, 0);

		if (off + 4 > len) {
			fprintf(stderr, "offset out of range\n");
			return 1;
		}
		*(volatile uint32_t *)(base + off) = val;
		printf("poke %08x at 0x%lx ok, readback %08x\n", val, off,
		       *(volatile uint32_t *)(base + off));
		return 0;
	}

	if (argc < 3 || !strcmp(argv[2], "-"))
		return 0;

	w = (int)hdr->width;
	h = (int)hdr->height;
	frame_sz = (size_t)w * h * 4;
	if (MKFB_PIX_OFF + (size_t)hdr->frame * frame_sz + frame_sz > len) {
		fprintf(stderr, "frame %u out of range\n", hdr->frame);
		return 1;
	}
	pix = base + MKFB_PIX_OFF + (size_t)hdr->frame * frame_sz;

	out = fopen(argv[2], "wb");
	if (!out) {
		perror("fopen");
		return 1;
	}
	for (size_t off = 0; off < frame_sz; off += 2u << 20) {
		size_t n = frame_sz - off < (2u << 20) ? frame_sz - off : (2u << 20);

		if (fwrite(pix + off, 1, n, out) != n) {
			perror("fwrite");
			return 1;
		}
	}
	fclose(out);
	printf("wrote %s (%zu bytes, %dx%d)\n", argv[2], frame_sz, w, h);
	return 0;
}
