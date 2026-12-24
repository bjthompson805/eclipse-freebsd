/*-
 * Copyright (c) 2026 The Eclipse FreeBSD Authors
 *
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * eclipsefw: the Mac's own firmware, made into the files the drivers load
 * from /boot/firmware/apple (tools/firmware/README.md). In C, so the
 * installer's RAM root and an installed system, which have no Python, can
 * both run it.
 *
 *   eclipsefw n1 FTAB IM4M BWC3 OUT    the N1 Wi-Fi/Bluetooth image, as
 *                                      macOS's centaurid builds it
 *   eclipsefw setfile CAMERAD DIR      the camera setfiles, carved from
 *                                      macOS's appleh16camerad
 *   eclipsefw mtfw IMG4|IM4P OUT       the trackpad firmware, serialized
 *                                      as asahi-installer does
 *   eclipsefw ipsw MODEL MEMBER OUT    one file of Apple's current restore
 *                                      image (IPSW) for MODEL (Mac17,4),
 *                                      read with HTTP range requests
 *   eclipsefw pmk SSID                 the WPA2 key for hw.apple_n1.pmk;
 *                                      the passphrase is read from stdin
 */

#include <sys/param.h>
#include <sys/stat.h>

#include <ctype.h>
#include <err.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <fetch.h>
#include <string.h>
#include <unistd.h>
#include <zlib.h>

#include <openssl/evp.h>

/* ---------------------------------------------------------------- files */

struct buf {
	uint8_t *p;
	size_t len, cap;
};

static void
put(struct buf *b, const void *data, size_t len)
{
	if (b->len + len > b->cap) {
		b->cap = (b->len + len) * 2 + 4096;
		if ((b->p = realloc(b->p, b->cap)) == NULL)
			err(1, "realloc");
	}
	memcpy(b->p + b->len, data, len);
	b->len += len;
}

static void
put_le32(struct buf *b, uint32_t v)
{
	uint8_t x[4] = { v, v >> 8, v >> 16, v >> 24 };

	put(b, x, 4);
}

static void
put_zero(struct buf *b, size_t n)
{
	static const uint8_t z[64];

	while (n > 0) {
		size_t k = n < sizeof(z) ? n : sizeof(z);
		put(b, z, k);
		n -= k;
	}
}

static uint8_t *
slurp(const char *path, size_t *len)
{
	FILE *f;
	struct stat st;
	uint8_t *p;

	if ((f = fopen(path, "rb")) == NULL || fstat(fileno(f), &st) != 0)
		err(1, "%s", path);
	if ((p = malloc(st.st_size + 1)) == NULL)
		err(1, "malloc");
	if (fread(p, 1, st.st_size, f) != (size_t)st.st_size)
		err(1, "%s: read", path);
	fclose(f);
	p[st.st_size] = 0;
	*len = st.st_size;
	return (p);
}

static void
spit(const char *path, const void *p, size_t len)
{
	FILE *f;

	if ((f = fopen(path, "wb")) == NULL || fwrite(p, 1, len, f) != len ||
	    fclose(f) != 0)
		err(1, "%s", path);
}

static uint32_t
le32(const uint8_t *p)
{
	return (p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24);
}

static uint16_t
le16(const uint8_t *p)
{
	return (p[0] | p[1] << 8);
}

static uint64_t
le64(const uint8_t *p)
{
	return (le32(p) | (uint64_t)le32(p + 4) << 32);
}

static uint32_t
be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]);
}

static void
wr_le32(uint8_t *p, uint32_t v)
{
	p[0] = v;
	p[1] = v >> 8;
	p[2] = v >> 16;
	p[3] = v >> 24;
}

/* ------------------------------------------------------------------ DER */

/*
 * One DER header at p[*i]: returns the tag, leaves *i at the contents and
 * sets *n to their length. High tag numbers (BWC3's private tags) are
 * skipped over.
 */
static int
der(const uint8_t *b, size_t blen, size_t *i, size_t *n)
{
	int tag;
	size_t k;

	if (*i + 2 > blen)
		errx(1, "DER: truncated");
	tag = b[(*i)++];
	if ((tag & 0x1f) == 0x1f) {
		while (*i < blen && (b[*i] & 0x80))
			(*i)++;
		(*i)++;
	}
	if (*i >= blen)
		errx(1, "DER: truncated");
	*n = b[(*i)++];
	if (*n & 0x80) {
		k = *n & 0x7f;
		if (k > 8 || *i + k > blen)
			errx(1, "DER: bad length");
		for (*n = 0; k > 0; k--)
			*n = *n << 8 | b[(*i)++];
	}
	if (*i + *n > blen)
		errx(1, "DER: length past the end");
	return (tag);
}

static void
der_skip(const uint8_t *b, size_t blen, size_t *i)
{
	size_t n;

	der(b, blen, i, &n);
	*i += n;
}

/* ------------------------------------------------------------------- n1 */

struct subcc {
	char cc[5];
	const uint8_t *p;
	size_t len;
};

