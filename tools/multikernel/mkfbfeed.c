/*
 * mkfbfeed - spawn-side console renderer for the multikernel shared framebuffer
 *
 * Runs inside a spawn instance (forked by /init) and owns two frames the host
 * allocated from its multikernel DMA heap:
 *
 *   mkfb=<phys>,<size>,<w>,<h>       on the spawn's kernel command line
 *
 * The console byte stream arrives through the ring in the same allocation
 * (host: mkbridge -> mkfb -> ring, see mkfb_shared.h).  A small VT parser
 * turns it into a text grid, which is painted into both frames; the host
 * copies the published one to the eDP panel.
 *
 * Build: riscv64-linux-gnu-gcc -static -O2
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

#include "mkfb_shared.h"

#define ROWS_MAX 72
#define COLS_MAX 160
#define STRIP_H  3		/* pixel height of the accent rule */
#define HDR_H    64		/* title band; leaves a gap above the text area */
#define PUB_MS   70		/* min interval between published frames */

/* ---- colours ---------------------------------------------------------- */

static uint32_t C_BG, C_FG, C_DIM, C_ACC, C_CUR;

static uint32_t rgb(uint32_t r, uint32_t g, uint32_t b)
{
	return b | (g << 8) | (r << 16) | 0xff000000u;
}

/* ---- geometry --------------------------------------------------------- */

static int W = 2256, H = 1504;
static int COLS = 140, ROWS = 44;
static int SC = 2, cellw, cellh, ox, oy;

static uint8_t *buf[2];
static int back = 1;
static struct mkfb_hdr *hdr;

/* ---- text grid -------------------------------------------------------- */

static char grid[ROWS_MAX][COLS_MAX];
static char shown[ROWS_MAX][COLS_MAX];	/* what the frames currently hold */
static int cur_r, cur_c;

/* pixel rows touched since the last publish, so the host copies just those */
static int dy0, dy1;

static void mark_dirty(int y0, int y1)
{
	if (y0 < 0)
		y0 = 0;
	if (y1 > H)
		y1 = H;
	if (y1 <= y0)
		return;
	if (dy1 > dy0) {
		if (y0 < dy0)
			dy0 = y0;
		if (y1 > dy1)
			dy1 = y1;
		return;
	}
	dy0 = y0;
	dy1 = y1;
}

static void mark_cell(int r)
{
	mark_dirty(oy + r * cellh, oy + (r + 1) * cellh);
}

static int clampi(int v, int lo, int hi)
{
	return v < lo ? lo : v > hi ? hi : v;
}

static int minv(int a, int b)
{
	return a < b ? a : b;
}

static void fill(uint8_t *pix, int x0, int y0, int x1, int y1, uint32_t v)
{
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > W) x1 = W;
	if (y1 > H) y1 = H;
	for (int y = y0; y < y1; y++) {
		uint32_t *row = (uint32_t *)(pix + (size_t)y * W * 4);

		for (int x = x0; x < x1; x++)
			row[x] = v;
	}
}

/* ---- ASCII font -------------------------------------------------------
 * Generated from the Terminus 8x16 consolefont by mkfont.py: 95 glyphs of
 * 16 rows, one byte per row, bit 7 is the leftmost pixel.
 */
#include "font8x16.h"

static const unsigned char *glyph_of(char c)
{
	unsigned u = (unsigned char)c;

	if (u < 0x20 || u > 0x7e)
		u = '?';
	return font_ascii[u - 0x20];
}

/* One glyph at cell (r,c), assuming the cell background is already set. */
static void draw_glyph(uint8_t *pix, int r, int c, char ch, uint32_t fg)
{
	const unsigned char *rows = glyph_of(ch);
	int x0 = ox + c * cellw, y0 = oy + r * cellh;

	for (int y = 0; y < FONT_H; y++) {
		unsigned bits = rows[y];

		if (!bits)
			continue;
		for (int x = 0; x < FONT_W; x++) {
			if (!(bits & (0x80u >> x)))
				continue;
			fill(pix, x0 + x * SC, y0 + y * SC,
			     x0 + (x + 1) * SC, y0 + (y + 1) * SC, fg);
		}
	}
}

static void paint_cell(uint8_t *pix, int r, int c, char ch)
{
	int x0 = ox + c * cellw, y0 = oy + r * cellh;

	fill(pix, x0, y0, x0 + cellw, y0 + cellh, C_BG);
	draw_glyph(pix, r, c, ch, C_FG);
}

