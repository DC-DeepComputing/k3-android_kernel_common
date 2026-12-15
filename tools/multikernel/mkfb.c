/*
 * mkfb - host-side display takeover for multikernel (plan B)
 *
 * Takes DRM master on card0 after SurfaceFlinger and the HWC3 HAL are
 * stopped, does a full modeset on the DP connector and page-flips frames
 * at ~30fps.  Frames come either from a generated test pattern or from a
 * shared buffer allocated out of the multikernel DMA heap, which a spawn
 * kernel writes into.
 *
 * Build: static riscv64 bionic binary, see build_mkfb.sh
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <drm/drm.h>
#include <drm/drm_mode.h>

#include "mkfb_shared.h"

#define DEV_CARD "/dev/dri/card0"
#define HEAP     "/dev/dma_heap/multikernel"

struct dma_heap_allocation_data {
	uint64_t len;
	uint32_t fd;
	uint32_t fd_flags;
	uint64_t heap_flags;
};
#define DMA_HEAP_IOCTL_ALLOC _IOWR('H', 0x0, struct dma_heap_allocation_data)

/* ---- globals ---------------------------------------------------------- */

static volatile sig_atomic_t stop_flag;

static void on_signal(int sig)
{
	(void)sig;
	stop_flag = 1;
}

static uint64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* ---- DRM plumbing ----------------------------------------------------- */

struct mkdrm {
	int fd;
	uint32_t crtc;
	uint32_t connector;
	struct drm_mode_modeinfo mode;
	uint32_t fb[2];
	uint32_t handle[2];
	void *map[2];
	uint32_t pitch;
	uint64_t size;
	int cur;
};

static int drm_open_master(struct mkdrm *c, int need_master)
{
	int ret, tries = 0;
	int wait_ms = 10000;

	c->fd = open(DEV_CARD, O_RDWR | O_CLOEXEC | O_NONBLOCK);
	if (c->fd < 0) {
		fprintf(stderr, "open %s: %s\n", DEV_CARD, strerror(errno));
		return -1;
	}

	if (!need_master)
		return 0;

	/*
	 * The composer gives master up as soon as it notices
	 * vendor.display.external_master, but it only looks while
	 * SurfaceFlinger is submitting frames - so keep retrying and let the
	 * caller poke the UI in the meantime.
	 */
	if (getenv("MKFB_WAIT_MS"))
		wait_ms = atoi(getenv("MKFB_WAIT_MS"));

	while ((ret = ioctl(c->fd, DRM_IOCTL_SET_MASTER, 0)) != 0 &&
	       tries * 100 < wait_ms) {
		tries++;
		usleep(100 * 1000);
	}

	if (ret) {
		fprintf(stderr, "SET_MASTER failed after %d ms: %s "
			"(vendor.display.external_master set?)\n",
			tries * 100, strerror(errno));
		close(c->fd);
		c->fd = -1;
		return -1;
	}

	printf("drm master acquired after %d ms\n", tries * 100);
	return 0;
}

static void drm_close_master(struct mkdrm *c)
{
	if (c->fd >= 0) {
		ioctl(c->fd, DRM_IOCTL_DROP_MASTER, 0);
		close(c->fd);
		c->fd = -1;
	}
}

