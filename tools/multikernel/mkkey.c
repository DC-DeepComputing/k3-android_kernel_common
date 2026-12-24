// SPDX-License-Identifier: GPL-2.0
/*
 * mkkey - hand a physical keyboard to the multikernel console, and take it
 *         back.
 *
 * The spawn console has been driven from a UART since it existed: a terminal
 * on the debug port talks to mkbridge, mkbridge writes the bytes into
 * /dev/mktty, and the instance sees them on its console tty.  That works, but
 * it ties the console to a second machine.  This tool does the same job with
 * the keyboard already plugged into the board.
 *
 * It listens on the keyboard without owning it: EVIOCGRAB is only taken when
 * the console should get the keys, so Android keeps typing normally the rest
 * of the time.  While grabbed, every key is translated to the bytes a serial
 * terminal would have sent and written to mkbridge, which owns the single
 * /dev/mktty connection and forwards them.  Writing to /dev/mktty directly
 * would not do: only one connection on that device receives the console
 * output, and it is the newest one, so a connection of our own would take the
 * panel's text away.
 *
 *   mkkey                 run: wait for the hotkey, then hand the keys over
 *   mkkey list            show the keyboards that would be used
 *   mkkey ctl toggle      talk to a running instance (grab, release, status)
 *   mkkey rx [--secs N]   print what the console writes, for testing
 *
 * In and out:
 *
 *   Ctrl+Alt+M   toggle, from either side.  This is the one that works
 *                without an app: it is watched for while the keyboard is
 *                still Android's, so a launcher icon only has to call
 *                `mkkey ctl toggle` for the same result.
 *   Esc Esc      release, when the console has the keys.  Esc alone cannot be
 *                used: every arrow key starts with one.
 *   Ctrl+]       release, the telnet habit.
 *
 * A unix socket next to the binary takes the same commands, so a program
 * without root can drive it: /data/local/tmp/mk/mkkey.sock, mode 0666.
 *
 * A USB keyboard may expose more than one evdev node (mouse, media keys,
 * full keyboard).  Only the complete alphanumeric interfaces are taken, and
 * all of them are polled together, so a second event node carrying the real
 * key input is never missed by picking the wrong first match.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define DEF_TTY		"/dev/mktty"
#define DEF_INST	"1"
#define DEF_OUT		"/data/local/tmp/mk/mkbridge.sock"
#define DEF_SOCK	"/data/local/tmp/mk/mkkey.sock"
#define ESC_MS		600
#define BUF_SZ		256
#define MAX_KBDS	8

static const char *opt_tty = DEF_TTY;
static const char *opt_inst = DEF_INST;
static const char *opt_out = DEF_OUT;
static const char *opt_sock = DEF_SOCK;
static const char *opt_dev;
static int opt_verbose;
static int opt_esc_ms = ESC_MS;
static int opt_bs = 0x7f;
static int opt_grab_on_start;

static int kbds[MAX_KBDS];
static int nkbd;
static unsigned int kbd_stuck_mods[MAX_KBDS];
static char kbd_path[MAX_KBDS][64];
static int mktty = -1;
static int srv = -1;
static int grabbed;
static int ctrl, alt, shift;
static int pending_grab;
static long esc_at;
static int esc_armed, esc_dirty;
static volatile sig_atomic_t want_toggle, want_quit;

static const int mod_codes[] = {
	KEY_LEFTCTRL, KEY_RIGHTCTRL, KEY_LEFTALT, KEY_RIGHTALT,
	KEY_LEFTSHIFT, KEY_RIGHTSHIFT,
};
/* modifiers Android currently has down (it only sees events while passive) */
static unsigned int mod_bits;