/* Draw a string at an arbitrary pixel position (header/footer only). */
static void draw_text(uint8_t *pix, int x0, int y0, int scale, const char *s,
		      uint32_t fg)
{
	for (; *s; s++, x0 += FONT_W * scale) {
		const unsigned char *rows = glyph_of(*s);

		for (int y = 0; y < FONT_H; y++) {
			unsigned bits = rows[y];

			if (!bits)
				continue;
			for (int x = 0; x < FONT_W; x++) {
				if (!(bits & (0x80u >> x)))
					continue;
				fill(pix, x0 + x * scale, y0 + y * scale,
				     x0 + (x + 1) * scale, y0 + (y + 1) * scale,
				     fg);
			}
		}
	}
}

/* ---- VT parser -------------------------------------------------------- */

enum { ST_NORMAL, ST_ESC, ST_CSI, ST_OSC };

static int vt_state;
static int csi_p[8], csi_n, csi_priv;

static void scroll_up(void)
{
	/* rows are COLS_MAX wide, not COLS: a short move shears the grid */
	memmove(&grid[0][0], &grid[1][0], (size_t)(ROWS - 1) * COLS_MAX);
	memset(&grid[ROWS - 1][0], ' ', (size_t)COLS);
	/* everything moved: forget the shadow so every cell is repainted */
	memset(shown, 0, sizeof(shown));
}

static void line_feed(void)
{
	if (cur_r == ROWS - 1)
		scroll_up();
	else
		cur_r++;
}

static void put_char(char ch)
{
	if (cur_c >= COLS) {
		cur_c = 0;
		line_feed();
	}
	grid[cur_r][cur_c] = ch;
	cur_c++;
}

static void erase_cells(int r, int c0, int c1)
{
	if (c1 > COLS) c1 = COLS;
	for (int c = c0; c < c1; c++)
		grid[r][c] = ' ';
}

static void clear_all(void)
{
	for (int r = 0; r < ROWS; r++)
		erase_cells(r, 0, COLS);
	cur_r = cur_c = 0;
}

static int csi_arg(int i)
{
	return i <= csi_n ? csi_p[i] : 0;
}

static int csi_val(int i)
{
	int v = csi_arg(i);

	return v ? v : 1;
}

static void csi_exec(char final)
{
	switch (final) {
	case 'H':
	case 'f':
		cur_r = clampi(csi_val(0) - 1, 0, ROWS - 1);
		cur_c = clampi(csi_val(1) - 1, 0, COLS - 1);
		break;
	case 'A':
		cur_r = clampi(cur_r - csi_val(0), 0, ROWS - 1);
		break;
	case 'B':
		cur_r = clampi(cur_r + csi_val(0), 0, ROWS - 1);
		break;
	case 'C':
		cur_c = clampi(cur_c + csi_val(0), 0, COLS - 1);
		break;
	case 'D':
		cur_c = clampi(cur_c - csi_val(0), 0, COLS - 1);
		break;
	case 'G':
		cur_c = clampi(csi_val(0) - 1, 0, COLS - 1);
		break;
	case 'd':
		cur_r = clampi(csi_val(0) - 1, 0, ROWS - 1);
		break;
	case 'J':
		switch (csi_arg(0)) {
		case 0:
			erase_cells(cur_r, cur_c, COLS);
			for (int r = cur_r + 1; r < ROWS; r++)
				erase_cells(r, 0, COLS);
			break;
		case 1:
			for (int r = 0; r < cur_r; r++)
				erase_cells(r, 0, COLS);
			erase_cells(cur_r, 0, cur_c + 1);
			break;
		default:
			clear_all();
			break;
		}
		break;
	case 'K':
		switch (csi_arg(0)) {
		case 0:
			erase_cells(cur_r, cur_c, COLS);
			break;
		case 1:
			erase_cells(cur_r, 0, cur_c + 1);
			break;
		default:
			erase_cells(cur_r, 0, COLS);
			break;
		}
		break;
	case 'L':
		for (int n = csi_val(0); n > 0; n--) {
			memmove(&grid[minv(ROWS - 1, cur_r + 1)][0],
				&grid[cur_r][0],
				(size_t)(ROWS - 1 - cur_r) * COLS_MAX);
			erase_cells(cur_r, 0, COLS);
		}
		memset(shown, 0, sizeof(shown));
		break;
	case 'M':
		for (int n = csi_val(0); n > 0; n--) {
			memmove(&grid[cur_r][0],
				&grid[minv(ROWS - 1, cur_r + 1)][0],
				(size_t)(ROWS - 1 - cur_r) * COLS_MAX);
			erase_cells(ROWS - 1, 0, COLS);
		}
		memset(shown, 0, sizeof(shown));
		break;
	case 'P':
		for (int n = csi_val(0); n > 0; n--) {
			memmove(&grid[cur_r][cur_c], &grid[cur_r][cur_c + 1],
				(size_t)(COLS - 1 - cur_c));
			grid[cur_r][COLS - 1] = ' ';
		}
		break;
	default:
		/* m (SGR), h/l (modes), r (scroll region), n/t: not rendered */
		break;
	}
}

