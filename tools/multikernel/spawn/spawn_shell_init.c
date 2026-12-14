// SPDX-License-Identifier: GPL-2.0
/*
 * Minimal init for a multikernel spawn instance.
 *
 * Mounts the usual pseudo filesystems, then runs an interactive shell on
 * /dev/mktty0.  The host side bridges that tty to a real UART (mkbridge),
 * so the spawn gets a usable console on COM21.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#define SHELL_PATH	"/bin/sh"
#define SPAWN_TTY	"/dev/mktty0"

static void klog(const char *fmt, ...)
{
	char buf[512];
	va_list ap;
	ssize_t nw;
	int n, fd;

	va_start(ap, fmt);
	n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n <= 0)
		return;

	/* spawn has no UART of its own: fd 1 is the mktty console. */
	nw = write(1, buf, n);
	(void)nw;

	fd = open("/dev/kmsg", O_WRONLY);
	if (fd >= 0) {
		nw = write(fd, buf, n);
		(void)nw;
		close(fd);
	}
}

static void write_str(const char *path, const char *s)
{
	ssize_t nw;
	int fd = open(path, O_WRONLY);

	if (fd < 0)
		return;
	nw = write(fd, s, strlen(s));
	(void)nw;
	close(fd);
}

static void mount_pseudo(void)
{
	mkdir("/proc", 0755);
	mkdir("/sys", 0755);
	mkdir("/dev", 0755);
	mkdir("/tmp", 0777);
	mkdir("/root", 0700);

	mount("proc", "/proc", "proc", 0, NULL);
	mount("sysfs", "/sys", "sysfs", 0, NULL);
	mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
	mount("tmpfs", "/tmp", "tmpfs", 0, NULL);
}

/*
 * devtmpfs normally publishes the node as soon as the tty driver registers,
 * but the driver may come up before /dev is mounted.  Recreate it from
 * sysfs if it is missing.
 */
static void ensure_tty_node(void)
{
	char buf[64], *colon;
	int fd, len, maj, min;

	if (access(SPAWN_TTY, F_OK) == 0)
		return;

	fd = open("/sys/class/tty/mktty0/dev", O_RDONLY);
	if (fd < 0) {
		klog("SPAWN: no %s and no sysfs entry (%s)\n", SPAWN_TTY,
		     strerror(errno));
		return;
	}
	len = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (len <= 0) {
		klog("SPAWN: cannot read tty major/minor\n");
		return;
	}
	buf[len] = '\0';
	colon = strchr(buf, ':');
	if (!colon)
		return;
	*colon = '\0';
	maj = atoi(buf);
	min = atoi(colon + 1);
	unlink(SPAWN_TTY);
	if (mknod(SPAWN_TTY, S_IFCHR | 0600, makedev(maj, min)) == 0)
		klog("SPAWN: created %s (%d:%d)\n", SPAWN_TTY, maj, min);
	else
		klog("SPAWN: mknod %s failed: %s\n", SPAWN_TTY, strerror(errno));
}

/*
 * If the host told us where its shared framebuffer lives
 * (mkfb=<phys>,<size>,<w>,<h> on the kernel command line), start the writer
 * that paints into it.  The host displays those frames on the eDP panel.
 */