static long now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static void say(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

static void die(const char *what)
{
	say("mkkey: %s: %s", what, strerror(errno));
	exit(1);
}

/* ------------------------------------------------------------- keyboard */

#define KEY_WORDS ((KEY_MAX + 1 + 8 * sizeof(long) - 1) / (8 * sizeof(long)))

static int has_key(const unsigned long *keys, int k)
{
	return (keys[k / (8 * sizeof(long))] >>
		(k % (8 * sizeof(long)))) & 1;
}

/* evdev letter keycodes are in physical row order, not alphabetical. */
static const int letter_keys[] = {
	KEY_Q, KEY_W, KEY_E, KEY_R, KEY_T, KEY_Y, KEY_U, KEY_I, KEY_O, KEY_P,
	KEY_A, KEY_S, KEY_D, KEY_F, KEY_G, KEY_H, KEY_J, KEY_K, KEY_L,
	KEY_Z, KEY_X, KEY_C, KEY_V, KEY_B, KEY_N, KEY_M,
};

static int is_keyboard(int fd)
{
	unsigned long keys[KEY_WORDS];
	size_t i;
	int k;

	memset(keys, 0, sizeof(keys));
	if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keys)), keys) < 0)
		return 0;
	/*
	 * Require a complete alphanumeric key set.  A mouse, consumer-control
	 * or partial-interface node can advertise a handful of keys including
	 * A, Z, Enter and Space without ever producing normal typing; checking
	 * all letters and digits keeps those out.
	 */
	for (i = 0; i < sizeof(letter_keys) / sizeof(letter_keys[0]); i++)
		if (!has_key(keys, letter_keys[i]))
			return 0;
	for (k = KEY_1; k <= KEY_0; k++)
		if (!has_key(keys, k))
			return 0;
	return has_key(keys, KEY_ENTER) && has_key(keys, KEY_SPACE) &&
	       has_key(keys, KEY_ESC) && has_key(keys, KEY_BACKSPACE) &&
	       has_key(keys, KEY_TAB);
}

static int key_count(int fd)
{
	unsigned long keys[KEY_WORDS];
	int i, n = 0;

	memset(keys, 0, sizeof(keys));
	if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keys)), keys) < 0)
		return 0;
	for (i = 0; i < KEY_WORDS; i++) {
		unsigned long w = keys[i];

		while (w) {
			n += w & 1;
			w >>= 1;
		}
	}
	return n;
}

static void kbd_name(int fd, char *out, size_t len)
{
	memset(out, 0, len);
	if (ioctl(fd, EVIOCGNAME(len - 1), out) < 0)
		snprintf(out, len, "?");
}

static void kbd_remove(int i)
{
	int j;

	if (kbds[i] >= 0)
		close(kbds[i]);
	for (j = i + 1; j < nkbd; j++) {
		kbds[j - 1] = kbds[j];
		memcpy(kbd_path[j - 1], kbd_path[j], sizeof(kbd_path[0]));
		kbd_stuck_mods[j - 1] = kbd_stuck_mods[j];
	}
	nkbd--;
	if (!nkbd)
		grabbed = 0;
}

static int kbd_add(const char *path, int announce)
{
	struct stat st, fst;
	char name[128];
	int fd;

	fd = open(path, O_RDWR | O_NONBLOCK);
	if (fd < 0)
		return 0;
	/* The node can be replaced between the scan and the open. */
	if (fstat(fd, &fst) < 0 || stat(path, &st) < 0 ||
	    st.st_dev != fst.st_dev || st.st_ino != fst.st_ino ||
	    !is_keyboard(fd)) {
		close(fd);
		return 0;
	}
	kbd_name(fd, name, sizeof(name));
	kbds[nkbd] = fd;
	snprintf(kbd_path[nkbd], sizeof(kbd_path[0]), "%s", path);
	kbd_stuck_mods[nkbd] = grabbed ? mod_bits : 0;
	nkbd++;
	if (grabbed)
		ioctl(fd, EVIOCGRAB, (void *)1L);
	if (announce)
		say("mkkey: %s is \"%s\" (%d keys)", path, name,
		    key_count(fd));
	return 1;
}