static void vt_feed(uint8_t b)
{
	switch (vt_state) {
	case ST_NORMAL:
		if (b == 0x1b) {
			vt_state = ST_ESC;
			break;
		}
		if (b == '\r') {
			cur_c = 0;
		} else if (b == '\n') {
			line_feed();
		} else if (b == '\b') {
			if (cur_c > 0)
				cur_c--;
		} else if (b == '\t') {
			cur_c = (cur_c / 8 + 1) * 8;
			if (cur_c >= COLS) {
				cur_c = 0;
				line_feed();
			}
		} else if (b == 0x0c) {
			clear_all();
		} else if (b == 0x07 || b < 0x20) {
			/* bell and the rest of the C0 set: nothing to draw */
		} else if (b < 0x80) {
			put_char((char)b);
		} else if ((b & 0xc0) != 0x80) {
			/* multi-byte sequence: the font is ASCII only */
			put_char('?');
		}
		break;
	case ST_ESC:
		if (b == '[') {
			vt_state = ST_CSI;
			csi_n = 0;
			csi_priv = 0;
			memset(csi_p, 0, sizeof(csi_p));
		} else if (b == ']') {
			vt_state = ST_OSC;
		} else {
			vt_state = ST_NORMAL;	/* ESC ( ) # = ... */
		}
		break;
	case ST_CSI:
		if (b >= '0' && b <= '9') {
			if (csi_n < 8)
				csi_p[csi_n] = csi_p[csi_n] * 10 + (b - '0');
		} else if (b == ';') {
			if (csi_n < 7)
				csi_n++;
		} else if (b == '?') {
			csi_priv = 1;
		} else if (b >= 0x40 && b <= 0x7e) {
			csi_exec((char)b);
			vt_state = ST_NORMAL;
		} else if (b < 0x20) {
			/* stray control byte inside a sequence: run it */
			vt_state = ST_NORMAL;
			vt_feed(b);
		}
		break;
	case ST_OSC:
		if (b == 0x07 || b == 0x1b)
			vt_state = ST_NORMAL;
		break;
	}
}

/* ---- painting --------------------------------------------------------- */

static int flush_damage(void)
{
	int painted = 0;

	for (int r = 0; r < ROWS; r++) {
		for (int c = 0; c < COLS; c++) {
			if (shown[r][c] == grid[r][c])
				continue;
			paint_cell(buf[0], r, c, grid[r][c]);
			paint_cell(buf[1], r, c, grid[r][c]);
			shown[r][c] = grid[r][c];
			mark_cell(r);
			painted = 1;
		}
	}
	return painted;
}

static int draw_cursor(int on)
{
	static int last_r = -1, last_c = -1, last_on = -1;
	int x0 = ox + cur_c * cellw, y0 = oy + cur_r * cellh;
	int painted = on != last_on;
	int moved = last_r >= 0 && (last_r != cur_r || last_c != cur_c);

	/* the cell we just left must not keep an inverse cursor behind */
	if (moved) {
		paint_cell(buf[0], last_r, last_c, grid[last_r][last_c]);
		paint_cell(buf[1], last_r, last_c, grid[last_r][last_c]);
		mark_cell(last_r);
		painted = 1;
	}
	last_r = cur_r;
	last_c = cur_c;
	last_on = on;

	for (int i = 0; i < 2; i++) {
		if (!on) {
			paint_cell(buf[i], cur_r, cur_c, grid[cur_r][cur_c]);
			continue;
		}
		fill(buf[i], x0, y0, x0 + cellw, y0 + cellh, C_CUR);
		draw_glyph(buf[i], cur_r, cur_c, grid[cur_r][cur_c], C_BG);
	}
	mark_cell(cur_r);
	return painted;
}

