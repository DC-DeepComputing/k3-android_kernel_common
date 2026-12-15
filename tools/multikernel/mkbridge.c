/*
 * mkbridge - bridge a host UART to a multikernel instance console.
 *
 *   mkbridge [--tty /dev/ttyS1] [--inst 1] [--baud 115200] [--fb PHYS]
 *
 * Opens the UART in raw mode, connects to /dev/mktty (write "<inst>\n"),
 * then pumps bytes in both directions with poll(2).
 *
 * With --fb it also copies everything the instance writes to the console into
 * the text ring of the shared framebuffer (mkfb_shared.h), so a spawn-side
 * renderer can paint it on the eDP panel.  The ring has to be reached through
 * /dev/mem: that is the mapping the spawn uses, and a dmabuf mapping of the
 * same pages is not coherent with it.
 *
 * Build (static riscv64, bionic): see build_bridge.sh.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/un.h>
#include <termios.h>
#include <unistd.h>

#include "mkfb_shared.h"

#define BUF_SZ 1024
#define FB_MAP	(32u << 20)	/* same size mkfb allocated; only the
				 * first pages are touched, but a short
				 * mapping does not behave (SEGV_ACCERR) */

static int set_raw(int fd, speed_t speed)
{
	struct termios t;

	if (tcgetattr(fd, &t) < 0)
		return -1;
	cfmakeraw(&t);
	cfsetispeed(&t, speed);
	cfsetospeed(&t, speed);
	t.c_cflag |= CLOCAL | CREAD;
	t.c_cflag &= ~CRTSCTS;
	t.c_cc[VMIN] = 1;
	t.c_cc[VTIME] = 0;
	return tcsetattr(fd, TCSANOW, &t);
}

static int write_all(int fd, const char *buf, size_t len)
{
	size_t off = 0;

	while (off < len) {
		ssize_t w = write(fd, buf + off, len - off);
		if (w < 0) {
			if (errno == EINTR)
				continue;
			if (errno == EAGAIN) {
				struct pollfd p = { .fd = fd, .events = POLLOUT };
				if (poll(&p, 1, 1000) <= 0)
					return -1;
				continue;
			}
			return -1;
		}
		off += (size_t)w;
	}
	return 0;
}

static void *open_fb(unsigned long long phys)
{
	void *p;
	int fd;

	fd = open("/dev/mem", O_RDWR | O_SYNC);
	if (fd < 0) {
		/* /data is mounted nodev, so the node has to live elsewhere. */
		unlink("/tmp/.mem");
		if (mknod("/tmp/.mem", S_IFCHR | 0600, makedev(1, 1)) == 0)
			fd = open("/tmp/.mem", O_RDWR | O_SYNC);
	}
	if (fd < 0) {
		fprintf(stderr, "open /dev/mem: %s\n", strerror(errno));
		return NULL;
	}
	p = mmap(NULL, FB_MAP, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
		 (off_t)phys);
	/* keep fd open: the pfnmap has no vm_ops to hold the mapping up */
	if (p == MAP_FAILED) {
		fprintf(stderr, "mmap 0x%llx: %s\n", phys, strerror(errno));
		return NULL;
	}
	return p;
}

/* Append console bytes to the ring the spawn reads. */
/*
 * Wait until the ring has room for n more bytes.  Overwriting unread bytes
 * corrupts the console stream (lines lose their head and merge into the next
 * one), so stall instead: the spawn stops draining the tty as well, which
 * pushes the backpressure all the way to the writer.
 */
static int con_room(struct mkfb_hdr *h, uint32_t n)
{
	uint32_t size = h->con_size;

	for (int i = 0; i < 5000; i++) {
		if ((uint32_t)(h->con_head - h->con_tail) + n < size)
			return 1;
		usleep(1000);
	}
	return 0;
}

static void con_push(void *base, const uint8_t *p, uint32_t n)
{
	struct mkfb_hdr *h = base;
	uint32_t off = h->con_off, size = h->con_size, head = h->con_head;
	static int warned;

	if (h->magic != MKFB_MAGIC)
		return;			/* the spawn has not set the ring up yet */
	if (!size || (size & (size - 1)) || off + size > FB_MAP || n >= size)
		return;

	if (!con_room(h, n)) {
		if (!warned) {
			fprintf(stderr, "console ring full, dropping %u bytes\n", n);
			warned = 1;
		}
		return;
	}
	warned = 0;

	while (n) {
		uint32_t pos = head & (size - 1);
		uint32_t chunk = size - pos;
		volatile uint8_t *dst = (volatile uint8_t *)base + off + pos;

		if (chunk > n)
			chunk = n;
		/* plain stores: memcpy() into this pfnmap faults on this SoC */
		for (uint32_t i = 0; i < chunk; i++)
			dst[i] = p[i];
		head += chunk;
		p += chunk;
		n -= chunk;
	}
	__sync_synchronize();
	h->con_head = head;
	__sync_synchronize();
}