/*
 * Reconcile the open keyboards with /dev/input.  A node whose device was
 * unregistered is dropped, and a keyboard that enumerates later (at boot,
 * or after being unplugged and plugged back into another port) is picked
 * up on the next scan.  Re-enumeration usually gives it a new event number,
 * so a device is matched by the identity of its node, not by its path.
 */
static void scan_keyboards(void)
{
	char path[64];
	struct stat st, fst;
	int i, j;

	for (i = 0; i < nkbd; ) {
		int same = stat(kbd_path[i], &st) == 0 &&
			   fstat(kbds[i], &fst) == 0 &&
			   st.st_dev == fst.st_dev &&
			   st.st_ino == fst.st_ino;

		if (same) {
			i++;
			continue;
		}
		say("mkkey: %s went away", kbd_path[i]);
		kbd_remove(i);
	}

	if (opt_dev) {
		for (j = 0; j < nkbd; j++)
			if (!strcmp(kbd_path[j], opt_dev))
				return;
		kbd_add(opt_dev, 1);
		return;
	}

	for (i = 0; i < 32 && nkbd < MAX_KBDS; i++) {
		snprintf(path, sizeof(path), "/dev/input/event%d", i);
		for (j = 0; j < nkbd; j++)
			if (!strcmp(kbd_path[j], path))
				break;
		if (j < nkbd)
			continue;
		kbd_add(path, 1);
	}
}

/*
 * Synthesize a key event on the keyboard device itself, the same way
 * sendevent does.  Used only after the grab is gone, to clear a modifier
 * that Android still believes is held.
 */
static void inject_key(int fd, int code, int value)
{
	struct input_event ev[2];

	memset(ev, 0, sizeof(ev));
	ev[0].type = EV_KEY;
	ev[0].code = code;
	ev[0].value = value;
	ev[1].type = EV_SYN;
	ev[1].code = SYN_REPORT;
	ev[1].value = 0;
	(void)!write(fd, ev, sizeof(ev));
}

static int set_grab(int on)
{
	int i, j;

	if (grabbed == on)
		return 0;
	for (i = 0; i < nkbd; i++) {
		if (ioctl(kbds[i], EVIOCGRAB, (void *)(long)on) < 0) {
			say("mkkey: EVIOCGRAB %d on fd %d: %s", on,
			    kbds[i], strerror(errno));
			return -1;
		}
	}
	grabbed = on;
	if (on) {
		/* Android still has these down; it will not see their release
		 * while we own the device */
		for (i = 0; i < nkbd; i++)
			kbd_stuck_mods[i] = mod_bits;
		say("mkkey: keyboard grabbed");
		return 0;
	}
	/* Nothing is held while the keys are not ours. */
	ctrl = alt = shift = 0;
	esc_armed = 0;
	pending_grab = 0;
	mod_bits = 0;
	/*
	 * A modifier that was down when the grab started stayed down in
	 * Android's input reader: its key-up came here instead.  The kernel
	 * has already seen the physical release, so injecting just the up is
	 * filtered out as a no-op; tap it down and up so Android's state is
	 * cleared, otherwise every later key reaches it with Ctrl/Alt held and
	 * typing on Android does nothing.
	 */
	for (i = 0; i < nkbd; i++) {
		for (j = 0; j < (int)(sizeof(mod_codes) / sizeof(mod_codes[0]));
		     j++) {
			if (kbd_stuck_mods[i] & (1u << j)) {
				inject_key(kbds[i], mod_codes[j], 1);
				inject_key(kbds[i], mod_codes[j], 0);
			}
		}
		kbd_stuck_mods[i] = 0;
	}
	say("mkkey: keyboard released");
	return 0;
}

/* ---------------------------------------------------------------- mktty */

/*
 * Keys go to mkbridge, not to /dev/mktty: only one connection on the device
 * receives the console output and the newest one wins, so a second connection
 * here would take the panel's text away the moment it was opened.  mkbridge
 * owns the one connection and forwards what arrives on its socket.
 */