/*
 * The calibration blobs in BWC3-<ECID>: IMG4 { IM4P { "IM4P", "BWC3", ver,
 * OCTET { SEQ { id, ver, [private] SET { SEQ { id, ".", data } ... } } } } }.
 * The ids are stored byte-reversed.
 */
static int
bwc3_subccs(const uint8_t *b, size_t blen, struct subcc *out, int max)
{
	size_t i = 0, j, n, end;
	int count = 0;

	der(b, blen, &i, &n);			/* IMG4 SEQUENCE */
	der_skip(b, blen, &i);			/* "IMG4" */
	der(b, blen, &i, &n);			/* IM4P SEQUENCE */
	for (int k = 0; k < 3; k++)		/* "IM4P", "BWC3", "1.0" */
		der_skip(b, blen, &i);
	der(b, blen, &i, &n);			/* OCTET STRING */
	der(b, blen, &i, &n);			/* SEQUENCE */
	end = i + n;
	while (i < end) {
		int tag;

		j = i;
		tag = der(b, blen, &j, &n);
		if ((tag & 0x1f) == 0x1f) {
			size_t k = j, m, kend;

			der(b, blen, &k, &m);	/* SET */
			kend = k + m;
			while (k < kend && count < max) {
				size_t q = k, qn, r, rn, s, sn;

				der(b, blen, &q, &qn);	/* SEQ */
				r = q;
				der(b, blen, &r, &rn);	/* id */
				if (rn != 4)
					errx(1, "BWC3: odd id");
				for (int c = 0; c < 4; c++)
					out[count].cc[c] = b[r + 3 - c];
				out[count].cc[4] = 0;
				r += rn;
				der_skip(b, blen, &r);	/* "." */
				s = r;
				der(b, blen, &s, &sn);	/* data */
				out[count].p = b + s;
				out[count].len = sn;
				count++;
				k = q + qn;
			}
			if (count > 0)
				break;
		}
		i = j + n;
	}
	return (count);
}

static const struct subcc *
subcc_find(const struct subcc *s, int n, const char *cc)
{
	for (int i = 0; i < n; i++)
		if (strcmp(s[i].cc, cc) == 0)
			return (&s[i]);
	errx(1, "BWC3: no %s calibration", cc);
}

/* RTKit NVRAM ("SvvN") with one string item. */
static void
n1_nvrm(struct buf *o, const char *name, const char *value)
{
	struct buf body = { 0 };
	char nm[8] = { 0 };
	uint32_t total;

	strncpy(nm, name, sizeof(nm));
	put(&body, nm, 8);
	put_le32(&body, strlen(value));
	put_le32(&body, 0x20000);
	put(&body, value, strlen(value));
	total = 0x18 + body.len;
	put_le32(o, 0x4e767653);
	put_le32(o, crc32(0, body.p, body.len));
	put_le32(o, total);
	put_le32(o, total);
	put_le32(o, 1);
	put_le32(o, 1);
	put(o, body.p, body.len);
	free(body.p);
}

/* _cal: a 64-byte header (count), 64-byte descriptors, then the data. */
static void
n1_cal(struct buf *o, const struct subcc **c, int n)
{
	uint32_t off = 0x40 + 0x40 * n;

	put_le32(o, n);
	put_zero(o, 0x3c);
	for (int i = 0; i < n; i++) {
		put_zero(o, 8);
		put_le32(o, off);
		put_le32(o, c[i]->len);
		put_zero(o, 0x30);
		off += c[i]->len;
	}
	for (int i = 0; i < n; i++)
		put(o, c[i]->p, c[i]->len);
}

/* _apb: the Wi-Fi patch bay, J815's "centauri" registry node values. */
static void
n1_apb(struct buf *o)
{
	static const uint8_t bo_tab[6] = { 0, 1, 0, 1, 0, 1 };
	static const uint8_t dc_tab[6] = { 100, 50, 100, 50, 100, 50 };
	const float volt_lo = 2.9f, volt_hi = 3.3f;
	uint8_t rec[0x1d] = { 0 }, x[512] = { 0 };
	uint32_t v;

	memcpy(rec, bo_tab, 6);
	rec[6] = 65;
	memcpy(rec + 7, bo_tab, 6);
	rec[13] = 65;
	memcpy(rec + 14, dc_tab, 6);
	rec[20] = 85;
	memcpy(&v, &volt_lo, 4);
	wr_le32(rec + 21, v);
	memcpy(&v, &volt_hi, 4);
	wr_le32(rec + 25, v);
	x[0] = 0x01;
	x[1] = 0x1f;
	memcpy(x + 2, rec, sizeof(rec));
	x[2 + sizeof(rec)] = 0xff;
	x[3 + sizeof(rec)] = 0x02;
	put(o, x, sizeof(x));
}

/* _bpb: the Bluetooth patch bay. */
static void
n1_bpb(struct buf *o, const char *platform)
{
	uint8_t b[200] = { 0 };

	wr_le32(b, 0xcafecafe);
	wr_le32(b + 4, 1);
	memcpy(b + 8, platform, strlen(platform));
	wr_le32(b + 0xc4, 0xcafecafe);
	put(o, b, sizeof(b));
}

