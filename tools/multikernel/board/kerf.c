// SPDX-License-Identifier: GPL-2.0
/*
 * kerf - minimal userspace for the multikernel kexec/reboot ABI.
 *
 *   kerf load <id> <image> [initrd] [cmdline...]
 *   kerf unload <id>
 *   kerf exec <id>
 *   kerf halt <id>
 *   kerf halt-force <id>
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

/*
 * Do not use glibc's reboot(): it takes a single "howto" argument and
 * always issues syscall(reboot, 0xfee1dead, 672274793, howto, NULL), so
 * the multikernel command word and its argument can never be expressed
 * through it.  Go straight to the syscall instead.
 */

#define LINUX_REBOOT_MAGIC1			0xfee1dead
#define LINUX_REBOOT_MAGIC2			672274793

#define KEXEC_FILE_UNLOAD	0x00000001
#define KEXEC_FILE_MULTIKERNEL	0x80000000
#define MK_ID_SHIFT		16
#define MK_ID_MASK		0x7fff0000
#define MK_ID(id)		(((id) << MK_ID_SHIFT) & MK_ID_MASK)

#ifndef LINUX_REBOOT_CMD_MULTIKERNEL
#define LINUX_REBOOT_CMD_MULTIKERNEL		0x4D4B4C49
#define LINUX_REBOOT_CMD_MULTIKERNEL_HALT	0x4D4B4C48
#define LINUX_REBOOT_CMD_MULTIKERNEL_HALT_FORCE	0x4D4B4C46
#endif

struct mk_boot_args {
	int mk_id;
};

static int mk_load(int id, const char *image, const char *initrd,
		   const char *cmdline, int unload)
{
	int kfd, ifd = -1;
	unsigned long flags = KEXEC_FILE_MULTIKERNEL | MK_ID(id);
	long ret;

	kfd = open(image, O_RDONLY | O_CLOEXEC);
	if (kfd < 0) {
		fprintf(stderr, "open %s: %s\n", image, strerror(errno));
		return 1;
	}
	if (initrd && *initrd) {
		ifd = open(initrd, O_RDONLY | O_CLOEXEC);
		if (ifd < 0) {
			fprintf(stderr, "open %s: %s\n", initrd, strerror(errno));
			return 1;
		}
	}
	if (unload)
		flags |= KEXEC_FILE_UNLOAD;

	ret = syscall(SYS_kexec_file_load, kfd, ifd,
		      cmdline ? strlen(cmdline) + 1 : 0, cmdline, flags);
	if (ret < 0) {
		fprintf(stderr, "kexec_file_load(id=%d, flags=0x%lx): %s\n",
			id, flags, strerror(errno));
		return 1;
	}
	printf("loaded id=%d image=%s initrd=%s\n", id, image,
	       initrd && *initrd ? initrd : "(none)");
	return 0;
}

static int mk_reboot(int cmd, int id)
{
	struct mk_boot_args args = { .mk_id = id };
	long ret;

	ret = syscall(SYS_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2,
		      cmd, &args);
	if (ret < 0) {
		fprintf(stderr, "reboot(cmd=0x%x, id=%d): %s\n", cmd, id,
			strerror(errno));
		return 1;
	}
	return 0;
}

static void usage(void)
{
	fprintf(stderr,
		"usage:\n"
		"  kerf load <id> <image> [initrd] [cmdline...]\n"
		"  kerf unload <id> <image>\n"
		"  kerf exec <id>\n"
		"  kerf halt <id>\n"
		"  kerf halt-force <id>\n");
}

int main(int argc, char **argv)
{
	if (argc < 3) {
		usage();
		return 1;
	}

	if (!strcmp(argv[1], "load") || !strcmp(argv[1], "unload")) {
		int id = atoi(argv[2]);
		const char *image = argc > 3 ? argv[3] : NULL;
		const char *initrd = NULL, *cmdline = NULL;

		if (!image) {
			usage();
			return 1;
		}
		if (argc > 4 && argv[4][0] != '\0' && strcmp(argv[4], "-"))
			initrd = argv[4];
		if (argc > 5)
			cmdline = argv[5];
		return mk_load(id, image, initrd, cmdline,
			       !strcmp(argv[1], "unload"));
	} else if (!strcmp(argv[1], "exec")) {
		return mk_reboot(LINUX_REBOOT_CMD_MULTIKERNEL, atoi(argv[2]));
	} else if (!strcmp(argv[1], "halt")) {
		return mk_reboot(LINUX_REBOOT_CMD_MULTIKERNEL_HALT, atoi(argv[2]));
	} else if (!strcmp(argv[1], "halt-force")) {
		return mk_reboot(LINUX_REBOOT_CMD_MULTIKERNEL_HALT_FORCE,
				 atoi(argv[2]));
	}
	usage();
	return 1;
}