static int out_fd = -1;
static int out_warned;

static int out_connect(void)
{
	struct sockaddr_un sa;
	int fd;

	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -1;
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", opt_out);
	if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		if (!out_warned++)
			say("mkkey: %s: %s (is mkbridge running?)", opt_out,
			    strerror(errno));
		close(fd);
		return -1;
	}
	out_warned = 0;
	out_fd = fd;
	return 0;
}

static void mk_send(const char *s, size_t n)
{
	size_t off = 0;

	if (!n)
		return;
	if (out_fd < 0 && out_connect() < 0)
		return;
	while (off < n) {
		ssize_t w = write(out_fd, s + off, n - off);

		if (w < 0) {
			if (errno == EINTR)
				continue;
			/* The bridge restarted, or went away: drop it and let the
			 * next key reconnect. */
			close(out_fd);
			out_fd = -1;
			return;
		}
		off += (size_t)w;
	}
}

/* ----------------------------------------------------------- translation */

/*
 * The key codes are in keyboard order, not alphabetical: Q is 16, A is 30, Z
 * is 44.  A range check would be wrong, so spell the letters out.
 */
static const char letters[KEY_MAX + 1] = {
	[KEY_Q] = 'q', [KEY_W] = 'w', [KEY_E] = 'e', [KEY_R] = 'r',
	[KEY_T] = 't', [KEY_Y] = 'y', [KEY_U] = 'u', [KEY_I] = 'i',
	[KEY_O] = 'o', [KEY_P] = 'p', [KEY_A] = 'a', [KEY_S] = 's',
	[KEY_D] = 'd', [KEY_F] = 'f', [KEY_G] = 'g', [KEY_H] = 'h',
	[KEY_J] = 'j', [KEY_K] = 'k', [KEY_L] = 'l', [KEY_Z] = 'z',
	[KEY_X] = 'x', [KEY_C] = 'c', [KEY_V] = 'v', [KEY_B] = 'b',
	[KEY_N] = 'n', [KEY_M] = 'm',
};

/*
 * Returns the bytes a terminal would have sent for this key, or NULL for keys
 * that carry no characters (modifiers, media keys).
 */
