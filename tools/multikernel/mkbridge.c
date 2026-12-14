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
#include <sys/stat.h>
#include <sys/sysmacros.h>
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
}

static void usage(void)
{
	fprintf(stderr,
		"usage: mkbridge [--tty /dev/ttyS1] [--inst 1] [--baud 115200]"
		" [--fb PHYS] [--tee FILE] [-v]\n");
}

int main(int argc, char **argv)
{
	const char *tty = "/dev/ttyS1";
	const char *inst = "1";
	const char *tee_path = NULL;
	unsigned long long fb_phys = 0;
	speed_t speed = B115200;
	int verbose = 0;
	int uart, mktty, tee = -1, i;
	struct pollfd pfd[2];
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

	for (;;) {
		if (poll(pfd, 2, -1) < 0) {
			if (errno == EINTR)
				continue;
			fprintf(stderr, "poll: %s\n", strerror(errno));
			return 1;
		}
		for (i = 0; i < 2; i++) {
			ssize_t n;
			int dst;

			if (!(pfd[i].revents & (POLLIN | POLLHUP | POLLERR)))
				continue;
			n = read(pfd[i].fd, buf, sizeof(buf));
			if (n < 0) {
				if (errno == EINTR || errno == EAGAIN)
					continue;
				fprintf(stderr, "read: %s\n", strerror(errno));
				return 1;
			}
			if (n == 0) {
				fprintf(stderr, "mkbridge: eof on %s\n",
					i == 0 ? tty : "mktty");
				return 0;
			}
			dst = i == 0 ? mktty : uart;
			if (write_all(dst, buf, (size_t)n) < 0) {
				fprintf(stderr, "write: %s\n", strerror(errno));
				return 1;
			}
			if (i == 0) {
				rx_uart += n;
			} else {
				rx_mk += n;
				if (fb)
					con_push(fb, (const uint8_t *)buf,
						 (uint32_t)n);
			}
			if (i == 1 && tee >= 0)
				(void)write_all(tee, buf, (size_t)n);
			if (verbose)
				fprintf(stderr, "mkbridge: %s %zd bytes (uart=%ld mk=%ld)\n",
					i == 0 ? "uart->mk" : "mk->uart", n,
					rx_uart, rx_mk);
		}
	}
}