static int drm_find_pipe(struct mkdrm *c)
{
	struct drm_mode_card_res res;
	uint32_t *conns, *crtcs, *encs, *fbs;
	struct drm_mode_get_connector conn;
	struct drm_mode_get_encoder enc;
	uint32_t best = 0xffffffff, first_crtc = 0;

	memset(&res, 0, sizeof(res));
	if (ioctl(c->fd, DRM_IOCTL_MODE_GETRESOURCES, &res))
		return -1;

	conns = calloc(res.count_connectors + 1, 4);
	crtcs = calloc(res.count_crtcs + 1, 4);
	encs = calloc(res.count_encoders + 1, 4);
	fbs = calloc(res.count_fbs + 1, 4);
	res.connector_id_ptr = (uint64_t)(uintptr_t)conns;
	res.crtc_id_ptr = (uint64_t)(uintptr_t)crtcs;
	res.encoder_id_ptr = (uint64_t)(uintptr_t)encs;
	res.fb_id_ptr = (uint64_t)(uintptr_t)fbs;
	if (ioctl(c->fd, DRM_IOCTL_MODE_GETRESOURCES, &res)) {
		first_crtc = res.count_crtcs ? crtcs[0] : 0;
	free(conns); free(crtcs); free(encs); free(fbs);
		return -1;
	}
	printf("card: %u crtcs, %u connectors, %u encoders\n",
	       res.count_crtcs, res.count_connectors, res.count_encoders);

	for (uint32_t i = 0; i < res.count_connectors; i++) {
		struct drm_mode_modeinfo *modes;
		uint32_t *props, *encbuf;
		uint64_t *pvals;

		memset(&conn, 0, sizeof(conn));
		conn.connector_id = conns[i];
		if (ioctl(c->fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn))
			continue;
		modes = calloc(conn.count_modes + 1, sizeof(*modes));
		props = calloc(conn.count_props + 1, 4);
		pvals = calloc(conn.count_props + 1, 8);
		encbuf = calloc(conn.count_encoders + 1, 4);
		conn.modes_ptr = (uint64_t)(uintptr_t)modes;
		conn.props_ptr = (uint64_t)(uintptr_t)props;
		conn.prop_values_ptr = (uint64_t)(uintptr_t)pvals;
		conn.encoders_ptr = (uint64_t)(uintptr_t)encbuf;
		if (ioctl(c->fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn)) {
			free(modes); free(props); free(pvals); free(encbuf);
			continue;
		}
		free(props); free(pvals); free(encbuf);
		printf("connector %u type %u connection %u modes %u\n",
		       conn.connector_id, conn.connector_type,
		       conn.connection, conn.count_modes);
		if (conn.connection != 1 || best != 0xffffffff) {
			free(modes);
			continue;
		}

		/* prefer 1920x1080, else the first mode */
		for (uint32_t m = 0; m < conn.count_modes; m++) {
			if (modes[m].hdisplay == 1920 && modes[m].vdisplay == 1080) {
				best = m;
				break;
			}
		}
		if (best == 0xffffffff && conn.count_modes)
			best = 0;
		if (best != 0xffffffff) {
			c->connector = conn.connector_id;
			c->mode = modes[best];
		}
		free(modes);
	}

	first_crtc = res.count_crtcs ? crtcs[0] : 0;
	free(conns); free(crtcs); free(encs); free(fbs);

	if (c->connector == 0)
		return -1;

	/* encoder -> crtc of the connected connector */
	memset(&conn, 0, sizeof(conn));
	conn.connector_id = c->connector;
	if (ioctl(c->fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn))
		return -1;
	if (conn.encoder_id) {
		memset(&enc, 0, sizeof(enc));
		enc.encoder_id = conn.encoder_id;
		if (ioctl(c->fd, DRM_IOCTL_MODE_GETENCODER, &enc) == 0)
			c->crtc = enc.crtc_id;
	}
	if (!c->crtc && first_crtc)
		c->crtc = first_crtc;

	printf("using connector %u crtc %u mode %ux%u@%u\n", c->connector,
	       c->crtc, c->mode.hdisplay, c->mode.vdisplay, c->mode.vrefresh);
	return c->crtc ? 0 : -1;
}