static const char *key_bytes(int code, size_t *n)
{
	static char b[8];

	/* the buffer is reused for every key: a key that falls through must not
	 * hand back the previous one's character */
	b[0] = '\0';

	switch (code) {
	case KEY_ENTER:
	case KEY_KPENTER:
		b[0] = '\r';
		*n = 1;
		return b;
	case KEY_TAB:
		b[0] = '\t';
		*n = 1;
		return b;
	case KEY_ESC:
		b[0] = 0x1b;
		*n = 1;
		return b;
	case KEY_BACKSPACE:
		b[0] = (char)opt_bs;
		*n = 1;
		return b;
	case KEY_SPACE:
		b[0] = ctrl ? 0x00 : ' ';
		*n = 1;
		return b;
	case KEY_UP:
		memcpy(b, "\x1b[A", 4);
		*n = 3;
		return b;
	case KEY_DOWN:
		memcpy(b, "\x1b[B", 4);
		*n = 3;
		return b;
	case KEY_RIGHT:
		memcpy(b, "\x1b[C", 4);
		*n = 3;
		return b;
	case KEY_LEFT:
		memcpy(b, "\x1b[D", 4);
		*n = 3;
		return b;
	case KEY_HOME:
		memcpy(b, "\x1b[H", 4);
		*n = 3;
		return b;
	case KEY_END:
		memcpy(b, "\x1b[F", 4);
		*n = 3;
		return b;
	case KEY_INSERT:
		memcpy(b, "\x1b[2~", 5);
		*n = 4;
		return b;
	case KEY_DELETE:
		memcpy(b, "\x1b[3~", 5);
		*n = 4;
		return b;
	case KEY_PAGEUP:
		memcpy(b, "\x1b[5~", 5);
		*n = 4;
		return b;
	case KEY_PAGEDOWN:
		memcpy(b, "\x1b[6~", 5);
		*n = 4;
		return b;
	case KEY_MINUS:
		b[0] = shift ? '_' : '-';
		break;
	case KEY_EQUAL:
		b[0] = shift ? '+' : '=';
		break;
	case KEY_LEFTBRACE:
		b[0] = shift ? '{' : (ctrl ? 0x1b : '[');
		break;
	case KEY_RIGHTBRACE:
		b[0] = shift ? '}' : (ctrl ? 0x1d : ']');
		break;
	case KEY_BACKSLASH:
		b[0] = shift ? '|' : (ctrl ? 0x1c : '\\');
		break;
	case KEY_SEMICOLON:
		b[0] = shift ? ':' : ';';
		break;
	case KEY_APOSTROPHE:
		b[0] = shift ? '"' : '\'';
		break;
	case KEY_GRAVE:
		b[0] = shift ? '~' : '`';
		break;
	case KEY_COMMA:
		b[0] = shift ? '<' : ',';
		break;
	case KEY_DOT:
		b[0] = shift ? '>' : '.';
		break;
	case KEY_SLASH:
		b[0] = shift ? '?' : '/';
		break;
	default:
		break;
	}
	if (b[0]) {
		*n = 1;
		return b;
	}

	if (code <= KEY_MAX && letters[code]) {
		char c = letters[code];

		if (ctrl) {
			b[0] = (char)(c - 'a' + 1);
			*n = 1;
			return b;
		}
		b[0] = shift ? (char)(c - 32) : c;
		*n = 1;
		return b;
	}

	if ((code >= KEY_1 && code <= KEY_9) || code == KEY_0) {
		static const char sym[] = "!@#$%^&*()";
		int d = code == KEY_0 ? 9 : code - KEY_1;

		b[0] = shift ? sym[d] : (char)('0' + d);
		*n = 1;
		return b;
	}

	return NULL;
}

static int hotkey_down(void)
{
	return ctrl && alt;
}

static void handle_key(int code, int value)
{
	const char *s;
	size_t n = 0;

	/* value 2 is autorepeat: send it again, as a serial line would. */
	if (value != 1 && value != 2)
		return;

	if (code == KEY_ESC) {
		if (esc_armed && !esc_dirty && now_ms() - esc_at <= opt_esc_ms) {
			set_grab(0);
			esc_armed = 0;
			return;
		}
		esc_armed = 1;
		esc_at = now_ms();
		esc_dirty = 0;
	} else {
		esc_dirty = 1;
	}

	if (hotkey_down() && (code == KEY_M || code == KEY_ENTER)) {
		set_grab(0);
		return;
	}
	if (ctrl && code == KEY_RIGHTBRACE) {
		set_grab(0);
		return;
	}

	s = key_bytes(code, &n);
	if (s)
		mk_send(s, n);
}

/*
 * A grab requested by the Ctrl+Alt+M hotkey is taken only once every key has
 * come back up: grabbing on the M press would swallow the releases of Ctrl
 * and Alt, and Android's input reader would keep those modifiers held after
 * the keyboard is handed back.
 */
static void maybe_pending_grab(const struct input_event *ev)
{
	if (pending_grab && !grabbed && ev->value == 0 &&
	    !ctrl && !alt && !shift) {
		pending_grab = 0;
		set_grab(1);
		esc_armed = 0;
		esc_dirty = 1;
	}
}