static void draw_header(uint64_t t, uint32_t seq)
{
	char left[32], right[64];
	int sc = SC + 1, h = 8;

	/*
	 * Pin the rule to the title block instead of to oy: anchoring it at
	 * oy - 2 * STRIP_H made it touch the first row of glyphs.
	 */
	for (int i = 0; i < 2; i++) {
		fill(buf[i], 0, 0, W, HDR_H, C_BG);
		fill(buf[i], 0, HDR_H - 2 * STRIP_H, W, HDR_H, C_ACC);
	}
	mark_dirty(0, HDR_H);

	snprintf(left, sizeof(left), "spawn0 console");
	snprintf(right, sizeof(right), "up %us  seq %u  %dx%d",
		 (unsigned)(t / 1000), seq, COLS, ROWS);

	for (int i = 0; i < 2; i++) {
		draw_text(buf[i], ox, h, sc, left, C_FG);
		draw_text(buf[i], W - ox - (int)strlen(right) * FONT_W * sc, h, sc,
			  right, C_DIM);
	}
}

/* ---- /dev/mem --------------------------------------------------------- */

/*
 * /dev/mem is the natural node, but devtmpfs may refuse mknod(); a node on
 * the initramfs tmpfs works just as well because the char device is what
 * matters, not the path.
 */
static int open_mem(void)
{
	static const char *paths[] = { "/dev/mem", "/tmp/.mem", "/.mem" };
	int fd = -1;

	for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
		unlink(paths[i]);
		if (mknod(paths[i], S_IFCHR | 0600, makedev(1, 1)) < 0)
			continue;
		fd = open(paths[i], O_RDWR | O_SYNC);
		if (fd >= 0) {
			printf("mkfbfeed: using %s\n", paths[i]);
			return fd;
		}
	}
	return -1;
}

/* ---- main ------------------------------------------------------------- */

static uint64_t mono_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int drain_ring(uint8_t *base, int budget)
{
	uint32_t size = hdr->con_size, off = hdr->con_off;
	uint32_t head = hdr->con_head, tail = hdr->con_tail;

	if (!size || (size & (size - 1)) || off + size > MKFB_PIX_OFF)
		return 0;

	while (tail != head && budget-- > 0) {
		vt_feed(base[off + (tail & (size - 1))]);
		tail++;
		if (!(tail & 0x3f))
			head = hdr->con_head;
	}
	hdr->con_tail = tail;
	return (int)(head - tail);
}

