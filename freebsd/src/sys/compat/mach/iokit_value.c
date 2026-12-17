/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * IOKit property values (sys/mach/iokit.h): the libkern containers and
 * scalars the registry's properties and matching dictionaries are made of,
 * reference counted, and libkern's binary serialization of them
 * (libkern/c++/OSSerializeBinary.cpp), which IOKit.framework uses with an
 * IOKit server of version 20140421 or later:
 *
 *  - a signature word, 0x000000d3 ("\323\0\0" and its NUL); the indexed
 *    variant (0xd4) is read but never written;
 *  - then each object as a key word, type | length, and its payload padded
 *    to 4 bytes: a number's length is its width in bits and its payload 8
 *    bytes; a symbol's length counts its NUL, a string's doesn't; a
 *    boolean's length is its value; a dictionary's or array's length is its
 *    count, and its members follow (a dictionary's as key symbol, value);
 *  - kOSSerializeEndCollecton on the last member of a collection, and on
 *    the top object;
 *  - kOSSerializeObject | n refers back to the n-th object read (written by
 *    xnu for an object serialized twice; this writer never shares one).
 *
 * Floating point numbers (lengths 31 and 63) are read as their 64 bits.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/malloc.h>
#include <sys/refcount.h>

#include <sys/mach/mach_types.h>
#include <sys/mach/iokit.h>

static MALLOC_DEFINE(M_IOKIT_VALUE, "iokit_value", "Mach IOKit values");

#define	S_DICT		0x01000000U
#define	S_ARRAY		0x02000000U
#define	S_SET		0x03000000U
#define	S_NUMBER	0x04000000U
#define	S_SYMBOL	0x08000000U
#define	S_STRING	0x09000000U
#define	S_DATA		0x0a000000U
#define	S_BOOLEAN	0x0b000000U
#define	S_OBJECT	0x0c000000U
#define	S_TYPEMASK	0x7f000000U
#define	S_DATAMASK	0x00ffffffU
#define	S_END		0x80000000U
#define	S_SIGNATURE	0x000000d3U
#define	S_SIGNATURE_IX	0x000000d4U

#define	IOV_MAXDEPTH	64		/* nesting accepted when reading */
#define	IOV_MAXOBJS	(64 * 1024)	/* objects accepted when reading */

static struct iokit_value *
iov_alloc(int type)
{
	struct iokit_value *v;

	v = malloc(sizeof(*v), M_IOKIT_VALUE, M_WAITOK | M_ZERO);
	refcount_init(&v->refs, 1);
	v->type = type;
	return (v);
}

struct iokit_value *
iokit_value_dict(void)
{

	return (iov_alloc(IOV_DICT));
}

struct iokit_value *
iokit_value_array(void)
{

	return (iov_alloc(IOV_ARRAY));
}

static struct iokit_value *
iov_text(int type, const char *s, size_t len)
{
	struct iokit_value *v = iov_alloc(type);

	v->str = malloc(len + 1, M_IOKIT_VALUE, M_WAITOK);
	memcpy(v->str, s, len);
	v->str[len] = '\0';
	v->count = len;
	return (v);
}

struct iokit_value *
iokit_value_string(const char *s)
{

	return (iov_text(IOV_STRING, s, strlen(s)));
}

struct iokit_value *
iokit_value_symbol(const char *s)
{

	return (iov_text(IOV_SYMBOL, s, strlen(s)));
}

struct iokit_value *
iokit_value_data(const void *p, size_t len)
{
	struct iokit_value *v = iov_alloc(IOV_DATA);

	v->data = malloc(MAX(len, 1), M_IOKIT_VALUE, M_WAITOK);
	memcpy(v->data, p, len);
	v->count = len;
	return (v);
}

struct iokit_value *
iokit_value_number(uint64_t n, int bits)
{
	struct iokit_value *v = iov_alloc(IOV_NUMBER);

	if (bits < 64)
		n &= (1ULL << bits) - 1;
	v->num = n;
	v->bits = bits;
	return (v);
}

struct iokit_value *
iokit_value_bool(bool b)
{
	struct iokit_value *v = iov_alloc(IOV_BOOL);

	v->b = b;
	return (v);
}

struct iokit_value *
iokit_value_hold(struct iokit_value *v)
{

	if (v != NULL)
		refcount_acquire(&v->refs);
	return (v);
}

void
iokit_value_rele(struct iokit_value *v)
{
	uint32_t i, n;

	if (v == NULL || !refcount_release(&v->refs))
		return;
	switch (v->type) {
	case IOV_DICT:
	case IOV_ARRAY:
	case IOV_SET:
		n = v->type == IOV_DICT ? 2 * v->count : v->count;
		for (i = 0; i < n; i++)
			iokit_value_rele(v->items[i]);
		free(v->items, M_IOKIT_VALUE);
		break;
	case IOV_SYMBOL:
	case IOV_STRING:
		free(v->str, M_IOKIT_VALUE);
		break;
	case IOV_DATA:
		free(v->data, M_IOKIT_VALUE);
		break;
	}
	free(v, M_IOKIT_VALUE);
}

/* Room for n more slots in a collection's items. */
static void
iov_grow(struct iokit_value *c, uint32_t n)
{
	struct iokit_value **items;
	uint32_t need, cap;

	need = (c->type == IOV_DICT ? 2 * c->count : c->count) + n;
	if (need <= c->cap)
		return;
	cap = MAX(need, MAX(8, 2 * c->cap));
	items = malloc(cap * sizeof(*items), M_IOKIT_VALUE, M_WAITOK | M_ZERO);
	if (c->items != NULL) {
		memcpy(items, c->items, c->cap * sizeof(*items));
		free(c->items, M_IOKIT_VALUE);
	}
	c->items = items;
	c->cap = cap;
}

const char *
iokit_value_cstr(const struct iokit_value *v)
{

	return (v != NULL && (v->type == IOV_STRING || v->type == IOV_SYMBOL) ?
	    v->str : NULL);
}

static int
iov_dict_index(const struct iokit_value *d, const char *key)
{
	uint32_t i;

	for (i = 0; i < d->count; i++)
		if (strcmp(d->items[2 * i]->str, key) == 0)
			return (i);
	return (-1);
}

struct iokit_value *
iokit_value_dict_get(const struct iokit_value *d, const char *key)
{
	int i;

	if (d == NULL || d->type != IOV_DICT || (i = iov_dict_index(d, key)) < 0)
		return (NULL);
	return (d->items[2 * i + 1]);
}

/* Sets key (a symbol, taken) to v (taken), replacing an earlier value. */
static void
iov_dict_put(struct iokit_value *d, struct iokit_value *key,
    struct iokit_value *v)
{
	int i;

	if ((i = iov_dict_index(d, key->str)) >= 0) {
		iokit_value_rele(key);
		iokit_value_rele(d->items[2 * i + 1]);
		d->items[2 * i + 1] = v;
		return;
	}
	iov_grow(d, 2);
	d->items[2 * d->count] = key;
	d->items[2 * d->count + 1] = v;
	d->count++;
}

void
iokit_value_dict_set(struct iokit_value *d, const char *key,
    struct iokit_value *v)
{

	iov_dict_put(d, iokit_value_symbol(key), v);
}

/* Removes key and its value from d; false if d has no such key. */
bool
iokit_value_dict_remove(struct iokit_value *d, const char *key)
{
	int i;

	if (d == NULL || d->type != IOV_DICT || (i = iov_dict_index(d, key)) < 0)
		return (false);
	iokit_value_rele(d->items[2 * i]);
	iokit_value_rele(d->items[2 * i + 1]);
	memmove(&d->items[2 * i], &d->items[2 * i + 2],
	    (d->count - i - 1) * 2 * sizeof(d->items[0]));
	d->count--;
	return (true);
}

void
iokit_value_array_add(struct iokit_value *a, struct iokit_value *v)
{

	iov_grow(a, 1);
	a->items[a->count++] = v;
}

bool
iokit_value_equal(const struct iokit_value *a, const struct iokit_value *b)
{
	const struct iokit_value *bv;
	uint32_t i, j;

	if (a == b)
		return (true);
	if (a == NULL || b == NULL)
		return (false);
	/* a symbol and a string with the same text are equal (OSString) */
	if (iokit_value_cstr(a) != NULL && iokit_value_cstr(b) != NULL)
		return (strcmp(a->str, b->str) == 0);
	if (a->type != b->type)
		return (false);
	switch (a->type) {
	case IOV_NUMBER:
		return (a->num == b->num);
	case IOV_BOOL:
		return (a->b == b->b);
	case IOV_DATA:
		return (a->count == b->count &&
		    memcmp(a->data, b->data, a->count) == 0);
	case IOV_ARRAY:
		if (a->count != b->count)
			return (false);
		for (i = 0; i < a->count; i++)
			if (!iokit_value_equal(a->items[i], b->items[i]))
				return (false);
		return (true);
	case IOV_SET:
		if (a->count != b->count)
			return (false);
		for (i = 0; i < a->count; i++) {
			for (j = 0; j < b->count; j++)
				if (iokit_value_equal(a->items[i], b->items[j]))
					break;
			if (j == b->count)
				return (false);
		}
		return (true);
	case IOV_DICT:
		if (a->count != b->count)
			return (false);
		for (i = 0; i < a->count; i++) {
			bv = iokit_value_dict_get(b, a->items[2 * i]->str);
			if (!iokit_value_equal(a->items[2 * i + 1], bv))
				return (false);
		}
		return (true);
	}
	return (false);
}

/* ---- writing ---- */

struct iov_buf {
	char	*buf;
	size_t	len, cap;
};

static void
iob_put(struct iov_buf *b, const void *p, size_t len)
{
	size_t alen = roundup2(len, 4), cap;
	char *nbuf;

	if (b->len + alen > b->cap) {
		cap = MAX(b->len + alen, 2 * b->cap);
		nbuf = malloc(cap, M_MACH_VM, M_WAITOK | M_ZERO);
		memcpy(nbuf, b->buf, b->len);
		free(b->buf, M_MACH_VM);
		b->buf = nbuf;
		b->cap = cap;
	}
	memcpy(b->buf + b->len, p, len);
	memset(b->buf + b->len + len, 0, alen - len);
	b->len += alen;
}

static void
iob_key(struct iov_buf *b, uint32_t key, bool end)
{

	if (end)
		key |= S_END;
	iob_put(b, &key, sizeof(key));
}

static void
iov_write(struct iov_buf *b, const struct iokit_value *v, bool end)
{
	uint32_t i, n;

	switch (v->type) {
	case IOV_DICT:
		iob_key(b, S_DICT | v->count, end);
		for (i = 0; i < v->count; i++) {
			iov_write(b, v->items[2 * i], false);
			iov_write(b, v->items[2 * i + 1], i + 1 == v->count);
		}
		break;
	case IOV_ARRAY:
	case IOV_SET:
		iob_key(b, (v->type == IOV_SET ? S_SET : S_ARRAY) | v->count,
		    end);
		for (i = 0; i < v->count; i++)
			iov_write(b, v->items[i], i + 1 == v->count);
		break;
	case IOV_NUMBER:
		iob_key(b, S_NUMBER | v->bits, end);
		iob_put(b, &v->num, sizeof(v->num));
		break;
	case IOV_SYMBOL:
		n = v->count + 1;
		iob_key(b, S_SYMBOL | n, end);
		iob_put(b, v->str, n);
		break;
	case IOV_STRING:
		iob_key(b, S_STRING | v->count, end);
		iob_put(b, v->str, v->count);
		break;
	case IOV_DATA:
		iob_key(b, S_DATA | v->count, end);
		iob_put(b, v->data, v->count);
		break;
	case IOV_BOOL:
		iob_key(b, S_BOOLEAN | (v->b ? 1 : 0), end);
		break;
	}
}

int
iokit_value_serialize(const struct iokit_value *v, char **bufp, size_t *lenp)
{
	struct iov_buf b = { NULL, 0, 0 };
	uint32_t sig = S_SIGNATURE;

	iob_put(&b, &sig, sizeof(sig));
	iov_write(&b, v, true);
	*bufp = b.buf;
	*lenp = b.len;
	return (0);
}

/*
 * ---- writing XML (OSSerialize::withCapacity's form) ----
 *
 * What xnu's io_connect_method_var_output answers (its callers read it
 * with IOCFUnserialize): libkern's tags, numbers in hex with their size,
 * no ID references, and a NUL at the end, counted.
 */

static void
xob_put(struct iov_buf *b, const char *p, size_t len)
{
	size_t cap;
	char *nbuf;

	if (b->len + len > b->cap) {
		cap = MAX(b->len + len, 2 * b->cap);
		cap = MAX(cap, 256);
		nbuf = malloc(cap, M_MACH_VM, M_WAITOK | M_ZERO);
		if (b->buf != NULL)
			memcpy(nbuf, b->buf, b->len);
		free(b->buf, M_MACH_VM);
		b->buf = nbuf;
		b->cap = cap;
	}
	memcpy(b->buf + b->len, p, len);
	b->len += len;
}

static void
xob_cstr(struct iov_buf *b, const char *s)
{

	xob_put(b, s, strlen(s));
}

/* text, with OSString::serialize's escapes */
static void
xob_text(struct iov_buf *b, const char *s, size_t len)
{
	size_t i;

	for (i = 0; i < len; i++) {
		switch (s[i]) {
		case '<':
			xob_cstr(b, "&lt;");
			break;
		case '>':
			xob_cstr(b, "&gt;");
			break;
		case '&':
			xob_cstr(b, "&amp;");
			break;
		default:
			xob_put(b, &s[i], 1);
		}
	}
}

static void
xob_base64(struct iov_buf *b, const uint8_t *p, size_t len)
{
	static const char tab[] =
	    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	char q[4];
	uint32_t w;
	size_t i;

	for (i = 0; i < len; i += 3) {
		w = (uint32_t)p[i] << 16;
		if (i + 1 < len)
			w |= (uint32_t)p[i + 1] << 8;
		if (i + 2 < len)
			w |= p[i + 2];
		q[0] = tab[(w >> 18) & 63];
		q[1] = tab[(w >> 12) & 63];
		q[2] = i + 1 < len ? tab[(w >> 6) & 63] : '=';
		q[3] = i + 2 < len ? tab[w & 63] : '=';
		xob_put(b, q, 4);
	}
}

static void
xov_write(struct iov_buf *b, const struct iokit_value *v)
{
	char num[48];
	uint32_t i;

	switch (v->type) {
	case IOV_DICT:
		xob_cstr(b, "<dict>");
		for (i = 0; i < v->count; i++) {
			xob_cstr(b, "<key>");
			xob_text(b, v->items[2 * i]->str,
			    v->items[2 * i]->count);
			xob_cstr(b, "</key>");
			xov_write(b, v->items[2 * i + 1]);
		}
		xob_cstr(b, "</dict>");
		break;
	case IOV_ARRAY:
	case IOV_SET:
		xob_cstr(b, v->type == IOV_SET ? "<set>" : "<array>");
		for (i = 0; i < v->count; i++)
			xov_write(b, v->items[i]);
		xob_cstr(b, v->type == IOV_SET ? "</set>" : "</array>");
		break;
	case IOV_NUMBER:
		snprintf(num, sizeof(num), "<integer size=\"%u\">0x%jx</integer>",
		    v->bits, (uintmax_t)v->num);
		xob_cstr(b, num);
		break;
	case IOV_SYMBOL:
	case IOV_STRING:
		xob_cstr(b, "<string>");
		xob_text(b, v->str, v->count);
		xob_cstr(b, "</string>");
		break;
	case IOV_DATA:
		xob_cstr(b, "<data>");
		xob_base64(b, v->data, v->count);
		xob_cstr(b, "</data>");
		break;
	case IOV_BOOL:
		xob_cstr(b, v->b ? "<true/>" : "<false/>");
		break;
	}
}

int
iokit_value_serialize_xml(const struct iokit_value *v, char **bufp,
    size_t *lenp)
{
	struct iov_buf b = { NULL, 0, 0 };

	xov_write(&b, v);
	xob_put(&b, "", 1);
	*bufp = b.buf;
	*lenp = b.len;
	return (0);
}

/* ---- reading (OSUnserializeBinary) ---- */

struct iokit_value *
iokit_value_unserialize(const void *buf, size_t size)
{
	struct iokit_value **objs = NULL, *stack[IOV_MAXDEPTH + 1];
	struct iokit_value *parent, *result, *o, *key;
	const uint32_t *next;
	size_t pos;
	uint32_t w, len, wlen, nobjs, ocap, depth;
	bool end, ok, indexed, isref, newcoll;
	char *s;

	if (size < sizeof(uint32_t) || ((uintptr_t)buf & 3) != 0)
		return (NULL);
	next = buf;
	indexed = (*next & 0xff) == S_SIGNATURE_IX;
	if (!indexed && *next != S_SIGNATURE)
		return (NULL);
	next++;
	pos = sizeof(uint32_t);
	result = parent = key = NULL;
	nobjs = ocap = depth = 0;
	stack[0] = NULL;
	ok = true;
	while (ok) {
		if ((pos += sizeof(uint32_t)) > size)
			break;
		w = *next++;
		len = w & S_DATAMASK;
		wlen = (len + 3) / 4;
		end = (w & S_END) != 0;
		o = NULL;
		isref = newcoll = false;
		switch (w & S_TYPEMASK) {
		case S_DICT:
		case S_ARRAY:
		case S_SET:
			o = iov_alloc((w & S_TYPEMASK) == S_DICT ? IOV_DICT :
			    (w & S_TYPEMASK) == S_ARRAY ? IOV_ARRAY : IOV_SET);
			newcoll = len != 0;
			break;
		case S_OBJECT:
			if (len < nobjs) {
				o = iokit_value_hold(objs[len]);
				isref = true;
			}
			break;
		case S_NUMBER:
			if ((pos += 8) > size)
				break;
			if (len == 8 || len == 16 || len == 32 || len == 64 ||
			    len == 31 || len == 63) {
				o = iov_alloc(IOV_NUMBER);
				o->num = (uint64_t)next[1] << 32 | next[0];
				o->bits = len == 31 ? 32 : len == 63 ? 64 : len;
			}
			next += 2;
			break;
		case S_SYMBOL:
		case S_STRING:
			if ((pos += wlen * 4) > size)
				break;
			s = (char *)(uintptr_t)next;
			if ((w & S_TYPEMASK) == S_SYMBOL) {
				if (len < 1 || s[len - 1] != '\0')
					break;
				o = iov_text(IOV_SYMBOL, s, strnlen(s, len));
			} else
				o = iov_text(IOV_STRING, s, strnlen(s, len));
			next += wlen;
			break;
		case S_DATA:
			if ((pos += wlen * 4) > size)
				break;
			o = iokit_value_data(next, len);
			next += wlen;
			break;
		case S_BOOLEAN:
			o = iokit_value_bool(len != 0);
			break;
		}
		if ((ok = o != NULL) == false)
			break;
		if (indexed && (o->type == IOV_DICT || o->type ==
		    IOV_ARRAY || o->type == IOV_SET) && !isref) {
			/* the indexed format's collection length word */
			if ((pos += sizeof(uint32_t)) > size) {
				iokit_value_rele(o);
				ok = false;
				break;
			}
			next++;
		}
		if (!isref) {
			if (nobjs >= IOV_MAXOBJS) {
				iokit_value_rele(o);
				ok = false;
				break;
			}
			if (nobjs == ocap) {
				struct iokit_value **n;

				ocap = MAX(64, 2 * ocap);
				n = malloc(ocap * sizeof(*n), M_IOKIT_VALUE,
				    M_WAITOK);
				if (objs != NULL) {
					memcpy(n, objs, nobjs * sizeof(*n));
					free(objs, M_IOKIT_VALUE);
				}
				objs = n;
			}
			objs[nobjs++] = o;	/* the list's reference is o's */
			iokit_value_hold(o);
		}
		/* o has one reference for its place below */
		if (parent != NULL && parent->type == IOV_DICT) {
			if (key == NULL) {
				if (iokit_value_cstr(o) == NULL) {
					iokit_value_rele(o);
					ok = false;
					break;
				}
				key = o;
				if (key->type == IOV_STRING) {
					struct iokit_value *k;

					k = iokit_value_symbol(key->str);
					iokit_value_rele(key);
					key = k;
				}
			} else {
				iov_dict_put(parent, key, o);
				key = NULL;
			}
		} else if (parent != NULL)
			iokit_value_array_add(parent, o);
		else if (result != NULL) {
			iokit_value_rele(o);
			ok = false;
			break;
		} else
			result = o;
		if (end)
			parent = NULL;
		if (newcoll) {
			if (depth >= IOV_MAXDEPTH) {
				ok = false;
				break;
			}
			stack[++depth] = parent;
			parent = o;
			end = false;
		}
		if (end) {
			while (depth > 0) {
				parent = stack[depth--];
				if (parent != NULL)
					break;
			}
			if (parent == NULL)
				break;
			key = NULL;
		}
	}
	if (key != NULL)
		iokit_value_rele(key);
	while (nobjs > 0)
		iokit_value_rele(objs[--nobjs]);
	free(objs, M_IOKIT_VALUE);
	if (!ok) {
		iokit_value_rele(result);
		result = NULL;
	}
	return (result);
}