static void handle_event(const struct input_event *ev)
{
	int down;

	if (ev->type == EV_SYN)
		return;
	if (ev->type != EV_KEY)
		return;

	down = ev->value != 0;
	if (!grabbed) {
		size_t i;

		for (i = 0; i < sizeof(mod_codes) / sizeof(mod_codes[0]); i++) {
			if (ev->code != mod_codes[i])
				continue;
			if (down)
				mod_bits |= 1u << i;
			else
				mod_bits &= ~(1u << i);
		}
	}
	switch (ev->code) {
	case KEY_LEFTCTRL:
	case KEY_RIGHTCTRL:
		ctrl = down;
		maybe_pending_grab(ev);
		return;
	case KEY_LEFTALT:
	case KEY_RIGHTALT:
		alt = down;
		maybe_pending_grab(ev);
		return;
	case KEY_LEFTSHIFT:
	case KEY_RIGHTSHIFT:
		shift = down;
		maybe_pending_grab(ev);
		return;
	}

	if (!grabbed) {
		/*
		 * Still Android's keyboard: only the way into the console is
		 * looked for, everything else is left alone.
		 */
		if (down && hotkey_down() && ev->code == KEY_M) {
			pending_grab = 1;
			esc_dirty = 1;
		}
		maybe_pending_grab(ev);
		return;
	}
	handle_key(ev->code, ev->value);
}

/* ---------------------------------------------------------------- socket */

static void on_signal(int sig)
{
	if (sig == SIGUSR1)
		want_toggle = 1;
	else
		want_quit = 1;
}

static int sock_open(void)
{
	struct sockaddr_un sa;
	const char *slash;
	char dir[128];
	mode_t old;
	int fd;

	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -1;
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", opt_sock);
	unlink(opt_sock);
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		/* The payload directory may not be there yet. */
		slash = strrchr(opt_sock, '/');
		if (slash && (size_t)(slash - opt_sock) < sizeof(dir)) {
			memcpy(dir, opt_sock, (size_t)(slash - opt_sock));
			dir[slash - opt_sock] = '\0';
			old = umask(0);
			mkdir(dir, 0777);
			umask(old);
			if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
				close(fd);
				return -1;
			}
		} else {
			close(fd);
			return -1;
		}
	}
	/* Any uid may ask; the answer is only "who has the keys". */
	chmod(opt_sock, 0666);
	if (listen(fd, 4) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static void sock_reply(int fd, const char *what)
{
	char buf[16];

	snprintf(buf, sizeof(buf), "%s\n", what);
	(void)!write(fd, buf, strlen(buf));
}

static void sock_handle(void)
{
	char cmd[64];
	struct pollfd p = { .fd = srv, .events = POLLIN };
	ssize_t n;
	int c;

	if (poll(&p, 1, 0) <= 0 || !(p.revents & POLLIN))
		return;
	c = accept(srv, NULL, NULL);
	if (c < 0)
		return;
	n = read(c, cmd, sizeof(cmd) - 1);
	if (n > 0) {
		cmd[n] = '\0';
		cmd[strcspn(cmd, "\r\n")] = '\0';
		if (!strcmp(cmd, "grab")) {
			set_grab(1);
		} else if (!strcmp(cmd, "release")) {
			set_grab(0);
		} else if (!strcmp(cmd, "toggle")) {
			set_grab(!grabbed);
		} else if (!strcmp(cmd, "status")) {
			/* no change */
		} else if (cmd[0] && opt_verbose) {
			say("mkkey: socket: unknown command \"%s\"", cmd);
		}
		sock_reply(c, grabbed ? "grabbed" : "passive");
	} else {
		sock_reply(c, grabbed ? "grabbed" : "passive");
	}
	close(c);
}

static int sock_cmd(const char *cmd)
{
	struct sockaddr_un sa;
	char buf[32];
	ssize_t n;
	int fd;

	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0)
		die("socket");
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", opt_sock);
	if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		say("mkkey: %s: %s (is `mkkey` running?)", opt_sock,
		    strerror(errno));
		close(fd);
		return 1;
	}
	snprintf(buf, sizeof(buf), "%s\n", cmd);
	if (write(fd, buf, strlen(buf)) < 0)
		die("write socket");
	n = read(fd, buf, sizeof(buf) - 1);
	if (n > 0)
		printf("%.*s", (int)n, buf);
	close(fd);
	return 0;
}

/* ---------------------------------------------------------------- modes */