/*
 * The image centaurid sends: the manifest after the entry table, and the
 * new files appended (data at the end, entries at the end of the table).
 */
static int
cmd_n1(int argc, char **argv)
{
	size_t flen, mlen, blen;
	uint8_t *ftab, *im4m, *bwc3;
	struct subcc subs[16];
	const struct subcc *cal[3];
	struct buf files[4] = { 0 }, out = { 0 };
	static const char *tags[4] = { "nvrm", "_cal", "_apb", "_bpb" };
	uint32_t n, total, top, shift, end;
	int nsubs;

	if (argc != 5)
		errx(2, "usage: eclipsefw n1 FTAB IM4M BWC3 OUT");
	ftab = slurp(argv[1], &flen);
	im4m = slurp(argv[2], &mlen);
	bwc3 = slurp(argv[3], &blen);
	if (flen < 0x30 || memcmp(ftab + 0x20, "rkosftab", 8) != 0)
		errx(1, "%s: not an ftab", argv[1]);
	if (le64(ftab + 0x10) != 0)
		errx(1, "%s: already has a manifest", argv[1]);
	n = le32(ftab + 0x28);
	if (n > 256 || 0x30 + 16 * (size_t)n > flen)
		errx(1, "%s: bad entry table", argv[1]);

	nsubs = bwc3_subccs(bwc3, blen, subs, 16);
	cal[0] = subcc_find(subs, nsubs, "W2CS");
	cal[1] = subcc_find(subs, nsubs, "WFCS");
	cal[2] = subcc_find(subs, nsubs, "BTCS");
	n1_nvrm(&files[0], "wsku", "X0");
	n1_cal(&files[1], cal, 3);
	n1_apb(&files[2]);
	n1_bpb(&files[3], "J815AP");

	total = n + 4;
	top = 0x30 + 16 * total;
	shift = top + mlen - (0x30 + 16 * n);
	end = top + mlen + (flen - (0x30 + 16 * n));

	put(&out, ftab, 0x30);
	wr_le32(out.p + 0x10, top);
	wr_le32(out.p + 0x14, mlen);
	wr_le32(out.p + 0x28, total);
	for (uint32_t i = 0; i < n; i++) {
		const uint8_t *e = ftab + 0x30 + 16 * i;

		put(&out, e, 4);
		put_le32(&out, le32(e + 4) + shift);
		put(&out, e + 8, 8);
	}
	for (int i = 0; i < 4; i++) {
		put(&out, tags[i], 4);
		put_le32(&out, end);
		put_le32(&out, files[i].len);
		put_le32(&out, 0);
		end += files[i].len;
	}
	put(&out, im4m, mlen);
	put(&out, ftab + 0x30 + 16 * n, flen - (0x30 + 16 * n));
	for (int i = 0; i < 4; i++)
		put(&out, files[i].p, files[i].len);
	spit(argv[4], out.p, out.len);
	printf("%s: %zu bytes\n", argv[4], out.len);
	return (0);
}

/* -------------------------------------------------------------- setfile */

/*
 * The camera setfiles are embedded in appleh16camerad, each on a page
 * boundary and starting with its sensor id word (apple_isp_cam.c's
 * isp_setfiles[]: magic and size). The program is a universal binary whose
 * slices carry the same files; the first copy is taken.
 */
static int
cmd_setfile(int argc, char **argv)
{
	static const struct {
		uint32_t magic;
		const char *name;
	} want[] = {
		{ 0x22260201, "isp_2226_02XX.dat" },
		{ 0x22240106, "isp_2224_01XX.dat" },
	};
	const size_t size = 0x6ff4;
	size_t len;
	uint8_t *p;
	int missing = 0;
	char path[1024];

	if (argc != 3)
		errx(2, "usage: eclipsefw setfile APPLEH16CAMERAD DIR");
	p = slurp(argv[1], &len);
	for (size_t w = 0; w < sizeof(want) / sizeof(want[0]); w++) {
		size_t off, found = 0;

		for (off = 0x1000; off + size <= len && found == 0; off += 0x1000)
			if (be32(p + off) == want[w].magic)
				found = off;
		if (found == 0) {
			warnx("%s: no setfile %08x", argv[1], want[w].magic);
			missing++;
			continue;
		}
		snprintf(path, sizeof(path), "%s/%s", argv[2], want[w].name);
		spit(path, p + found, size);
		printf("%s: from offset 0x%zx\n", path, found);
	}
	return (missing ? 1 : 0);
}

/* ----------------------------------------------------------------- mtfw */

/* The plist, after IDREF resolution, as plistlib would load it. */
enum ptype { P_DICT, P_ARRAY, P_STRING, P_INT, P_DATA, P_TRUE, P_FALSE, P_NONE };

struct pnode {
	enum ptype type;
	char *s;		/* P_STRING; P_DATA bytes */
	size_t slen;
	uint64_t i;
	int n;			/* P_DICT, P_ARRAY: entries */
	char **keys;		/* P_DICT */
	struct pnode **v;
};