static int drm_create_fb(struct mkdrm *c, int idx, uint32_t w, uint32_t h)
{
	struct drm_mode_create_dumb dumb;
	struct drm_mode_map_dumb map;
	struct drm_mode_fb_cmd fb;

	memset(&dumb, 0, sizeof(dumb));
	dumb.width = w;
	dumb.height = h;
	dumb.bpp = 32;
	if (ioctl(c->fd, DRM_IOCTL_MODE_CREATE_DUMB, &dumb))
		return -1;

	memset(&fb, 0, sizeof(fb));
	fb.width = w;
	fb.height = h;
	fb.pitch = dumb.pitch;
	fb.bpp = 32;
	fb.depth = 24;
	fb.handle = dumb.handle;
	if (ioctl(c->fd, DRM_IOCTL_MODE_ADDFB, &fb))
		return -1;

	memset(&map, 0, sizeof(map));
	map.handle = dumb.handle;
	if (ioctl(c->fd, DRM_IOCTL_MODE_MAP_DUMB, &map))
		return -1;

	c->map[idx] = mmap(NULL, dumb.size, PROT_READ | PROT_WRITE,
			   MAP_SHARED, c->fd, map.offset);
	if (c->map[idx] == MAP_FAILED)
		return -1;

	c->handle[idx] = dumb.handle;
	c->fb[idx] = fb.fb_id;
	c->pitch = dumb.pitch;
	c->size = dumb.size;
	return 0;
}

static int drm_set_mode(struct mkdrm *c, uint32_t fb)
{
	struct drm_mode_crtc crtc;

	memset(&crtc, 0, sizeof(crtc));
	crtc.crtc_id = c->crtc;
	crtc.fb_id = fb;
	crtc.set_connectors_ptr = (uint64_t)(uintptr_t)&c->connector;
	crtc.count_connectors = 1;
	crtc.mode_valid = 1;
	crtc.mode = c->mode;
	return ioctl(c->fd, DRM_IOCTL_MODE_SETCRTC, &crtc);
}

static int drm_flip(struct mkdrm *c, uint32_t fb)
{
	struct drm_mode_crtc_page_flip flip;

	memset(&flip, 0, sizeof(flip));
	flip.crtc_id = c->crtc;
	flip.fb_id = fb;
	flip.flags = DRM_MODE_PAGE_FLIP_EVENT;
	return ioctl(c->fd, DRM_IOCTL_MODE_PAGE_FLIP, &flip);
}

static int drm_wait_flip(struct mkdrm *c);

/*
 * Reuse the mode the composer already programmed on this CRTC. Taking the
 * panel over must not change the mode: the composer keeps its own idea of the
 * CRTC state cached, and a mode change here would force it to redo a modeset
 * (ALLOW_MODESET) when it takes the device back.
 */

static int drm_adopt_current_mode(struct mkdrm *c)
{
	struct drm_mode_crtc crtc;

	memset(&crtc, 0, sizeof(crtc));
	crtc.crtc_id = c->crtc;
	if (ioctl(c->fd, DRM_IOCTL_MODE_GETCRTC, &crtc))
		return -1;
	if (!crtc.mode_valid)
		return -1;

	c->mode = crtc.mode;
	return 0;
}

/*
 * Take the panel over. If the CRTC is already scanning out (the composer had
 * it running) a page flip is enough and leaves the mode untouched; otherwise
 * fall back to a full modeset.
 */
static int drm_takeover(struct mkdrm *c)
{
	struct drm_mode_crtc crtc;

	memset(&crtc, 0, sizeof(crtc));
	crtc.crtc_id = c->crtc;
	if (ioctl(c->fd, DRM_IOCTL_MODE_GETCRTC, &crtc) == 0 &&
	    crtc.mode_valid && crtc.fb_id) {
		if (!drm_flip(c, c->fb[0])) {
			drm_wait_flip(c);
			printf("took over a live crtc with a page flip, "
			       "mode untouched\n");
			return 0;
		}
		printf("page flip takeover rejected (%s), falling back to "
		       "setcrtc\n", strerror(errno));
	}

	/* Same mode the composer was using, so this is a plane update and not
	 * a real modeset - the composer can commit its own state again later
	 * without ALLOW_MODESET. */
	if (drm_set_mode(c, c->fb[0]))
		return -1;

	printf("crtc was idle, modeset done\n");
	return 0;
}

