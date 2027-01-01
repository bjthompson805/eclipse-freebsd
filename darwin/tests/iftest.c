/*
 * iftest INTERFACE: what darwin.ko (darwin_ifioctl.c) answers about a network
 * interface: its type, link, quality and network's signature.  lo0's answers
 * and the refusals are checked; INTERFACE's are checked as an Ethernet whose
 * link is up.
 * Build: sh semtest.sh iftest; run as root in the Apple jail.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#define	XMEDIA		0xc02c6948UL
#define	MEDIA		0xc02c6938UL
#define	QUALITY		0xc020698aUL
#define	TYPE		0xc020699fUL
#define	FUNCTIONAL	0xc02069adUL
#define	SETSIG		0xc02869aeUL
#define	GETSIG		0xc02869afUL

struct req { char name[16]; int32_t v[4]; };
struct media {
	char name[16];
	int32_t current, mask, status, active, count;
	uint64_t list;
} __attribute__((packed));
struct sig {
	char name[16];
	uint8_t family, len;
	uint16_t flags;
	uint8_t data[20];
};

static int fails;

static void
check(const char *what, long got, long want)
{
	int ok = got == want;

	printf("%s %s: %ld%s\n", ok ? "ok  " : "FAIL", what, got,
	    ok ? "" : " (wrong)");
	fails += !ok;
}

static int
ask(int s, unsigned long com, const char *name, void *r, size_t len)
{
	memset(r, 0, len);
	strlcpy(r, name, 16);
	return (ioctl(s, com, r) == 0 ? 0 : errno);
}

static int
ask_sig(int s, unsigned long com, int family, int len, struct sig *n)
{
	int i;

	memset(n, 0, sizeof(*n));
	strlcpy(n->name, "lo0", sizeof(n->name));
	n->family = family;
	n->len = len;
	for (i = 0; i < 20; i++)
		n->data[i] = com == SETSIG ? i + 1 : 0;
	return (ioctl(s, com, n) == 0 ? 0 : errno);
}

int
main(int argc, char **argv)
{
	struct sig n;
	struct media m;
	struct req r;
	int32_t list[2] = { -7, -7 };
	int s;

	if (argc != 2) {
		fprintf(stderr, "usage: iftest INTERFACE\n");
		return (2);
	}
	s = socket(AF_INET, SOCK_DGRAM, 0);

	check("lo0 functional type", ask(s, FUNCTIONAL, "lo0", &r, sizeof(r)),
	    0);
	check("  is loopback", r.v[0], 1);
	check("lo0 quality", ask(s, QUALITY, "lo0", &r, sizeof(r)), 0);
	check("  is good", r.v[0], 100);
	check("lo0 type", ask(s, TYPE, "lo0", &r, sizeof(r)), 0);
	check("  IFT_LOOP", r.v[0], 24);
	check("  family", r.v[1], 1);
	check("lo0 media refused", ask(s, XMEDIA, "lo0", &m, sizeof(m)),
	    EOPNOTSUPP);
	check("no such interface", ask(s, TYPE, "none9", &r, sizeof(r)),
	    ENXIO);
	check("not a socket", ask(open("/dev/null", O_RDONLY), TYPE, "lo0",
	    &r, sizeof(r)), ENOTTY);

	/* on lo0, which configd gives no signature: made up, then cleared */
	check("no signature", ask_sig(s, GETSIG, 2, 0, &n), ENOENT);
	check("set signature", ask_sig(s, SETSIG, 2, 20, &n), 0);
	check("get signature", ask_sig(s, GETSIG, 2, 0, &n), 0);
	check("  its length", n.len, 20);
	check("  its end", n.data[19], 20);
	check("  not the other family's", ask_sig(s, GETSIG, 30, 0, &n),
	    ENOENT);
	check("signature too long", ask_sig(s, SETSIG, 2, 21, &n), EINVAL);
	check("no such family", ask_sig(s, SETSIG, 99, 20, &n), EINVAL);
	seteuid(501);
	check("set by a user", ask_sig(s, SETSIG, 2, 20, &n), EPERM);
	check("read by a user", ask_sig(s, GETSIG, 2, 0, &n), 0);
	seteuid(0);
	check("clear signature", ask_sig(s, SETSIG, 2, 0, &n), 0);
	check("  it is gone", ask_sig(s, GETSIG, 2, 0, &n), ENOENT);

	check("functional type", ask(s, FUNCTIONAL, argv[1], &r, sizeof(r)),
	    0);
	check("  is wired", r.v[0], 2);
	check("quality", ask(s, QUALITY, argv[1], &r, sizeof(r)), 0);
	check("  is unknown", r.v[0], -1);
	check("type", ask(s, TYPE, argv[1], &r, sizeof(r)), 0);
	check("  IFT_ETHER", r.v[0], 6);
	check("  family", r.v[1], 2);
	check("  subfamily", r.v[2], 0);
	check("media", ask(s, MEDIA, argv[1], &m, sizeof(m)), 0);
	check("xmedia", ask(s, XMEDIA, argv[1], &m, sizeof(m)), 0);
	check("  link up", m.status, 3);
	check("  count", m.count, 1);
	check("  active", m.active, 0x20);
	memset(&m, 0, sizeof(m));
	strlcpy(m.name, argv[1], sizeof(m.name));
	m.count = 2;
	m.list = (uintptr_t)list;
	check("media list", ioctl(s, XMEDIA, &m), 0);
	check("  one entry", list[0], 0x20);
	check("  no second", list[1], -7);
	printf("%s\n", fails == 0 ? "PASS" : "FAIL");
	return (fails != 0);
}