/*
 * The panel is not a terminal: it paints the byte stream, it cannot answer
 * one.  busybox's line editor sends ESC[6n on every redraw and reads the
 * reply before it does anything else, so without an answer the console hangs
 * on the first key press, and the fix has to sit where the other end of the
 * serial line is - here.
 *
 * So this follows the stream the way a terminal would and reports the cursor
 * when asked.  It sees the echo of what the keyboard writes, so it stays in
 * step with the instance without ever reading its input.
 */
static int term_cols = 80, term_rows = 24;
static int term_x, term_y;
static int esc_state;			/* 0 text, 1 after ESC, 2 in CSI */
static int esc_arg[2], esc_nargs;

static int clamp(int v, int lo, int hi)
{
	return v < lo ? lo : v > hi ? hi : v;
}

static void term_putc(int c)
{
	int n;

	if (esc_state == 1) {
		if (c == '[') {
			esc_state = 2;
			esc_nargs = 0;
			esc_arg[0] = esc_arg[1] = 0;
		} else {
			esc_state = 0;	/* two byte sequence, no move */
		}
		return;
	}
	if (esc_state == 2) {
		if (c >= '0' && c <= '9') {
			if (esc_nargs < 2)
				esc_arg[esc_nargs] = esc_arg[esc_nargs] * 10 +
						     (c - '0');
			return;
		}
		if (c == ';') {
			if (esc_nargs < 1)
				esc_nargs = 1;
			return;
		}
		n = esc_arg[0] ? esc_arg[0] : 1;
		switch (c) {
		case 'A':
			term_y = clamp(term_y - n, 0, term_rows - 1);
			break;
		case 'B':
			term_y = clamp(term_y + n, 0, term_rows - 1);
			break;
		case 'C':
			term_x = clamp(term_x + n, 0, term_cols - 1);
			break;
		case 'D':
			term_x = clamp(term_x - n, 0, term_cols - 1);
			break;
		case 'H':
		case 'f':
			term_y = clamp(n - 1, 0, term_rows - 1);
			term_x = clamp((esc_arg[1] ? esc_arg[1] : 1) - 1, 0,
				       term_cols - 1);
			break;
		default:
			break;		/* SGR, erase, modes: no move */
		}
		esc_state = 0;
		return;
	}

	switch (c) {
	case 0x1b:
		esc_state = 1;
		return;
	case '\r':
		term_x = 0;
		return;
	case '\n':
		term_y = clamp(term_y + 1, 0, term_rows - 1);
		return;
	case '\b':
		if (term_x)
			term_x--;
		return;
	case '\t':
		term_x = clamp((term_x + 8) & ~7, 0, term_cols - 1);
		return;
	default:
		break;
	}
	if (c < 0x20 || c == 0x7f)
		return;			/* other control chars */
	if ((c & 0xc0) == 0x80)
		return;			/* UTF-8 continuation byte */
	if (++term_x >= term_cols) {
		term_x = 0;
		term_y = clamp(term_y + 1, 0, term_rows - 1);
	}
}

/*
 * Answer the terminal.  Rows and columns are 1 based there, and a plain
 * "1;1" is better than silence if the stream has not been followed yet.
 */
static void term_answer(int fd)
{
	char rep[24];
	int len = snprintf(rep, sizeof(rep), "\033[%d;%dR",
			   term_y + 1, term_x + 1);

	(void)write_all(fd, rep, (size_t)len);
}

/* The grid the panel paints, so wrapping here matches it. */
static void term_geom(void *fb)
{
	struct mkfb_hdr *h = fb;

	if (!h || h->magic != MKFB_MAGIC || !h->cols || !h->rows)
		return;
	term_cols = (int)h->cols;
	term_rows = (int)h->rows;
}

static int forward(int uart, const char *p, size_t n, void *fb, int tee)
{
	if (n == 0)
		return 0;
	if (write_all(uart, p, n) < 0)
		return -1;
	if (fb)
		con_push(fb, (const uint8_t *)p, (uint32_t)n);
	if (tee >= 0)
		(void)write_all(tee, p, n);
	return 0;
}

/*
 * Forward console output, except for ESC[6n, which is answered here.  A query
 * can straddle two reads, so up to three trailing bytes are held back.
 */
#define DSR	"\033[6n"
#define DSR_LEN	4