static int cmd_list(void)
{
	char path[64], name[128];
	int fd, i, found = 0;

	for (i = 0; i < 32; i++) {
		snprintf(path, sizeof(path), "/dev/input/event%d", i);
		fd = open(path, O_RDONLY | O_NONBLOCK);
		if (fd < 0)
			continue;
		kbd_name(fd, name, sizeof(name));
		if (is_keyboard(fd)) {
			printf("%s\t%s\tkeyboard (%d keys)\n", path, name,
			       key_count(fd));
			found++;
		} else if (opt_verbose) {
			printf("%s\t%s\t-\n", path, name);
		}
		close(fd);
	}
	return found ? 0 : 1;
}

/*
 * Print what the instance writes to its console.  Only one connection on the
 * device receives console output and it is the newest one bound, so running
 * this takes the stream away from mkbridge (and the panel) until it exits.
 * Debug only, for the same reason mkbridge owns the connection in the first
 * place.
 */
static int tty_bind(void)
{
	char id[32];
	size_t len = (size_t)snprintf(id, sizeof(id), "%s\n", opt_inst);

	if (mktty < 0) {
		mktty = open(opt_tty, O_RDWR | O_CLOEXEC);
		if (mktty < 0) {
			say("mkkey: %s: %s", opt_tty, strerror(errno));
			return -1;
		}
	}
	if (write(mktty, id, len) != (ssize_t)len) {
		say("mkkey: bind instance %s: %s (no such instance?)",
		    opt_inst, strerror(errno));
		close(mktty);
		mktty = -1;
		return -1;
	}
	return 0;
}

static int cmd_rx(int secs)
{
	char buf[BUF_SZ];
	long end = now_ms() + secs * 1000L;

	if (tty_bind() < 0)
		return 1;
	while (now_ms() < end) {
		struct pollfd p = { .fd = mktty, .events = POLLIN };
		ssize_t n;

		if (poll(&p, 1, 200) <= 0)
			continue;
		n = read(mktty, buf, sizeof(buf));
		if (n <= 0)
			break;
		if (write(1, buf, (size_t)n) < 0)
			break;
	}
	return 0;
}