/* A parsed XML element. */
struct xel {
	char tag[16];
	char id[16], idref[16];
	char *text;
	size_t textlen;
	int n;
	struct xel **kids;
};

static struct xel **xids;
static int nxids;

static const char *xp, *xend;

static void
xskip_ws(void)
{
	while (xp < xend && isspace((unsigned char)*xp))
		xp++;
}

/* The text of an element, with entities decoded. */
static void
xtext(struct buf *t, const char *s, const char *e)
{
	while (s < e) {
		if (*s != '&') {
			put(t, s++, 1);
			continue;
		}
		const char *semi = memchr(s, ';', e - s);
		if (semi == NULL)
			errx(1, "mtfw: bad entity");
		char c[8];
		size_t clen = 1;
		if (strncmp(s, "&lt;", 4) == 0)
			c[0] = '<';
		else if (strncmp(s, "&gt;", 4) == 0)
			c[0] = '>';
		else if (strncmp(s, "&amp;", 5) == 0)
			c[0] = '&';
		else if (strncmp(s, "&quot;", 6) == 0)
			c[0] = '"';
		else if (strncmp(s, "&apos;", 6) == 0)
			c[0] = '\'';
		else if (s[1] == '#') {
			unsigned long u = s[2] == 'x' ? strtoul(s + 3, NULL, 16) :
			    strtoul(s + 2, NULL, 10);
			if (u < 0x80)
				c[0] = u;
			else if (u < 0x800) {
				c[0] = 0xc0 | u >> 6;
				c[1] = 0x80 | (u & 0x3f);
				clen = 2;
			} else if (u < 0x10000) {
				c[0] = 0xe0 | u >> 12;
				c[1] = 0x80 | ((u >> 6) & 0x3f);
				c[2] = 0x80 | (u & 0x3f);
				clen = 3;
			} else {
				c[0] = 0xf0 | u >> 18;
				c[1] = 0x80 | ((u >> 12) & 0x3f);
				c[2] = 0x80 | ((u >> 6) & 0x3f);
				c[3] = 0x80 | (u & 0x3f);
				clen = 4;
			}
		} else
			errx(1, "mtfw: unknown entity");
		put(t, c, clen);
		s = semi + 1;
	}
}

static void
xattr(struct xel *el, const char *name, const char *val, size_t vlen)
{
	char *dst = NULL;

	if (strcmp(name, "ID") == 0)
		dst = el->id;
	else if (strcmp(name, "IDREF") == 0)
		dst = el->idref;
	if (dst == NULL)
		return;
	if (vlen >= sizeof(el->id))
		errx(1, "mtfw: long ID");
	memcpy(dst, val, vlen);
	dst[vlen] = 0;
}

/* Skip <?...?>, <!...> and comments. */
static void
xskip_misc(void)
{
	for (;;) {
		xskip_ws();
		if (xp + 4 <= xend && strncmp(xp, "<!--", 4) == 0) {
			const char *e = strstr(xp, "-->");
			if (e == NULL)
				errx(1, "mtfw: open comment");
			xp = e + 3;
		} else if (xp + 2 <= xend && (xp[1] == '?' || xp[1] == '!') && xp[0] == '<') {
			const char *e = memchr(xp, '>', xend - xp);
			if (e == NULL)
				errx(1, "mtfw: bad XML");
			xp = e + 1;
		} else
			return;
	}
}

static struct xel *
xparse(void)
{
	struct xel *el = calloc(1, sizeof(*el));
	struct buf text = { 0 };
	const char *s;
	size_t n;

	xskip_misc();
	if (xp >= xend || *xp != '<')
		errx(1, "mtfw: expected an element");
	xp++;
	s = xp;
	while (xp < xend && (isalnum((unsigned char)*xp) || *xp == '_'))
		xp++;
	n = xp - s;
	if (n == 0 || n >= sizeof(el->tag))
		errx(1, "mtfw: bad tag");
	memcpy(el->tag, s, n);
	for (;;) {
		char name[16];

		xskip_ws();
		if (xp >= xend)
			errx(1, "mtfw: truncated");
		if (*xp == '/' && xp + 1 < xend && xp[1] == '>') {
			xp += 2;
			goto done;
		}
		if (*xp == '>') {
			xp++;
			break;
		}
		s = xp;
		while (xp < xend && *xp != '=' && !isspace((unsigned char)*xp))
			xp++;
		n = xp - s;
		if (n >= sizeof(name))
			errx(1, "mtfw: long attribute");
		memcpy(name, s, n);
		name[n] = 0;
		xskip_ws();
		if (xp + 2 > xend || *xp != '=')
			errx(1, "mtfw: bad attribute");
		xp++;
		xskip_ws();
		char q = *xp++;
		s = xp;
		while (xp < xend && *xp != q)
			xp++;
		xattr(el, name, s, xp - s);
		xp++;
	}
	/* Contents: text or child elements, then </tag>. */
	for (;;) {
		s = xp;
		while (xp < xend && *xp != '<')
			xp++;
		xtext(&text, s, xp);
		if (xp + 4 <= xend && strncmp(xp, "<!--", 4) == 0) {
			xskip_misc();
			continue;
		}
		if (xp + 1 < xend && xp[1] == '/') {
			const char *e = memchr(xp, '>', xend - xp);
			if (e == NULL)
				errx(1, "mtfw: truncated");
			xp = e + 1;
			break;
		}
		el->kids = realloc(el->kids, (el->n + 1) * sizeof(*el->kids));
		el->kids[el->n++] = xparse();
	}
done:
	put(&text, "", 1);
	el->text = (char *)text.p;
	el->textlen = text.len - 1;
	if (el->id[0]) {
		xids = realloc(xids, (nxids + 1) * sizeof(*xids));
		xids[nxids++] = el;
	}
	return (el);
}

