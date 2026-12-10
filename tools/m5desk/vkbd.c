/*
 * vkbd: a uinput virtual keyboard for driving the M5 desktop over SSH.
 * Usage: vkbd ACTION...
 *   t:TEXT    type TEXT (a-z 0-9 space, common US punctuation, \n as Enter)
 *   k:A+B+C   press keys A,B,C together (evdev names without KEY_, e.g.
 *             k:LEFTMETA+M, k:BACKSPACE, k:ENTER), then release them
 *   s:MS      sleep MS milliseconds
 * The device stays registered for the whole run; it is created first and
 * given 1 s for libinput to notice it.
 */
#include <sys/ioctl.h>
#include <dev/evdev/input.h>
#include <dev/evdev/uinput.h>
#include <ctype.h>
#include <err.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int fd;

static const struct { const char *name; int code; } names[] = {
	{"ESC", KEY_ESC}, {"ENTER", KEY_ENTER}, {"BACKSPACE", KEY_BACKSPACE},
	{"TAB", KEY_TAB}, {"SPACE", KEY_SPACE}, {"LEFTMETA", KEY_LEFTMETA},
	{"LEFTSHIFT", KEY_LEFTSHIFT}, {"LEFTCTRL", KEY_LEFTCTRL},
	{"LEFTALT", KEY_LEFTALT}, {"GRAVE", KEY_GRAVE}, {"UP", KEY_UP},
	{"DOWN", KEY_DOWN}, {"LEFT", KEY_LEFT}, {"RIGHT", KEY_RIGHT},
	{"Q", KEY_Q}, {"M", KEY_M}, {"C", KEY_C}, {"D", KEY_D}, {"L", KEY_L},
	{"RETURN", KEY_ENTER}, {"F1", KEY_F1},
};

static void
emit(int type, int code, int val)
{
	struct input_event ev = { .type = type, .code = code, .value = val };

	if (write(fd, &ev, sizeof(ev)) != sizeof(ev))
		err(1, "write");
}

static void
key(int code, int down)
{
	emit(EV_KEY, code, down);
	emit(EV_SYN, SYN_REPORT, 0);
}

static int
charcode(int c, int *shift)
{
	static const char *row[] = { "qwertyuiop", "asdfghjkl", "zxcvbnm" };
	static const int base[] = { KEY_Q, KEY_A, KEY_Z };
	static const char *punct = "`-=[];',./\\";
	static const char *spunct = "~_+{}:\"<>?|";
	static const int pcode[] = { KEY_GRAVE, KEY_MINUS, KEY_EQUAL,
	    KEY_LEFTBRACE, KEY_RIGHTBRACE, KEY_SEMICOLON, KEY_APOSTROPHE,
	    KEY_COMMA, KEY_DOT, KEY_SLASH, KEY_BACKSLASH };
	static const char *sdig = ")!@#$%^&*(";
	const char *p;
	int i;

	*shift = 0;
	if (isupper(c)) {
		*shift = 1;
		c = tolower(c);
	}
	for (i = 0; i < 3; i++)
		if ((p = strchr(row[i], c)) != NULL)
			return (base[i] + (p - row[i]));
	if (c >= '1' && c <= '9')
		return (KEY_1 + c - '1');
	if (c == '0')
		return (KEY_0);
	if (c == ' ')
		return (KEY_SPACE);
	if (c == '\n')
		return (KEY_ENTER);
	if ((p = strchr(punct, c)) != NULL)
		return (pcode[p - punct]);
	if ((p = strchr(spunct, c)) != NULL) {
		*shift = 1;
		return (pcode[p - spunct]);
	}
	if ((p = strchr(sdig, c)) != NULL) {
		*shift = 1;
		return (p == sdig ? KEY_0 : KEY_1 + (p - sdig) - 1);
	}
	errx(1, "cannot type %#x", c);
}

static int
namecode(const char *n)
{
	size_t i;

	for (i = 0; i < sizeof(names) / sizeof(names[0]); i++)
		if (strcmp(names[i].name, n) == 0)
			return (names[i].code);
	if (strlen(n) == 1)
		return (charcode(tolower((unsigned char)n[0]), &(int){0}));
	errx(1, "unknown key %s", n);
}

int
main(int argc, char **argv)
{
	struct uinput_setup us = { .id = { BUS_VIRTUAL, 0x1234, 0x5678, 1 } };
	int codes[8], n, i, k, shift;
	char *s, *tok, buf[256];

	if ((fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK)) < 0)
		err(1, "/dev/uinput");
	ioctl(fd, UI_SET_EVBIT, EV_KEY);
	ioctl(fd, UI_SET_EVBIT, EV_SYN);
	for (i = 1; i < 249; i++)
		ioctl(fd, UI_SET_KEYBIT, i);
	strcpy(us.name, "vkbd virtual keyboard");
	if (ioctl(fd, UI_DEV_SETUP, &us) < 0 || ioctl(fd, UI_DEV_CREATE) < 0)
		err(1, "uinput setup");
	usleep(1000000);
	for (i = 1; i < argc; i++) {
		s = argv[i];
		if (strncmp(s, "s:", 2) == 0) {
			usleep(atoi(s + 2) * 1000);
		} else if (strncmp(s, "t:", 2) == 0) {
			for (s += 2; *s; s++) {
				int c = *s;
				if (c == '\\' && s[1] == 'n') {
					c = '\n';
					s++;
				}
				k = charcode(c, &shift);
				if (shift)
					key(KEY_LEFTSHIFT, 1);
				key(k, 1);
				usleep(20000);
				key(k, 0);
				if (shift)
					key(KEY_LEFTSHIFT, 0);
				usleep(30000);
			}
		} else if (strncmp(s, "k:", 2) == 0) {
			strlcpy(buf, s + 2, sizeof(buf));
			n = 0;
			for (s = buf; (tok = strsep(&s, "+")) != NULL && n < 8;)
				codes[n++] = namecode(tok);
			for (k = 0; k < n; k++) {
				key(codes[k], 1);
				usleep(20000);
			}
			for (k = n - 1; k >= 0; k--)
				key(codes[k], 0);
			usleep(30000);
		} else
			errx(1, "bad action %s", s);
	}
	usleep(300000);
	ioctl(fd, UI_DEV_DESTROY);
	return (0);
}