/*
 * Block until the pending page flip has completed.  The fd is O_NONBLOCK and
 * a flip only tears down the old buffer at the next vblank; writing the
 * buffer that was on screen before it is retired would corrupt the scanout,
 * which shows up as blocks of the old and new frames mixed on the panel.
 */
static int drm_wait_flip(struct mkdrm *c)
{
	struct pollfd p = { .fd = c->fd, .events = POLLIN };

	for (int tries = 0; tries < 100; tries++) {
		char buf[256];
		int r = poll(&p, 1, 10);

		if (r < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (r == 0)
			continue;
		while (read(c->fd, buf, sizeof(buf)) > 0)
			;
		return 0;
	}
	return -1;
}

/* ---- shared buffer ---------------------------------------------------- */

/*
 * Keep the dma-buf open for as long as this process lives: closing its last
 * reference frees the pages.  The pages themselves are mapped through
 * /dev/mem below, not through this fd.
 */
static int heap_hold_fd = -1;

/*
 * Copy rows out of the shared frame.  memcpy() into or out of these pages
 * faults on this SoC (the wider/unaligned accesses it emits are not something
 * the uncached mapping takes), so move 32-bit words with plain loads and
 * stores; the offsets are all 4-byte aligned (stride 9024, pixel base 0x10000).
 */
static void copy_band(uint8_t *dst, const uint8_t *src, size_t len)
{
	volatile uint32_t *d = (volatile uint32_t *)dst;
	const volatile uint32_t *s = (const volatile uint32_t *)src;
	size_t n = len >> 2;

	while (n--)
		*d++ = *s++;
}

/*
 * Copy the rows the spawn marked dirty from its shared frame into one of the
 * two DRM buffers.  The shared frame is tightly packed (w * 4) while the DRM
 * buffer uses the pitch the driver picked, so go row by row.
 */
static void copy_rows(struct mkdrm *c, int idx, const void *shm,
		      uint32_t frame, uint32_t y0, uint32_t y1,
		      uint32_t w, uint32_t h)
{
	const uint8_t *src = (const uint8_t *)shm + MKFB_PIX_OFF +
		(size_t)frame * w * h * 4;
	uint8_t *dst = (uint8_t *)c->map[idx];

	for (uint32_t y = y0; y < y1; y++)
		copy_band(dst + (size_t)y * c->pitch,
			  src + (size_t)y * w * 4, (size_t)w * 4);
}

static void *heap_alloc(size_t len, uint64_t *phys, size_t *got)
{
	struct dma_heap_allocation_data data;
	void *p;
	int fd;

	fd = open(HEAP, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		fprintf(stderr, "open %s: %s\n", HEAP, strerror(errno));
		return NULL;
	}
	memset(&data, 0, sizeof(data));
	data.len = len;
	data.fd_flags = O_RDWR | O_CLOEXEC;
	if (ioctl(fd, DMA_HEAP_IOCTL_ALLOC, &data)) {
		fprintf(stderr, "heap alloc %zu: %s\n", len, strerror(errno));
		close(fd);
		return NULL;
	}
	close(fd);
	heap_hold_fd = data.fd;

	/* the heap logs every allocation; take the newest one */
	*phys = 0;
	*got = len;
	{
		size_t klen = 1 << 20;
		char *kbuf = malloc(klen);
		long n;

		if (kbuf) {
			n = syscall(SYS_syslog, 3 /* SYSLOG_ACTION_READ_ALL */,
				    kbuf, (int)klen);
			if (n > 0) {
				char *last = NULL, *q, *end = kbuf + n;

				for (q = kbuf; (q = memmem(q, (size_t)(end - q),
					     "multikernel heap: allocated",
					     strlen("multikernel heap: allocated")));
				     q++)
					last = q;
				if (last) {
					unsigned long long bytes, addr;

					if (sscanf(last,
						   "multikernel heap: allocated %llu bytes at 0x%llx",
						   &bytes, &addr) == 2)
						*phys = addr;
				}
			}
			free(kbuf);
		}
	}

	/*
	 * Reach the pages the way the spawn does: through /dev/mem.  A mapping
	 * of the dma-buf is cached, the instance's /dev/mem view is not, and
	 * the two are not coherent: this CPU kept header/ack stores and pixel
	 * lines in its cache while the spawn read or wrote DRAM directly.  The
	 * spawn then sat at its ack gate (waiting for ack that this CPU had
	 * already stored) and the panel showed old pixels until cache lines
	 * happened to be evicted - both read as input taking seconds to show.
	 * mkbridge already reaches the ring through /dev/mem for this reason.
	 */
	if (*phys) {
		fd = open("/dev/mem", O_RDWR | O_SYNC);
		if (fd >= 0) {
			p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED,
				 fd, (off_t)*phys);
			if (p != MAP_FAILED)
				return p;	/* keep fd open: pfnmap */
			fprintf(stderr, "mmap /dev/mem 0x%llx: %s\n",
				(unsigned long long)*phys, strerror(errno));
			close(fd);
		} else {
			fprintf(stderr, "open /dev/mem: %s\n",
				strerror(errno));
		}
	}

	/* Fall back to the dma-buf mapping if /dev/mem is not usable. */
	p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, heap_hold_fd, 0);
	if (p == MAP_FAILED) {
		fprintf(stderr, "heap mmap: %s\n", strerror(errno));
		return NULL;
	}
	return p;
}

