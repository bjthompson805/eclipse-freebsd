/*
 * n1wifi: test tool for /dev/n1wifi (apple_n1 Wi-Fi control, see
 * docs/subsystems/n1-wifi-interface.md).
 *
 *   n1wifi status
 *   n1wifi scan [-n]            start a scan; wait for it unless -n
 *   n1wifi list
 *   n1wifi join [-b BSSID] [-n] SSID [passphrase]   (root)
 *   n1wifi join -k PMKHEX [-b BSSID] [-n] SSID       (root)
 *   n1wifi disconnect                                (root)
 *   n1wifi radio on|off                              (root)
 *   n1wifi pmk SSID [passphrase]   print the PMK (hw.apple_n1.pmk format)
 *
 * The passphrase is read from the terminal when it is not given. The PMK is
 * PBKDF2-HMAC-SHA1(passphrase, SSID, 4096 iterations, 32 bytes), the WPA2
 * PSK derivation (IEEE 802.11 annex J.4); the firmware takes the PMK.
 */

#include <sys/types.h>
#include <sys/ioctl.h>

#include <ctype.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <readpassphrase.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <openssl/evp.h>

#include <arm64/apple/apple_n1_wifi.h>	/* freebsd/src/sys, see Makefile */

#define	DEV	"/dev/n1wifi"

static int fd = -1;

static void
usage(void)
{
	fprintf(stderr,
	    "usage: n1wifi status | scan [-n] | list |\n"
	    "       join [-n] [-b bssid] [-k pmkhex] ssid [passphrase] |\n"
	    "       disconnect | radio on|off | pmk ssid [passphrase]\n");
	exit(2);
}

static void
get_status(struct n1wifi_status *st)
{
	if (ioctl(fd, N1WIFI_STATUS, st) == -1)
		err(1, "N1WIFI_STATUS");
	if (st->version != N1WIFI_VERSION)
		errx(1, "interface version %u, tool built for %u",
		    st->version, N1WIFI_VERSION);
}

static void
print_ssid(const uint8_t *s, int len)
{
	int i;

	for (i = 0; i < len; i++)
		putchar(isprint(s[i]) ? s[i] : '?');
}

static const char *
security(uint16_t sec)
{
	static char buf[64];

	if (sec & N1WIFI_SEC_RSN) {
		snprintf(buf, sizeof(buf), "%s%s%s%s%s",
		    sec & N1WIFI_SEC_SAE ? (sec & N1WIFI_SEC_PSK ?
		    "WPA2/WPA3" : "WPA3") : "WPA2",
		    sec & N1WIFI_SEC_PSK ? "-PSK" : "",
		    sec & N1WIFI_SEC_8021X ? "-EAP" : "",
		    sec & N1WIFI_SEC_CCMP ? "" : "-TKIP",
		    sec & N1WIFI_SEC_PMF_REQ ? "-PMF" : "");
		return (buf);
	}
	if (sec & N1WIFI_SEC_WPA1)
		return ("WPA1");
	return (sec & N1WIFI_SEC_PRIVACY ? "WEP" : "open");
}

static void
cmd_status(void)
{
	struct n1wifi_status st;

	get_status(&st);
	printf("flags:%s%s%s%s%s%s\n",
	    st.flags & N1WIFI_F_UP ? " up" : " DOWN",
	    st.flags & N1WIFI_F_RADIO ? " radio" : " radio-off",
	    st.flags & N1WIFI_F_SCANNING ? " scanning" : "",
	    st.flags & N1WIFI_F_JOINING ? " joining" : "",
	    st.flags & N1WIFI_F_CONNECTED ? " connected" : "",
	    st.flags & N1WIFI_F_IFNET ? " n1w0" : "");
	printf("mac: %02x:%02x:%02x:%02x:%02x:%02x\n", st.mac[0], st.mac[1],
	    st.mac[2], st.mac[3], st.mac[4], st.mac[5]);
	printf("ssid: \"");
	print_ssid(st.ssid, st.ssid_len);
	printf("\"\nbssid: %02x:%02x:%02x:%02x:%02x:%02x channel %u rssi %d\n",
	    st.bssid[0], st.bssid[1], st.bssid[2], st.bssid[3], st.bssid[4],
	    st.bssid[5], st.channel, st.rssi);
	printf("scans: %u, joins: %u, last join: error %d (%s), "
	    "firmware status %u\n", st.scan_gen, st.join_gen, st.join_error,
	    strerror(st.join_error), st.join_status);
}