static int cmd_run(void)
{
	struct sigaction sa;
	int srv_idx, i;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sigaction(SIGUSR1, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	/* A dying control client must not take the keyboard down with it. */
	signal(SIGPIPE, SIG_IGN);

	srv = sock_open();
	if (srv < 0)
		say("mkkey: socket %s: %s (control disabled)", opt_sock,
		    strerror(errno));

	/*
	 * Hot-plug: the keyboard may not be attached yet when the service
	 * starts, or it may be unplugged and come back as another event
	 * node.  Never exit because none was found; rescan on every timeout
	 * and whenever an open node errors out or disappears.
	 */
	scan_keyboards();
	if (!nkbd)
		say("mkkey: no keyboard yet, waiting");
	if (opt_grab_on_start && nkbd)
		set_grab(1);

	for (;;) {
		struct pollfd pfd[MAX_KBDS + 2];
		struct input_event ev[16];
		int nfd = 0, rc, rescan = 0;
		ssize_t n;
		size_t j;

		for (i = 0; i < nkbd; i++) {
			pfd[nfd].fd = kbds[i];
			pfd[nfd].events = POLLIN;
			nfd++;
		}
		srv_idx = -1;
		if (srv >= 0) {
			srv_idx = nfd;
			pfd[nfd].fd = srv;
			pfd[nfd].events = POLLIN;
			nfd++;
		}
		rc = poll(pfd, (nfds_t)nfd, 500);
		if (rc < 0) {
			if (errno == EINTR)
				continue;
			die("poll");
		}
		if (want_quit)
			break;
		if (want_toggle) {
			want_toggle = 0;
			set_grab(!grabbed);
		}
		if (srv_idx >= 0 && (pfd[srv_idx].revents & POLLIN))
			sock_handle();

		if (rc == 0) {
			scan_keyboards();
			continue;
		}

		/* Walk backwards: removing a node shifts the ones after it. */
		for (i = nkbd - 1; i >= 0; i--) {
			if (pfd[i].revents & (POLLERR | POLLHUP | POLLNVAL)) {
				say("mkkey: %s disconnected", kbd_path[i]);
				kbd_remove(i);
				rescan = 1;
				continue;
			}
			if (!(pfd[i].revents & POLLIN))
				continue;

			n = read(kbds[i], ev, sizeof(ev));
			if (n < 0) {
				if (errno == EINTR || errno == EAGAIN)
					continue;
				say("mkkey: read %s: %s", kbd_path[i],
				    strerror(errno));
				kbd_remove(i);
				rescan = 1;
				continue;
			}
			if (n == 0) {
				kbd_remove(i);
				rescan = 1;
				continue;
			}
			for (j = 0; j < (size_t)n / sizeof(ev[0]); j++)
				handle_event(&ev[j]);
		}
		if (rescan)
			scan_keyboards();
	}

	set_grab(0);
	for (i = 0; i < nkbd; i++)
		close(kbds[i]);
	if (srv >= 0) {
		close(srv);
		unlink(opt_sock);
	}
	return 0;
}

static void usage(void)
{
	fprintf(stderr,
		"usage: mkkey [run] [--dev PATH] [--out SOCK] [--sock SOCK]\n"
		"             [--esc-ms N] [--bs 0x7f] [-v]\n"
		"       mkkey list\n"
		"       mkkey ctl grab|release|toggle|status\n"
		"       mkkey rx [--tty /dev/mktty] [--inst 1] [--secs N]\n"
		"\n"
		"Ctrl+Alt+M toggles the keyboard between Android and the console,\n"
		"Esc Esc and Ctrl+] give it back when the console has it.\n"
		"Keys go to mkbridge (--out), never straight to /dev/mktty: a second\n"
		"connection there would take the panel's console output away.\n");
}

int main(int argc, char **argv)
{
	const char *mode = "run";
	const char *ctl = NULL;
	int rx_secs = 5;
	int i = 1;

	if (i < argc && argv[i][0] != '-') {
		mode = argv[i];
		if (!strcmp(mode, "ctl") && i + 1 < argc)
			ctl = argv[++i];
		i++;
	}
	if (!strcmp(mode, "help") || !strcmp(mode, "--help")) {
		usage();
		return 0;
	}

	for (; i < argc; i++) {
		if (!strcmp(argv[i], "--dev") && i + 1 < argc) {
			opt_dev = argv[++i];
		} else if (!strcmp(argv[i], "--tty") && i + 1 < argc) {
			opt_tty = argv[++i];
		} else if (!strcmp(argv[i], "--inst") && i + 1 < argc) {
			opt_inst = argv[++i];
		} else if (!strcmp(argv[i], "--out") && i + 1 < argc) {
			opt_out = argv[++i];
		} else if (!strcmp(argv[i], "--sock") && i + 1 < argc) {
			opt_sock = argv[++i];
		} else if (!strcmp(argv[i], "--esc-ms") && i + 1 < argc) {
			opt_esc_ms = atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--bs") && i + 1 < argc) {
			opt_bs = (int)strtol(argv[++i], NULL, 0);
		} else if (!strcmp(argv[i], "--secs") && i + 1 < argc) {
			rx_secs = atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--grab")) {
			opt_grab_on_start = 1;
		} else if (!strcmp(argv[i], "-v")) {
			opt_verbose = 1;
		} else {
			usage();
			return 2;
		}
	}

	if (!strcmp(mode, "list"))
		return cmd_list();
	if (!strcmp(mode, "ctl")) {
		if (!ctl) {
			usage();
			return 2;
		}
		return sock_cmd(ctl);
	}
	if (!strcmp(mode, "rx"))
		return cmd_rx(rx_secs);
	if (!strcmp(mode, "run"))
		return cmd_run();
	usage();
	return 2;
}