static struct xel *
xref(const char *id)
{
	for (int i = 0; i < nxids; i++)
		if (strcmp(xids[i]->id, id) == 0)
			return (xids[i]);
	errx(1, "mtfw: IDREF %s has no ID", id);
}

static const char *
strip(const char *s, size_t *len)
{
	while (*len > 0 && isspace((unsigned char)*s)) {
		s++;
		(*len)--;
	}
	while (*len > 0 && isspace((unsigned char)s[*len - 1]))
		(*len)--;
	return (s);
}

static void
base64(struct buf *o, const char *s, size_t len)
{
	uint32_t acc = 0;
	int bits = 0;

	for (size_t i = 0; i < len; i++) {
		int c = (unsigned char)s[i], v;

		if (c >= 'A' && c <= 'Z')
			v = c - 'A';
		else if (c >= 'a' && c <= 'z')
			v = c - 'a' + 26;
		else if (c >= '0' && c <= '9')
			v = c - '0' + 52;
		else if (c == '+')
			v = 62;
		else if (c == '/')
			v = 63;
		else
			continue;	/* whitespace, padding */
		acc = acc << 6 | v;
		bits += 6;
		if (bits >= 8) {
			uint8_t byte = acc >> (bits - 8);
			put(o, &byte, 1);
			bits -= 8;
		}
	}
}

/* An element as a plist value; an IDREF is a fresh copy of its target. */
static struct pnode *
pconv(const struct xel *el)
{
	struct pnode *p;

	if (el->idref[0])
		return (pconv(xref(el->idref)));
	p = calloc(1, sizeof(*p));
	if (strcmp(el->tag, "dict") == 0) {
		p->type = P_DICT;
		if (el->n % 2)
			errx(1, "mtfw: dict without a value");
		for (int i = 0; i < el->n; i += 2) {
			if (strcmp(el->kids[i]->tag, "key") != 0)
				errx(1, "mtfw: dict entry without a key");
			p->keys = realloc(p->keys, (p->n + 1) * sizeof(*p->keys));
			p->v = realloc(p->v, (p->n + 1) * sizeof(*p->v));
			p->keys[p->n] = strdup(el->kids[i]->text);
			p->v[p->n++] = pconv(el->kids[i + 1]);
		}
	} else if (strcmp(el->tag, "array") == 0) {
		p->type = P_ARRAY;
		p->v = calloc(el->n + 1, sizeof(*p->v));
		for (int i = 0; i < el->n; i++)
			p->v[p->n++] = pconv(el->kids[i]);
	} else if (strcmp(el->tag, "string") == 0) {
		p->type = P_STRING;
		p->s = strdup(el->text);
		p->slen = el->textlen;
	} else if (strcmp(el->tag, "integer") == 0) {
		size_t len = el->textlen;
		const char *t = strip(el->text, &len);
		char *e;

		p->type = P_INT;
		if (len > 0 && t[0] == '-')
			errx(1, "mtfw: negative integer");
		if (len > 2 && t[0] == '0' && (t[1] == 'x' || t[1] == 'X'))
			p->i = strtoull(t + 2, &e, 16);
		else
			p->i = strtoull(t, &e, 10);
		if (e != t + len || len == 0)
			errx(1, "mtfw: bad integer");
	} else if (strcmp(el->tag, "data") == 0) {
		struct buf d = { 0 };

		p->type = P_DATA;
		base64(&d, el->text, el->textlen);
		p->s = (char *)d.p;
		p->slen = d.len;
	} else if (strcmp(el->tag, "true") == 0) {
		p->type = P_TRUE;
	} else if (strcmp(el->tag, "false") == 0) {
		p->type = P_FALSE;
	} else
		errx(1, "mtfw: unsupported <%s>", el->tag);
	return (p);
}

static struct pnode *
pget(const struct pnode *d, const char *key)
{
	if (d == NULL || d->type != P_DICT)
		return (NULL);
	for (int i = 0; i < d->n; i++)
		if (strcmp(d->keys[i], key) == 0)
			return (d->v[i]);
	return (NULL);
}

/* d[key] = None, in place, or appended (as a Python dict does). */
static void
pset_none(struct pnode *d, const char *key)
{
	struct pnode *none = calloc(1, sizeof(*none));

	none->type = P_NONE;
	for (int i = 0; i < d->n; i++) {
		if (strcmp(d->keys[i], key) == 0) {
			d->v[i] = none;
			return;
		}
	}
	d->keys = realloc(d->keys, (d->n + 1) * sizeof(*d->keys));
	d->v = realloc(d->v, (d->n + 1) * sizeof(*d->v));
	d->keys[d->n] = strdup(key);
	d->v[d->n++] = none;
}