static void
cmd_list(void)
{
	struct n1wifi_list *l;
	struct n1wifi_bss *b;
	uint32_t i;

	if ((l = calloc(1, sizeof(*l))) == NULL)
		err(1, "calloc");
	if (ioctl(fd, N1WIFI_LIST, l) == -1)
		err(1, "N1WIFI_LIST");
	printf("%-17s %4s %5s %-4s %-20s %s\n", "BSSID", "CHAN", "RSSI",
	    "JOIN", "SECURITY", "SSID");
	for (i = 0; i < l->count; i++) {
		b = &l->bss[i];
		printf("%02x:%02x:%02x:%02x:%02x:%02x %4u %5d %-4s %-20s ",
		    b->bssid[0], b->bssid[1], b->bssid[2], b->bssid[3],
		    b->bssid[4], b->bssid[5], b->channel, b->rssi,
		    b->security & N1WIFI_SEC_JOINABLE ? "yes" : "no",
		    security(b->security));
		if (b->ssid_len == 0)
			printf("(hidden)");
		else
			print_ssid(b->ssid, b->ssid_len);
		putchar('\n');
	}
	free(l);
}

/* Poll the status until the generation counter moves (60 s at most) */
static int
wait_gen(int join, uint32_t gen, struct n1wifi_status *st)
{
	int i;

	for (i = 0; i < 600; i++) {
		get_status(st);
		if ((join ? st->join_gen : st->scan_gen) != gen &&
		    !(st->flags & (join ? N1WIFI_F_JOINING :
		    N1WIFI_F_SCANNING)))
			return (0);
		if (!(st->flags & (join ? N1WIFI_F_JOINING :
		    N1WIFI_F_SCANNING)))
			return (-1);	/* finished without a result */
		usleep(100000);
	}
	return (-1);
}

static void
cmd_scan(int nowait)
{
	struct n1wifi_status st;
	uint32_t gen;

	get_status(&st);
	gen = st.scan_gen;
	if (ioctl(fd, N1WIFI_SCAN) == -1)
		err(1, "N1WIFI_SCAN");
	if (nowait)
		return;
	if (wait_gen(0, gen, &st) != 0)
		errx(1, "scan did not complete (see dmesg)");
	cmd_list();
}

static void
derive_pmk(const char *ssid, const char *pass, uint8_t pmk[32])
{
	size_t n = strlen(pass);

	if (n < 8 || n > 63)
		errx(1, "a WPA passphrase has 8 to 63 characters");
	if (PKCS5_PBKDF2_HMAC_SHA1(pass, n, (const unsigned char *)ssid,
	    strlen(ssid), 4096, 32, pmk) != 1)
		errx(1, "PBKDF2 failed");
}

static const char *
get_pass(const char *given, char *buf, size_t size)
{
	if (given != NULL)
		return (given);
	if (readpassphrase("Passphrase: ", buf, size, RPP_REQUIRE_TTY) == NULL)
		err(1, "readpassphrase");
	return (buf);
}

static int
hexbyte(const char *s)
{
	char b[3] = { s[0], s[1], 0 };
	char *end;
	long v;

	if (!isxdigit((unsigned char)s[0]) || !isxdigit((unsigned char)s[1]))
		return (-1);
	v = strtol(b, &end, 16);
	return (*end == '\0' ? (int)v : -1);
}

static void
parse_bssid(const char *s, uint8_t *mac)
{
	int i, v;

	for (i = 0; i < 6; i++, s += 3) {
		if ((v = hexbyte(s)) < 0 || (i < 5 && s[2] != ':') ||
		    (i == 5 && s[2] != '\0'))
			errx(1, "bad BSSID (want xx:xx:xx:xx:xx:xx)");
		mac[i] = v;
	}
}

