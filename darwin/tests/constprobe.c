/*
 * A table of constants and structure sizes/offsets as the headers this is
 * compiled against define them, left in the object's read-only data:
 * compiled once for Darwin (SDK) and once for FreeBSD, constprobe.sh reads
 * both tables back and compares them, so nothing has to run under Darwin.
 * The headers and names come from constprobe.sh (constprobe.inc, .list).
 */
#include <stddef.h>
#include "constprobe.inc"

struct ent {
	char		name[40];
	unsigned long	val;
};

#define	E(x)		{ #x, (unsigned long)(x) },
#define	SZ(t)		{ "sizeof " #t, sizeof(t) },
#define	OFF(t, m)	{ #t "." #m, offsetof(t, m) },

const struct ent constprobe_tab[] = {
#include "constprobe.list"
	{ "", 0 }
};