static long iface_offset = -1;

static void
ser_str(struct buf *o, const char *s, size_t len)
{
	uint8_t h[2];

	len++;	/* with its NUL */
	if (len < 0x18) {
		h[0] = 0x60 + len;
		put(o, h, 1);
	} else {
		if (len > 0xff)
			errx(1, "mtfw: string too long");
		h[0] = 0x78;
		h[1] = len;
		put(o, h, 2);
	}
	put(o, s, len - 1);
	put(o, "", 1);
}

/* asahi-installer's serializer (asahi_firmware/multitouch.py). */
static void
ser(struct buf *o, const struct pnode *p)
{
	uint8_t h[5];

	switch (p->type) {
	case P_NONE:
		if (iface_offset >= 0)
			errx(1, "mtfw: more than one interface number");
		iface_offset = o->len;
		h[0] = 0;
		put(o, h, 1);
		break;
	case P_TRUE:
		h[0] = 0xf5;
		put(o, h, 1);
		break;
	case P_FALSE:	/* a Python bool is an int: 0 */
		h[0] = 0;
		put(o, h, 1);
		break;
	case P_DICT:
		if (p->n >= 0x10)
			errx(1, "mtfw: dict too large");
		h[0] = 0xa0 + p->n;
		put(o, h, 1);
		for (int i = 0; i < p->n; i++) {
			ser_str(o, p->keys[i], strlen(p->keys[i]));
			ser(o, p->v[i]);
		}
		break;
	case P_ARRAY:
		if (p->n >= 0x18)
			errx(1, "mtfw: array too large");
		h[0] = 0x80 + p->n;
		put(o, h, 1);
		for (int i = 0; i < p->n; i++)
			ser(o, p->v[i]);
		break;
	case P_STRING:
		ser_str(o, p->s, p->slen);
		break;
	case P_INT:
		if (p->i < 0x18) {
			h[0] = p->i;
			put(o, h, 1);
		} else if (p->i <= 0xff) {
			h[0] = 0x18;
			h[1] = p->i;
			put(o, h, 2);
		} else if (p->i <= 0xffff) {
			h[0] = 0x19;
			h[1] = p->i >> 8;
			h[2] = p->i;
			put(o, h, 3);
		} else if (p->i <= 0xffffffff) {
			h[0] = 0x1a;
			h[1] = p->i >> 24;
			h[2] = p->i >> 16;
			h[3] = p->i >> 8;
			h[4] = p->i;
			put(o, h, 5);
		} else
			errx(1, "mtfw: integer too large");
		break;
	case P_DATA:
		if (p->slen > 0xffff)
			errx(1, "mtfw: data too large");
		/* The data (after its 3-byte header) starts 4-aligned. */
		while ((o->len + 3) % 4 != 0) {
			h[0] = 0xd3;
			put(o, h, 1);
		}
		h[0] = 0x59;
		h[1] = p->slen >> 8;
		h[2] = p->slen;
		put(o, h, 3);
		put(o, p->s, p->slen);
		break;
	}
}

static int
cmd_mtfw(int argc, char **argv)
{
	size_t len, i = 0, n, payload = 0, plen = 0;
	uint8_t *b;
	struct pnode *top, *tp = NULL;
	struct buf blob = { 0 }, out = { 0 };
	char *tpkey = NULL;
	int item = 0;

	if (argc != 3)
		errx(2, "usage: eclipsefw mtfw IM4P OUT");
	b = slurp(argv[1], &len);
	/*
	 * IM4P SEQUENCE { "IM4P", type, description, payload }, as in the
	 * restore image, or IMG4 SEQUENCE { "IMG4", IM4P, [0] IM4M }, the
	 * personalized copy macOS keeps in Preboot (.../firmware/FUD).
	 */
	der(b, len, &i, &n);
	{
		size_t j = i, m;

		der(b, len, &j, &m);
		if (m == 4 && memcmp(b + j, "IMG4", 4) == 0) {
			i = j + m;
			der(b, len, &i, &n);	/* the IM4P SEQUENCE */
		}
	}
	while (i < len && item < 4) {
		size_t j = i;
		der(b, len, &j, &n);
		if (item == 0 && (n != 4 || memcmp(b + j, "IM4P", 4) != 0))
			errx(1, "%s: not an IM4P", argv[1]);
		if (item == 1 && (n != 4 || memcmp(b + j, "mtfw", 4) != 0))
			errx(1, "%s: not multitouch firmware (mtfw)", argv[1]);
		if (item == 3) {
			payload = j;
			plen = n;
		}
		i = j + n;
		item++;
	}
	if (item < 4)
		errx(1, "%s: no payload", argv[1]);
	while (plen > 0 && b[payload + plen - 1] == 0)
		plen--;

	xp = (const char *)b + payload;
	xend = xp + plen;
	top = pconv(xparse());
	if (top->type != P_DICT)
		errx(1, "%s: the plist is not a dict", argv[1]);
	for (int k = 0; k < top->n; k++) {
		if (strncmp(top->keys[k], "C1FD", 4) == 0) {
			if (tp != NULL)
				errx(1, "%s: more than one trackpad (C1FD*) firmware", argv[1]);
			tp = top->v[k];
			tpkey = top->keys[k];
		}
	}
	if (tp == NULL || tp->type != P_ARRAY)
		errx(1, "%s: no trackpad (C1FD*) firmware", argv[1]);

	/* The interface number is filled in by the driver at upload. */
	for (int k = 0; k < tp->n; k++) {
		struct pnode *t = pget(tp->v[k], "Type"), *ic;

		if (t == NULL || t->type != P_STRING || strcmp(t->s, "Config") != 0)
			continue;
		ic = pget(pget(tp->v[k], "Config"), "Interface Config");
		if (ic == NULL || ic->type != P_ARRAY)
			errx(1, "%s: Config without an Interface Config", argv[1]);
		for (int j = 0; j < ic->n; j++)
			if (pget(ic->v[j], "HIDRecorder Descriptor") == NULL)
				pset_none(ic->v[j], "bInterfaceNumber");
	}
	ser(&blob, tp);
	if (iface_offset < 0)
		errx(1, "%s: no interface number", argv[1]);

	put(&out, "HIDF", 4);
	put_le32(&out, 1);
	put_le32(&out, 32);
	put_le32(&out, blob.len);
	put_le32(&out, iface_offset);
	put_zero(&out, 12);
	put(&out, blob.p, blob.len);
	spit(argv[2], out.p, out.len);
	printf("%s: %zu bytes (%s)\n", argv[2], out.len, tpkey);
	return (0);
}