static int pump_console(int uart, int mk, const char *buf, size_t n,
			void *fb, int tee)
{
	static char carry[DSR_LEN];
	static int ncarry;
	char tmp[4096 + DSR_LEN];
	size_t len, i, start = 0, keep = 0, k, end, fresh;

	if (n > 4096)
		n = 4096;
	term_geom(fb);
	fresh = (size_t)ncarry;
	memcpy(tmp, carry, fresh);
	memcpy(tmp + fresh, buf, n);
	len = fresh + n;
	ncarry = 0;

	/* A tail that is still a prefix of the query waits for the next read. */
	for (k = len < DSR_LEN - 1 ? len : DSR_LEN - 1; k > 0; k--) {
		if (!memcmp(tmp + len - k, DSR, k)) {
			keep = k;
			break;
		}
	}
	end = len - keep;

	/* Follow what the terminal would see, once per byte. */
	for (i = fresh; i < end; i++)
		term_putc((unsigned char)tmp[i]);

	for (i = 0; i + DSR_LEN <= end; i++) {
		if (tmp[i] != '\033' || memcmp(tmp + i, DSR, DSR_LEN))
			continue;
		if (i > start && forward(uart, tmp + start, i - start, fb, tee) < 0)
			return -1;
		/* Without a panel there may be a real terminal on the other
		 * end of the UART, and then it is the one that answers. */
		if (fb)
			term_answer(mk);
		i += DSR_LEN - 1;
		start = i + 1;
	}
	if (end > start && forward(uart, tmp + start, end - start, fb, tee) < 0)
		return -1;
	if (keep)
		memcpy(carry, tmp + end, keep);
	ncarry = (int)keep;
	return 0;
}

/*
 * Only one connection on /dev/mktty receives the console output, and it is
 * the most recently bound one.  Anything else that wants to *write* to the
 * instance would take the panel's output away just by connecting, so input
 * from outside - mkkey, a test script - comes through here instead and this
 * stays the only connection there is.
 */