/* ---- frame generation ------------------------------------------------- */

static void put_px(uint8_t *row, uint32_t x, uint32_t b, uint32_t g, uint32_t r)
{
	row[x * 4 + 0] = b;
	row[x * 4 + 1] = g;
	row[x * 4 + 2] = r;
	row[x * 4 + 3] = 0xff;
}

static void fill_rect(uint8_t *base, uint32_t pitch, uint32_t w, uint32_t h,
		      int x0, int y0, int x1, int y1, uint32_t b, uint32_t g,
		      uint32_t r)
{
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > (int)w) x1 = w;
	if (y1 > (int)h) y1 = h;
	for (int y = y0; y < y1; y++) {
		uint8_t *row = base + (size_t)y * pitch;
		for (int x = x0; x < x1; x++)
			put_px(row, x, b, g, r);
	}
}

static void draw_pattern(uint8_t *base, uint32_t pitch, uint32_t w, uint32_t h,
			 uint64_t t)
{
	static const uint32_t bars[8][3] = {
		{255, 255, 255}, {0, 255, 255}, {255, 255, 0}, {0, 255, 0},
		{255, 0, 255}, {0, 0, 255}, {255, 0, 0}, {32, 32, 32},
	};

	/* background: slow vertical gradient */
	for (uint32_t y = 0; y < h; y += 4) {
		uint32_t v = (uint32_t)((y * 255 / h + t / 20) & 0xff);
		fill_rect(base, pitch, w, h, 0, y, w, y + 4, v / 3, v / 4, v);
	}

	/* colour bars along the bottom */
	uint32_t bw = w / 8;
	for (int i = 0; i < 8; i++)
		fill_rect(base, pitch, w, h, i * bw, h - 120, (i + 1) * bw, h,
			  bars[i][0], bars[i][1], bars[i][2]);

	/* moving box, one sweep every 4s */
	int bx = (int)((t % 4000) * (w + 400) / 4000) - 400;
	fill_rect(base, pitch, w, h, bx, h / 2 - 150, bx + 400, h / 2 + 150,
		  255, 255, 255);

	/* progress strip */
	uint32_t pw = (uint32_t)((t % 8000) * w / 8000);
	fill_rect(base, pitch, w, h, 0, 0, pw, 16, 0, 200, 255);
}