/* ----------------------------------------------------------------- ipsw */

#define CATALOG "https://mesu.apple.com/assets/macos/com_apple_macOSIPSW/com_apple_macOSIPSW.xml"

/* len bytes at off of url (all of it if len is 0). */
static uint8_t *
http_get(const char *url, off_t off, size_t len, size_t *got)
{
	struct url *u;
	FILE *f;
	struct buf b = { 0 };
	uint8_t chunk[65536];
	size_t n;

	if ((u = fetchParseURL(url)) == NULL)
		errx(1, "bad URL %s", url);
	u->offset = off;
	if ((f = fetchGet(u, "")) == NULL)
		errx(1, "%s: %s", url, fetchLastErrString);
	while ((len == 0 || b.len < len) &&
	    (n = fread(chunk, 1, len == 0 || len - b.len > sizeof(chunk) ?
	    sizeof(chunk) : len - b.len, f)) > 0)
		put(&b, chunk, n);
	fclose(f);
	fetchFreeURL(u);
	if (len != 0 && b.len != len)
		errx(1, "%s: short read at %jd", url, (intmax_t)off);
	*got = b.len;
	return (b.p);
}

static char *
catalog_url(const char *model)
{
	size_t len;
	char *cat, *p, *e, key[64];

	cat = (char *)http_get(CATALOG, 0, 0, &len);
	cat = realloc(cat, len + 1);
	cat[len] = 0;
	snprintf(key, sizeof(key), "<key>%s</key>", model);
	/* The model's entry is a dict (the first mentions are lists). */
	for (p = cat; (p = strstr(p, key)) != NULL; p += strlen(key)) {
		char *q = p + strlen(key);
		while (isspace((unsigned char)*q))
			q++;
		if (strncmp(q, "<dict>", 6) == 0)
			break;
	}
	if (p == NULL || (p = strstr(p, "<key>FirmwareURL</key>")) == NULL ||
	    (p = strstr(p, "<string>")) == NULL || (e = strstr(p, "</string>")) == NULL)
		errx(1, "no restore image for %s in Apple's catalog", model);
	p += strlen("<string>");
	*e = 0;
	return (strdup(p));
}