int main(int argc, char **argv)
{
	unsigned long long phys = 0, size = 0;
	char cmdline[1024] = "";
	const char *p;
	int fd, len;
	uint8_t *base;
	uint64_t start, last_hdr = 0;
	long run_secs = 900;
	size_t frame_sz;
	uint32_t seq = 0;

	mkdir("/proc", 0755);
	mkdir("/sys", 0755);
	mkdir("/dev", 0755);
	mount("proc", "/proc", "proc", 0, NULL);

	fd = open("/proc/cmdline", O_RDONLY);
	if (fd >= 0) {
		len = read(fd, cmdline, sizeof(cmdline) - 1);
		if (len > 0)
			cmdline[len] = 0;
		close(fd);
	}
	p = strstr(cmdline, "mkfb=");
	if (p)
		sscanf(p + 5, "%llx,%llx", &phys, &size);
	if (phys && !size)
		size = 24ULL << 20;

	if (argc > 1)
		phys = strtoull(argv[1], NULL, 0);
	if (argc > 2)
		size = strtoull(argv[2], NULL, 0);
	if (argc > 3)
		W = atoi(argv[3]);
	if (argc > 4)
		H = atoi(argv[4]);
	if (argc > 5)
		run_secs = atol(argv[5]);

	if (!phys || !size) {
		printf("mkfbfeed: no mkfb= parameter\n");
		for (;;)
			sleep(3600);
	}

	fd = open_mem();
	if (fd < 0) {
		printf("mkfbfeed: open /dev/mem failed\n");
		for (;;)
			sleep(3600);
	}

	base = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, phys);
	if (base == MAP_FAILED) {
		printf("mkfbfeed: mmap 0x%llx+0x%llx failed\n", phys, size);
		for (;;)
			sleep(3600);
	}

	frame_sz = (size_t)W * H * 4;
	if (MKFB_PIX_OFF + 2 * frame_sz > size ||
	    MKFB_RING_OFF + MKFB_RING_SIZE > MKFB_PIX_OFF) {
		printf("mkfbfeed: region too small (0x%llx)\n", size);
		for (;;)
			sleep(3600);
	}

	/* pick a cell size that fills the panel width for COLS columns */
	SC = W / (COLS * FONT_W);
	if (SC < 1)
		SC = 1;
	cellw = FONT_W * SC;
	cellh = FONT_H * SC;
	ox = (W - COLS * cellw) / 2;
	oy = H - ROWS * cellh - 8;

	C_BG = rgb(0x10, 0x10, 0x14);
	C_FG = rgb(0xe4, 0xe4, 0xe4);
	C_DIM = rgb(0x60, 0x60, 0x6c);
	C_ACC = rgb(0xd0, 0x80, 0x20);
	C_CUR = rgb(0xf0, 0xf0, 0xf0);

	hdr = (struct mkfb_hdr *)base;
	hdr->width = (uint32_t)W;
	hdr->height = (uint32_t)H;
	hdr->stride = (uint32_t)W * 4;
	hdr->format = 0;
	hdr->seq = 0;
	hdr->frame = 0;
	hdr->fps = 1;		/* mapped */
	hdr->cols = (uint32_t)COLS;
	hdr->rows = (uint32_t)ROWS;
	hdr->cell = (uint32_t)cellw | ((uint32_t)cellh << 16);
	hdr->ack = 0;
	hdr->dirty_y0 = 0;
	hdr->dirty_y1 = (uint32_t)H;
	hdr->con_off = MKFB_RING_OFF;
	hdr->con_size = MKFB_RING_SIZE;
	hdr->con_tail = hdr->con_head;	/* drop whatever queued before us */
	__sync_synchronize();
	hdr->magic = MKFB_MAGIC;

	buf[0] = base + MKFB_PIX_OFF;
	buf[1] = base + MKFB_PIX_OFF + frame_sz;

	memset(grid, ' ', sizeof(grid));
	memset(shown, 0, sizeof(shown));
	cur_r = cur_c = 0;

	start = mono_ms();
	for (int i = 0; i < 2; i++) {
		fill(buf[i], 0, 0, W, H, C_BG);
		memset(shown, 0, sizeof(shown));
	}
	printf("mkfbfeed: full paint took %llu ms\n",
	       (unsigned long long)(mono_ms() - start));

	hdr->fps = 3;		/* terminal mode, buffers ready */

	uint64_t last_pub = 0;

	dy0 = 0;
	dy1 = H;		/* the first publish syncs the whole panel */

	for (uint64_t loops = 0; run_secs <= 0 || loops < (uint64_t)run_secs * 20;
	     loops++) {
		uint64_t t = mono_ms() - start;
		int on = (int)((t / 500) & 1);
		int idle;

		int painted = 0;

		/* take the whole ring first: consuming is never rate limited */
		drain_ring(base, MKFB_RING_SIZE);

		/*
		 * The host memcpy()s a published frame into its DRM buffer, which on
		 * this board takes longer than one of our passes.  Painting while
		 * that copy is in flight puts a half updated cell on the panel, so
		 * hold off until the host reports it is done.  The ring above keeps
		 * being drained, so the console does not stall meanwhile.
		 */
		if (seq && hdr->ack != seq) {
			usleep(2000);
			continue;
		}

		painted |= flush_damage();
		painted |= draw_cursor(on);
		if (t / 1000 != last_hdr) {
			draw_header(t, seq);
			last_hdr = t / 1000;
			painted = 1;
		}

		/*
		 * Publish only when something actually changed, and rate limit it
		 * while output keeps coming: each publish costs the host a 13.5 MB
		 * copy, which the panel would not survive at input rate.
		 */
		idle = hdr->con_head == hdr->con_tail;
		if (painted && (idle || t - last_pub >= PUB_MS)) {
			__sync_synchronize();
			hdr->frame = (uint32_t)back;
			hdr->dirty_y0 = (uint32_t)dy0;
			hdr->dirty_y1 = (uint32_t)dy1;
			dy0 = H;
			dy1 = 0;
			seq++;
			__sync_synchronize();
			hdr->seq = seq;
			__sync_synchronize();
			back ^= 1;
			painted = 0;
			last_pub = t;
		}
		usleep(idle ? 16000 : 2000);
	}

	return 0;
}
