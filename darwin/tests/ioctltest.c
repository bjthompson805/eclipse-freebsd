/*
 * Darwin ioctl(2) under darwin.ko (darwin_ioctl.c): a pty from
 * posix_openpt/grantpt/unlockpt/ptsname, termios get/set through the 72-byte
 * Darwin struct (all three tcsetattr modes, speeds, c_cc), window size,
 * FIONREAD on a pty and a pipe, FIODTYPE, FIOCLEX, TIOCSIG's argument, and
 * refusals (unknown command, pty calls on a pipe).  Build: semtest.sh
 * ioctltest.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>
#include <sys/conf.h>
#include <sys/ioctl.h>

static int fails, checks;

#define CHECK(cond, ...) do {						\
	checks++;							\
	if (cond)							\
		printf("ok   ");					\
	else {								\
		printf("FAIL ");					\
		fails++;						\
	}								\
	printf(__VA_ARGS__);						\
	printf("\n");							\
	fflush(stdout);							\
} while (0)

int
main(void)
{
	struct termios t, t2;
	struct winsize ws, ws2;
	char buf[64];
	const char *name;
	int m, s, p[2], n, r, e;

	/* pty: open, grant, unlock, name, open the slave */
	m = posix_openpt(O_RDWR | O_NOCTTY);
	CHECK(m >= 0, "posix_openpt = %d (errno %d)", m, m < 0 ? errno : 0);
	if (m < 0)
		return (1);
	CHECK(grantpt(m) == 0, "grantpt (errno %d)", errno);
	CHECK(unlockpt(m) == 0, "unlockpt (errno %d)", errno);
	name = ptsname(m);
	CHECK(name != NULL && strncmp(name, "/dev/", 5) == 0, "ptsname = %s",
	    name ? name : "(null)");
	s = name ? open(name, O_RDWR | O_NOCTTY) : -1;
	CHECK(s >= 0, "open slave (errno %d)", s < 0 ? errno : 0);
	if (s < 0)
		return (1);
	CHECK(isatty(s) == 1, "isatty(slave)");

	/* termios */
	memset(&t, 0xa5, sizeof(t));
	r = tcgetattr(s, &t);
	CHECK(r == 0, "tcgetattr (errno %d)", r ? errno : 0);
	CHECK((t.c_cflag & CREAD) && (t.c_lflag & ICANON),
	    "default flags: cflag %#lx lflag %#lx", t.c_cflag, t.c_lflag);
	CHECK(t.c_cc[VINTR] == 3 && t.c_cc[VEOF] == 4,
	    "c_cc VINTR %d VEOF %d", t.c_cc[VINTR], t.c_cc[VEOF]);
	CHECK(cfgetospeed(&t) == 9600 || cfgetospeed(&t) == 38400,
	    "default speed %lu", cfgetospeed(&t));
	CHECK(t.c_cflag >> 32 == 0 && t.c_iflag >> 32 == 0 &&
	    t.c_oflag >> 32 == 0 && t.c_lflag >> 32 == 0,
	    "upper flag words zero");

	t.c_lflag &= ~(ECHO | ICANON);
	t.c_cc[VMIN] = 3;
	t.c_cc[VTIME] = 7;
	cfsetispeed(&t, B115200);
	cfsetospeed(&t, B115200);
	CHECK(tcsetattr(s, TCSANOW, &t) == 0, "tcsetattr TCSANOW (errno %d)",
	    errno);
	memset(&t2, 0, sizeof(t2));
	tcgetattr(s, &t2);
	CHECK(!(t2.c_lflag & (ECHO | ICANON)) && t2.c_cc[VMIN] == 3 &&
	    t2.c_cc[VTIME] == 7, "read back: lflag %#lx VMIN %d VTIME %d",
	    t2.c_lflag, t2.c_cc[VMIN], t2.c_cc[VTIME]);
	CHECK(cfgetispeed(&t2) == 115200 && cfgetospeed(&t2) == 115200,
	    "speeds %lu/%lu", cfgetispeed(&t2), cfgetospeed(&t2));
	t.c_lflag |= ECHO;
	CHECK(tcsetattr(s, TCSADRAIN, &t) == 0, "tcsetattr TCSADRAIN");
	tcgetattr(s, &t2);
	CHECK(t2.c_lflag & ECHO, "TCSADRAIN applied");
	t.c_lflag &= ~ECHO;
	CHECK(tcsetattr(s, TCSAFLUSH, &t) == 0, "tcsetattr TCSAFLUSH");
	tcgetattr(s, &t2);
	CHECK(!(t2.c_lflag & ECHO), "TCSAFLUSH applied");
	t.c_ispeed = 1UL << 40;
	r = tcsetattr(s, TCSANOW, &t);
	e = errno;
	CHECK(r == -1 && e == EINVAL, "speed > 32 bits refused (errno %d)", e);

	/* window size */
	ws.ws_row = 33; ws.ws_col = 111; ws.ws_xpixel = 5; ws.ws_ypixel = 6;
	CHECK(ioctl(m, TIOCSWINSZ, &ws) == 0, "TIOCSWINSZ on master");
	memset(&ws2, 0, sizeof(ws2));
	CHECK(ioctl(s, TIOCGWINSZ, &ws2) == 0 && ws2.ws_row == 33 &&
	    ws2.ws_col == 111 && ws2.ws_xpixel == 5 && ws2.ws_ypixel == 6,
	    "TIOCGWINSZ on slave: %dx%d", ws2.ws_col, ws2.ws_row);

	/* FIONREAD: slave output shows up on the master */
	CHECK(write(s, "hello", 5) == 5, "write slave");
	usleep(20000);
	n = -1;
	CHECK(ioctl(m, FIONREAD, &n) == 0 && n >= 5, "FIONREAD master = %d",
	    n);
	CHECK(read(m, buf, sizeof(buf)) >= 5, "read master");

	/* FIODTYPE */
	n = -1;
	r = ioctl(s, FIODTYPE, &n);
	CHECK(r == 0 && n == D_TTY, "FIODTYPE slave = %d (D_TTY %d)", n,
	    D_TTY);

	/* TIOCSIG: the signal is the argument value; 0 is EINVAL, not ENOTTY */
	r = ioctl(m, TIOCSIG, 0);
	e = errno;
	CHECK(r == -1 && e == EINVAL, "TIOCSIG 0 -> EINVAL (errno %d)", e);

	/* pipe */
	CHECK(pipe(p) == 0, "pipe");
	write(p[1], "abcdefg", 7);
	n = -1;
	CHECK(ioctl(p[0], FIONREAD, &n) == 0 && n == 7, "FIONREAD pipe = %d",
	    n);
	r = isatty(p[0]);
	e = errno;
	CHECK(r == 0 && e == ENOTTY, "isatty(pipe) = 0, ENOTTY (errno %d)", e);
	r = grantpt(p[0]);
	e = errno;
	CHECK(r == -1 && e == ENOTTY, "grantpt(pipe) refused (errno %d)", e);
	CHECK(ioctl(p[0], FIOCLEX) == 0 && (fcntl(p[0], F_GETFD) & FD_CLOEXEC),
	    "FIOCLEX");
	CHECK(ioctl(p[0], FIONCLEX) == 0 &&
	    !(fcntl(p[0], F_GETFD) & FD_CLOEXEC), "FIONCLEX");

	/* unknown command: refused, not passed through */
	r = ioctl(s, _IOR('t', 3, int), &n);	/* TIOCMODG, Darwin only */
	e = errno;
	CHECK(r == -1 && e == ENOTTY, "TIOCMODG refused (errno %d)", e);

	close(s);
	close(m);
	printf("%d/%d checks passed\n", checks - fails, checks);
	return (fails != 0);
}