static int
cmd_ipsw(int argc, char **argv)
{
	struct url_stat st;
	const char *url;
	uint8_t *t, *cd, *lh, *data, *out = NULL;
	size_t got, tlen, cdlen = 0, namelen;
	uint64_t cdoff = 0, size, coff = 0, csize = 0, usize = 0;
	int method = -1;

	if (argc != 4)
		errx(2, "usage: eclipsefw ipsw MODEL MEMBER OUT");
	url = getenv("ECLIPSE_IPSW_URL");
	if (url == NULL || *url == 0)
		url = catalog_url(argv[1]);
	printf("restore image: %s\n", url);
	if (fetchStatURL(url, &st, "") != 0 || st.size <= 0)
		errx(1, "%s: %s", url, fetchLastErrString);
	size = st.size;

	/* The end of central directory record, and zip64's. */
	tlen = size < 65536 + 22 ? size : 65536 + 22;
	t = http_get(url, size - tlen, tlen, &got);
	for (size_t i = tlen - 22 + 1; i-- > 0;) {
		if (le32(t + i) != 0x06054b50)
			continue;
		cdlen = le32(t + i + 12);
		cdoff = le32(t + i + 16);
		if (cdoff == 0xffffffff || cdlen == 0xffffffff) {
			uint8_t *z;
			uint64_t zoff;

			if (i < 20 || le32(t + i - 20) != 0x07064b50)
				errx(1, "zip64 without its locator");
			zoff = le64(t + i - 20 + 8);
			z = http_get(url, zoff, 56, &got);
			if (le32(z) != 0x06064b50)
				errx(1, "bad zip64 record");
			cdlen = le64(z + 40);
			cdoff = le64(z + 48);
			free(z);
		}
		break;
	}
	free(t);
	if (cdlen == 0 || cdlen > 64 << 20)
		errx(1, "%s: no central directory", url);

	cd = http_get(url, cdoff, cdlen, &got);
	namelen = strlen(argv[2]);
	for (size_t i = 0; i + 46 <= cdlen;) {
		uint16_t nl = le16(cd + i + 28), xl = le16(cd + i + 30), cl = le16(cd + i + 32);

		if (le32(cd + i) != 0x02014b50)
			errx(1, "bad central directory");
		if (nl == namelen && memcmp(cd + i + 46, argv[2], nl) == 0) {
			const uint8_t *x = cd + i + 46 + nl, *xe = x + xl;

			method = le16(cd + i + 10);
			csize = le32(cd + i + 20);
			usize = le32(cd + i + 24);
			coff = le32(cd + i + 42);
			while (x + 4 <= xe) {
				uint16_t id = le16(x), sz = le16(x + 2);
				const uint8_t *f = x + 4;

				if (id == 1) {
					if (usize == 0xffffffff) {
						usize = le64(f);
						f += 8;
					}
					if (csize == 0xffffffff) {
						csize = le64(f);
						f += 8;
					}
					if (coff == 0xffffffff)
						coff = le64(f);
				}
				x += 4 + sz;
			}
			break;
		}
		i += 46 + nl + xl + cl;
	}
	free(cd);
	if (method < 0)
		errx(1, "%s is not in the restore image", argv[2]);
	if (usize > 64 << 20 || csize > 64 << 20)
		errx(1, "%s: too large", argv[2]);

	lh = http_get(url, coff, 30, &got);
	if (le32(lh) != 0x04034b50)
		errx(1, "bad local header");
	data = http_get(url, coff + 30 + le16(lh + 26) + le16(lh + 28), csize, &got);
	if (method == 0) {
		out = data;
	} else if (method == 8) {
		z_stream z = { 0 };

		out = malloc(usize ? usize : 1);
		if (inflateInit2(&z, -15) != Z_OK)
			errx(1, "inflateInit2");
		z.next_in = data;
		z.avail_in = csize;
		z.next_out = out;
		z.avail_out = usize;
		if (inflate(&z, Z_FINISH) != Z_STREAM_END || z.total_out != usize)
			errx(1, "%s: inflate failed", argv[2]);
		inflateEnd(&z);
	} else
		errx(1, "%s: compression method %d", argv[2], method);
	if (crc32(0, out, usize) != le32(lh + 14) && le32(lh + 14) != 0)
		errx(1, "%s: CRC mismatch", argv[2]);
	spit(argv[3], out, usize);
	printf("%s: %ju bytes\n", argv[3], (uintmax_t)usize);
	return (0);
}

/* ------------------------------------------------------------------ pmk */

static int
cmd_pmk(int argc, char **argv)
{
	char pass[256];
	uint8_t key[32];
	size_t len;

	if (argc != 2)
		errx(2, "usage: eclipsefw pmk SSID < passphrase");
	if (fgets(pass, sizeof(pass), stdin) == NULL)
		errx(1, "no passphrase");
	len = strcspn(pass, "\n");
	pass[len] = 0;
	if (len < 8 || len > 63)
		errx(1, "a WPA2 passphrase has 8 to 63 characters");
	if (PKCS5_PBKDF2_HMAC_SHA1(pass, len, (const unsigned char *)argv[1],
	    strlen(argv[1]), 4096, sizeof(key), key) != 1)
		errx(1, "PBKDF2 failed");
	explicit_bzero(pass, sizeof(pass));
	for (size_t i = 0; i < sizeof(key); i++)
		printf("%02x", key[i]);
	printf("\n");
	return (0);
}

int
main(int argc, char **argv)
{
	if (argc < 2)
		goto usage;
	if (strcmp(argv[1], "n1") == 0)
		return (cmd_n1(argc - 1, argv + 1));
	if (strcmp(argv[1], "setfile") == 0)
		return (cmd_setfile(argc - 1, argv + 1));
	if (strcmp(argv[1], "mtfw") == 0)
		return (cmd_mtfw(argc - 1, argv + 1));
	if (strcmp(argv[1], "ipsw") == 0)
		return (cmd_ipsw(argc - 1, argv + 1));
	if (strcmp(argv[1], "pmk") == 0)
		return (cmd_pmk(argc - 1, argv + 1));
usage:
	fprintf(stderr, "usage: eclipsefw n1|setfile|mtfw|ipsw|pmk ...\n");
	return (2);
}