static void start_feed(void)
{
	char cmdline[1024], p1[32], p2[32], p3[24], p4[24];
	unsigned long long phys = 0, size = 0;
	int fd, len, w = 0, h = 0;
	char *p;
	pid_t pid;

	fd = open("/proc/cmdline", O_RDONLY);
	if (fd < 0)
		return;
	len = read(fd, cmdline, sizeof(cmdline) - 1);
	close(fd);
	if (len <= 0)
		return;
	cmdline[len] = '\0';

	p = strstr(cmdline, "mkfb=");
	if (!p)
		return;
	if (sscanf(p + 5, "%llx,%llx,%d,%d", &phys, &size, &w, &h) < 2)
		return;
	if (!phys || !size) {
		klog("SPAWN: bogus mkfb= region\n");
		return;
	}

	pid = fork();
	if (pid < 0) {
		klog("SPAWN: fork feed failed: %s\n", strerror(errno));
		return;
	}
	if (pid == 0) {
		int nullfd = open("/dev/null", O_RDWR);
		int logfd = open("/dev/kmsg", O_WRONLY);

		if (nullfd >= 0)
			dup2(nullfd, 0);
		if (logfd >= 0) {
			dup2(logfd, 1);
			dup2(logfd, 2);
		}
		snprintf(p1, sizeof(p1), "0x%llx", phys);
		snprintf(p2, sizeof(p2), "%llu", size);
		snprintf(p3, sizeof(p3), "%d", w);
		snprintf(p4, sizeof(p4), "%d", h);
		execl("/bin/mkfbfeed", "mkfbfeed", p1, p2, p3, p4, "0",
		      (char *)NULL);
		_exit(127);
	}
	klog("SPAWN: feed pid %d shm 0x%llx+0x%llx %dx%d\n", (int)pid, phys,
	     size, w, h);
}

/* Populate /bin with applet links; harmless if it partially fails. */
static void install_applets(void)
{
	pid_t p = fork();

	if (p == 0) {
		int fd = open("/dev/null", O_WRONLY);

		if (fd >= 0) {
			dup2(fd, 1);
			dup2(fd, 2);
		}
		execl("/bin/busybox", "busybox", "--install", "-s", "/bin",
		      (char *)NULL);
		_exit(127);
	}
	if (p > 0)
		waitpid(p, NULL, 0);
}

static void run_shell_once(void)
{
	pid_t p = fork();
	int status;

	if (p < 0) {
		klog("SPAWN: fork failed: %s\n", strerror(errno));
		sleep(2);
		return;
	}

	if (p == 0) {
		struct winsize ws = { .ws_row = 44, .ws_col = 140 };
		int fd;

		setsid();
		fd = open(SPAWN_TTY, O_RDWR);
		if (fd < 0) {
			klog("SPAWN: open %s failed: %s\n", SPAWN_TTY,
			     strerror(errno));
			_exit(1);
		}
		if (ioctl(fd, TIOCSCTTY, 0) < 0)
			klog("SPAWN: TIOCSCTTY failed: %s\n", strerror(errno));
		/* Without a window size n_tty echoes with a bogus width. */
		if (ioctl(fd, TIOCSWINSZ, &ws) < 0)
			klog("SPAWN: TIOCSWINSZ failed: %s\n", strerror(errno));
		dup2(fd, 0);
		dup2(fd, 1);
		dup2(fd, 2);
		if (fd > 2)
			close(fd);

		setenv("PATH", "/bin:/sbin:/usr/bin:/usr/sbin", 1);
		setenv("HOME", "/root", 1);
		setenv("TERM", "vt100", 1);
		setenv("USER", "root", 1);
		setenv("SHELL", SHELL_PATH, 1);

		/* argv[0] starting with '-' asks ash for a login shell,
		 * which sources /etc/profile. */
		execl(SHELL_PATH, "-sh", (char *)NULL);
		klog("SPAWN: exec %s failed: %s\n", SHELL_PATH, strerror(errno));
		_exit(127);
	}

	if (waitpid(p, &status, 0) < 0)
		return;

	if (WIFEXITED(status))
		klog("SPAWN: shell exited, code %d\n", WEXITSTATUS(status));
	else if (WIFSIGNALED(status))
		klog("SPAWN: shell killed by signal %d\n", WTERMSIG(status));
}

int main(void)
{
	mount_pseudo();
	ensure_tty_node();

	/* Keep the console quiet so the shell output stays readable. */
	write_str("/proc/sys/kernel/printk", "3 4 1 7");

	klog("SPAWN: shell init, cpus=%ld\n", sysconf(_SC_NPROCESSORS_ONLN));

	install_applets();
	start_feed();

	for (;;) {
		run_shell_once();
		sleep(1);
	}

	return 0;
}