static int sock_listen(const char *path)
{
	struct sockaddr_un sa;
	const char *slash;
	char dir[160];
	mode_t old;
	int fd;

	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -1;
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", path);
	unlink(path);
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		slash = strrchr(path, '/');
		if (!slash || (size_t)(slash - path) >= sizeof(dir)) {
			close(fd);
			return -1;
		}
		memcpy(dir, path, (size_t)(slash - path));
		dir[slash - path] = '\0';
		old = umask(0);
		mkdir(dir, 0777);
		umask(old);
		if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
			close(fd);
			return -1;
		}
	}
	chmod(path, 0666);
	if (listen(fd, 4) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static void usage(void)
{
	fprintf(stderr,
		"usage: mkbridge [--tty /dev/ttyS1] [--inst 1] [--baud 115200]"
		" [--fb PHYS] [--tee FILE] [--sock PATH] [-v]\n");
}
int main(int argc, char **argv)
{
	const char *tty = "/dev/ttyS1";
	const char *inst = "1";
	const char *tee_path = NULL;
	const char *sock_path = "/data/local/tmp/mk/mkbridge.sock";
	unsigned long long fb_phys = 0;
	speed_t speed = B115200;
	int verbose = 0;
	int uart, mktty, tee = -1, i;
	int lsn = -1;
	struct pollfd pfd[4];
	char buf[BUF_SZ];
	char id[32];
	long rx_uart = 0, rx_mk = 0;
	void *fb = NULL;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--tty") && i + 1 < argc) {
			tty = argv[++i];
		} else if (!strcmp(argv[i], "--inst") && i + 1 < argc) {
			inst = argv[++i];
		} else if (!strcmp(argv[i], "--fb") && i + 1 < argc) {
			fb_phys = strtoull(argv[++i], NULL, 0);
		} else if (!strcmp(argv[i], "--baud") && i + 1 < argc) {
			long b = strtol(argv[++i], NULL, 10);
			switch (b) {
			case 9600: speed = B9600; break;
			case 19200: speed = B19200; break;
			case 38400: speed = B38400; break;
			case 57600: speed = B57600; break;
			case 115200: speed = B115200; break;
			case 921600: speed = B921600; break;
			default:
				fprintf(stderr, "unsupported baud %ld\n", b);
				return 2;
			}
		} else if (!strcmp(argv[i], "--tee") && i + 1 < argc) {
			tee_path = argv[++i];
		} else if (!strcmp(argv[i], "--sock") && i + 1 < argc) {
			sock_path = argv[++i];
		} else if (!strcmp(argv[i], "-v")) {
			verbose = 1;
		} else {
			usage();
			return 2;
		}
	}

	uart = open(tty, O_RDWR | O_NOCTTY);
	if (uart < 0) {
		fprintf(stderr, "open %s: %s\n", tty, strerror(errno));
		return 1;
	}
	if (set_raw(uart, speed) < 0)
		fprintf(stderr, "warning: %s: tcsetattr: %s\n", tty,
			strerror(errno));

	mktty = open("/dev/mktty", O_RDWR);
	if (mktty < 0) {
		fprintf(stderr, "open /dev/mktty: %s\n", strerror(errno));
		return 1;
	}

	snprintf(id, sizeof(id), "%s\n", inst);
	if (write_all(mktty, id, strlen(id)) < 0) {
		fprintf(stderr, "bind instance %s: %s\n", inst, strerror(errno));
		return 1;
	}
	fprintf(stderr, "mkbridge: %s <-> mktty instance %s\n", tty, inst);

	if (tee_path) {
		tee = open(tee_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (tee < 0)
			fprintf(stderr, "open %s: %s\n", tee_path, strerror(errno));
	}

	if (fb_phys) {
		fb = open_fb(fb_phys);
		if (!fb)
			fprintf(stderr, "mkbridge: no shared fb, "
				"the panel will not show the console\n");
	}

	pfd[0].fd = uart;
	pfd[0].events = POLLIN;
	pfd[1].fd = mktty;
	pfd[1].events = POLLIN;

	lsn = sock_listen(sock_path);
	if (lsn < 0)
		fprintf(stderr, "mkbridge: %s: %s (keyboard input disabled)\n",
			sock_path, strerror(errno));
	pfd[2].fd = lsn;
	pfd[2].events = POLLIN;
	pfd[3].fd = -1;			/* accepted input client */
	pfd[3].events = POLLIN;

	for (;;) {
		if (poll(pfd, 4, -1) < 0) {
			if (errno == EINTR)
				continue;
			fprintf(stderr, "poll: %s\n", strerror(errno));
			return 1;
		}

		/* keys and the like, from a local program */
		if (pfd[3].fd >= 0 &&
		    (pfd[3].revents & (POLLIN | POLLHUP | POLLERR))) {
			ssize_t n = read(pfd[3].fd, buf, sizeof(buf));

			if (n < 0 && (errno == EINTR || errno == EAGAIN)) {
				/* transient, try again next round */
			} else if (n <= 0) {
				close(pfd[3].fd);
				pfd[3].fd = -1;
			} else if (write_all(mktty, buf, (size_t)n) < 0) {
				fprintf(stderr, "write: %s\n", strerror(errno));
				return 1;
			} else if (verbose) {
				fprintf(stderr, "mkbridge: sock->mk %zd bytes\n", n);
			}
		}

		if (lsn >= 0 && (pfd[2].revents & POLLIN)) {
			int c = accept(lsn, NULL, NULL);

			if (c >= 0) {
				if (pfd[3].fd >= 0)
					close(pfd[3].fd);
				pfd[3].fd = c;
			}
		}

		/* instance console out */
		if (pfd[1].revents & (POLLIN | POLLHUP | POLLERR)) {
			ssize_t n = read(mktty, buf, sizeof(buf));

			if (n < 0 && errno != EINTR && errno != EAGAIN) {
				fprintf(stderr, "read mktty: %s\n",
					strerror(errno));
				return 1;
			}
			if (n == 0) {
				fprintf(stderr, "mkbridge: eof on mktty\n");
				return 0;
			}
			if (n > 0) {
				rx_mk += n;
				if (pump_console(uart, mktty, buf, (size_t)n,
						 fb, tee) < 0) {
					fprintf(stderr, "write: %s\n",
						strerror(errno));
					return 1;
				}
				if (verbose)
					fprintf(stderr, "mkbridge: mk->uart %zd"
						" bytes (uart=%ld mk=%ld)\n", n,
						rx_uart, rx_mk);
			}
		}

		/* keyboard terminal, if one is still on the UART */
		if (pfd[0].revents & (POLLIN | POLLHUP | POLLERR)) {
			ssize_t n = read(uart, buf, sizeof(buf));

			if (n < 0 && errno != EINTR && errno != EAGAIN) {
				fprintf(stderr, "read %s: %s\n", tty,
					strerror(errno));
				return 1;
			}
			if (n == 0) {
				fprintf(stderr, "mkbridge: eof on %s\n", tty);
				return 0;
			}
			if (n > 0) {
				if (write_all(mktty, buf, (size_t)n) < 0) {
					fprintf(stderr, "write: %s\n",
						strerror(errno));
					return 1;
				}
				rx_uart += n;
				if (verbose)
					fprintf(stderr, "mkbridge: uart->mk %zd"
						" bytes (uart=%ld mk=%ld)\n", n,
						rx_uart, rx_mk);
			}
		}
	}
}