/*
 * Standby frame while the spawn has not published anything yet: the console
 * background and its header rule, nothing moving.  The old animated pattern
 * (red gradient, sweeping white box, colour bars) showed for the seconds the
 * spawn takes to load and publish, and read as a red screen with a wandering
 * box and flashing.
 */
static void draw_waiting(uint8_t *base, uint32_t pitch, uint32_t w, uint32_t h)
{
	fill_rect(base, pitch, w, h, 0, 0, w, h, 0x14, 0x10, 0x10);
	fill_rect(base, pitch, w, h, 0, 58, w, 64, 0x20, 0x80, 0xd0);
}

/* ---- main ------------------------------------------------------------- */

static void usage(void)
{
	fprintf(stderr,
		"usage:\n"
		"  mkfb info                 list connector/crtc/mode\n"
		"  mkfb pattern [secs]       take over and animate a pattern\n"
		"  mkfb serve [mb] [secs]    allocate from mk DMA heap, show it\n");
}

int main(int argc, char **argv)
{
	struct mkdrm c;
	const char *mode;
	int secs = 3600;
	size_t heap_mb = 32;	/* two 13.5 MB frames do not fit in 24 */
	void *shm = NULL;
	uint64_t phys = 0;
	size_t got = 0;
	uint8_t *frame_a, *frame_b;
	uint64_t start, frames = 0;
	uint32_t w, h, seq_prev = 0;
	const char *dump_path = getenv("MKFB_DUMP");

	memset(&c, 0, sizeof(c));
	c.fd = -1;

	if (argc > 1 && (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help"))) {
		usage();
		return 0;
	}

	mode = argc > 1 ? argv[1] : "info";
	if (!strcmp(mode, "serve")) {
		if (argc > 2)
			heap_mb = atoi(argv[2]);
		if (argc > 3)
			secs = atoi(argv[3]);
	} else if (argc > 2) {
		secs = atoi(argv[2]);
	}

	if (drm_open_master(&c, strcmp(mode, "info") != 0))
		return 1;
	if (drm_find_pipe(&c))
		return 1;

	if (!strcmp(mode, "info")) {
		drm_close_master(&c);
		return 0;
	}

	w = c.mode.hdisplay;
	h = c.mode.vdisplay;
	if (!drm_adopt_current_mode(&c)) {
		w = c.mode.hdisplay;
		h = c.mode.vdisplay;
		printf("panel is live at %ux%u, keeping its mode\n", w, h);
	}
	printf("mode %ux%u pitch will be %u\n", w, h, w * 4);

	if (drm_create_fb(&c, 0, w, h) || drm_create_fb(&c, 1, w, h)) {
		fprintf(stderr, "fb creation failed: %s\n", strerror(errno));
		return 1;
	}

	if (!strcmp(mode, "serve")) {
		shm = heap_alloc(heap_mb << 20, &phys, &got);
		if (!shm)
			return 1;
		printf("MKFB_PHYS=0x%llx MKFB_SIZE=%zu\n",
		       (unsigned long long)phys, got);
		fflush(stdout);
	}

	frame_a = c.map[0];
	frame_b = c.map[1];

	/*
	 * Paint the standby frame before taking the CRTC over: the takeover
	 * flips to fb[0] straight away and must not expose an uninitialised
	 * buffer.  Both buffers get the same content so an early flip can not
	 * show a stale one.  `pattern` mode keeps the animated test pattern.
	 */
	if (strcmp(mode, "pattern")) {
		draw_waiting(frame_a, c.pitch, w, h);
		draw_waiting(frame_b, c.pitch, w, h);
	}

	if (drm_takeover(&c)) {
		fprintf(stderr, "takeover failed: %s\n", strerror(errno));
		return 1;
	}
	printf("flipping\n");
	fflush(stdout);

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);

	start = now_ms();

	/*
	 * A flip is only issued when there is something new to show.  Flipping
	 * every time round put a stale buffer on screen whenever spawn published
	 * slower than this loop ran: the panel then alternated between two
	 * generations of the frame, which reads as flicker.
	 *
	 * The new rows go into the hidden DRM buffer first and it is flipped
	 * in; only once that flip has completed (the old buffer is retired) is
	 * the same band copied into the buffer that was on screen, bringing
	 * both to the same generation again.  Writing the buffer the CRTC is
	 * still scanning out is what put mixed old/new blocks on the panel
	 * while the console refreshed.
	 */
	int pending = 0;
	uint32_t copied_seq = 0;
	uint32_t py0 = 0, py1 = 0, pframe = 0;

	while (!stop_flag) {
		uint64_t t = now_ms() - start;

		if (shm) {
			volatile struct mkfb_hdr *hdr = shm;

			if (hdr->magic == MKFB_MAGIC && hdr->seq != seq_prev &&
			    hdr->frame < 2) {
				uint32_t y0 = hdr->dirty_y0, y1 = hdr->dirty_y1;

				if (y1 > (uint32_t)h)
					y1 = (uint32_t)h;
				if (y0 >= y1) {
					y0 = 0;
					y1 = (uint32_t)h;
				}
				py0 = y0;
				py1 = y1;
				pframe = hdr->frame;
				copied_seq = hdr->seq;
				seq_prev = hdr->seq;
				pending = 1;
			}
		} else {
			draw_pattern(frame_a, c.pitch, w, h, t);
			draw_pattern(frame_b, c.pitch, w, h, t);
			pending = 1;
		}

		if (!pending) {
			usleep(4000);
			if (secs > 0 && t > (uint64_t)secs * 1000)
				break;
			continue;
		}

		if (shm && copied_seq) {
			/* the buffer that is off screen right now */
			int target = c.cur ? 0 : 1;

			copy_rows(&c, target, shm, pframe, py0, py1,
				  w, (uint32_t)h);
		}

		{
			int flipped = 0;

			if (drm_flip(&c, c.cur ? c.fb[0] : c.fb[1])) {
				if (errno == EBUSY) {
					/* keep the frame pending, the buffer
					 * stays filled */
					usleep(2000);
					continue;
				}
				fprintf(stderr, "page flip: %s\n",
					strerror(errno));
				drm_set_mode(&c, c.cur ? c.fb[0] : c.fb[1]);
			} else {
				flipped = 1;
			}
			if (flipped)
				drm_wait_flip(&c);
		}
		c.cur ^= 1;
		if (shm && copied_seq) {
			/* the buffer just retired from scanout: sync it too */
			int other = c.cur ? 0 : 1;

			copy_rows(&c, other, shm, pframe, py0, py1,
				  w, (uint32_t)h);
		}
		pending = 0;
		frames++;
		/* tell spawn the published buffer is no longer being read */
		if (shm && copied_seq) {
			((volatile struct mkfb_hdr *)shm)->ack = copied_seq;
			/* uncached mapping: make the store visible to the spawn */
			__sync_synchronize();
			copied_seq = 0;
		}

		if (shm && dump_path && (frames % 60) == 30) {
			FILE *df = fopen(dump_path, "wb");

			if (df) {
				uint32_t fr = ((volatile struct mkfb_hdr *)shm)->frame;

				if (fr > 1)
					fr = 0;
				fwrite((uint8_t *)shm + MKFB_PIX_OFF +
				       (size_t)fr * w * h * 4,
				       1, (size_t)w * h * 4, df);
				fclose(df);
			}
		}

		if (shm && (frames % 60) == 0) {
			printf("seq=%u stage=%u\n",
			       ((volatile struct mkfb_hdr *)shm)->seq,
			       ((volatile struct mkfb_hdr *)shm)->fps);
			fflush(stdout);
		}

		usleep(33000);
		if (secs > 0 && t > (uint64_t)secs * 1000)
			break;
	}

	printf("done, %llu frames\n", (unsigned long long)frames);
	drm_close_master(&c);
	return 0;
}