static void
cmd_join(int argc, char **argv)
{
	struct n1wifi_join j;
	struct n1wifi_status st;
	char buf[128];
	const char *pmkhex = NULL, *ssid;
	int ch, nowait = 0, i, v;
	uint32_t gen;

	memset(&j, 0, sizeof(j));
	optind = 1;
	while ((ch = getopt(argc, argv, "b:k:n")) != -1)
		switch (ch) {
		case 'b':
			parse_bssid(optarg, j.bssid);
			j.flags |= N1WIFI_J_BSSID;
			break;
		case 'k':
			pmkhex = optarg;
			break;
		case 'n':
			nowait = 1;
			break;
		default:
			usage();
		}
	argc -= optind;
	argv += optind;
	if (argc < 1 || argc > 2 || (pmkhex != NULL && argc != 1))
		usage();
	ssid = argv[0];
	if (strlen(ssid) == 0 || strlen(ssid) > 32)
		errx(1, "an SSID has 1 to 32 bytes");
	j.ssid_len = strlen(ssid);
	memcpy(j.ssid, ssid, j.ssid_len);
	if (pmkhex != NULL) {
		if (strlen(pmkhex) != 64)
			errx(1, "the PMK is 64 hex digits");
		for (i = 0; i < 32; i++) {
			if ((v = hexbyte(pmkhex + 2 * i)) < 0)
				errx(1, "the PMK is 64 hex digits");
			j.pmk[i] = v;
		}
	} else
		derive_pmk(ssid, get_pass(argc > 1 ? argv[1] : NULL, buf,
		    sizeof(buf)), j.pmk);
	explicit_bzero(buf, sizeof(buf));
	get_status(&st);
	gen = st.join_gen;
	if (ioctl(fd, N1WIFI_JOIN, &j) == -1)
		err(1, "N1WIFI_JOIN");
	explicit_bzero(&j, sizeof(j));
	if (nowait)
		return;
	if (wait_gen(1, gen, &st) != 0)
		errx(1, "join did not complete");
	if (st.join_error != 0)
		errx(1, "join failed: %s, firmware status %u",
		    strerror(st.join_error), st.join_status);
	printf("joined; run dhclient n1w0 if rc did not\n");
}

static void
cmd_pmk(int argc, char **argv)
{
	uint8_t pmk[32];
	char buf[128];
	int i;

	if (argc < 2 || argc > 3)
		usage();
	derive_pmk(argv[1], get_pass(argc > 2 ? argv[2] : NULL, buf,
	    sizeof(buf)), pmk);
	explicit_bzero(buf, sizeof(buf));
	for (i = 0; i < 32; i++)
		printf("%02x", pmk[i]);
	putchar('\n');
	explicit_bzero(pmk, sizeof(pmk));
}

int
main(int argc, char **argv)
{
	int on;

	if (argc < 2)
		usage();
	if (strcmp(argv[1], "pmk") == 0) {
		cmd_pmk(argc - 1, argv + 1);
		return (0);
	}
	if ((fd = open(DEV, O_RDONLY)) == -1)
		err(1, "%s", DEV);
	if (strcmp(argv[1], "status") == 0 && argc == 2)
		cmd_status();
	else if (strcmp(argv[1], "list") == 0 && argc == 2)
		cmd_list();
	else if (strcmp(argv[1], "scan") == 0 && argc <= 3)
		cmd_scan(argc == 3 && strcmp(argv[2], "-n") == 0);
	else if (strcmp(argv[1], "join") == 0)
		cmd_join(argc - 1, argv + 1);
	else if (strcmp(argv[1], "disconnect") == 0 && argc == 2) {
		if (ioctl(fd, N1WIFI_DISCONNECT) == -1)
			err(1, "N1WIFI_DISCONNECT");
	} else if (strcmp(argv[1], "radio") == 0 && argc == 3 &&
	    (strcmp(argv[2], "on") == 0 || strcmp(argv[2], "off") == 0)) {
		on = strcmp(argv[2], "on") == 0;
		if (ioctl(fd, N1WIFI_RADIO, &on) == -1)
			err(1, "N1WIFI_RADIO");
	} else
		usage();
	return (0);
}
