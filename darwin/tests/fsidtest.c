/*
 * fsidtest: a volume's fsid as Darwin shows it.  statfs, fstatfs and
 * getfsstat give the same f_fsid, not zero, and its first word is st_dev
 * and getattrlist's DEVID; FSID is all of it.  FreeBSD clears f_fsid in a
 * jail with enforce_statfs 2 (the default); darwin.ko fills it in again,
 * as CarbonCore needs (fsidjail.sh runs this in such a jail).
 */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

static int passed, failed;

static void
expect(int ok, const char *what)
{
	printf("%s: %s\n", ok ? "ok" : "FAIL", what);
	if (ok)
		passed++;
	else
		failed++;
}

int
main(int argc, char **argv)
{
	struct attrlist al;
	struct {
		uint32_t len;
		dev_t devid;
		fsid_t fsid;
	} __attribute__((packed)) ab;
	struct statfs sf, fsf, *list;
	struct stat st;
	char msg[160];
	int fd, i, n, found;
	const char *where = argc > 1 ? argv[1] : "unjailed";

	printf("fsidtest (%s)\n", where);
	expect(statfs("/", &sf) == 0, "statfs(\"/\")");
	snprintf(msg, sizeof(msg), "statfs: f_fsid is not 0 (%#x, %#x)",
	    sf.f_fsid.val[0], sf.f_fsid.val[1]);
	expect(sf.f_fsid.val[0] != 0 || sf.f_fsid.val[1] != 0, msg);
	expect(stat("/", &st) == 0 && st.st_dev == sf.f_fsid.val[0],
	    "st_dev is f_fsid[0]");

	fd = open("/", O_RDONLY);
	expect(fd >= 0 && fstatfs(fd, &fsf) == 0 &&
	    memcmp(&fsf.f_fsid, &sf.f_fsid, sizeof(sf.f_fsid)) == 0,
	    "fstatfs: the same f_fsid");
	close(fd);

	n = getfsstat(NULL, 0, MNT_NOWAIT);
	list = calloc(n + 1, sizeof(*list));
	n = getfsstat(list, (n + 1) * sizeof(*list), MNT_NOWAIT);
	for (i = 0, found = 0; i < n; i++)
		if (strcmp(list[i].f_mntonname, "/") == 0)
			found = memcmp(&list[i].f_fsid, &sf.f_fsid,
			    sizeof(sf.f_fsid)) == 0 ? 1 : -1;
	snprintf(msg, sizeof(msg), "getfsstat: \"/\" has the same f_fsid "
	    "(%d mounts)", n);
	expect(found == 1, msg);
	free(list);

	memset(&al, 0, sizeof(al));
	al.bitmapcount = ATTR_BIT_MAP_COUNT;
	al.commonattr = ATTR_CMN_DEVID | ATTR_CMN_FSID;
	expect(getattrlist("/", &al, &ab, sizeof(ab), 0) == 0 &&
	    ab.devid == sf.f_fsid.val[0] &&
	    memcmp(&ab.fsid, &sf.f_fsid, sizeof(sf.f_fsid)) == 0,
	    "getattrlist: DEVID and FSID agree");

	printf("fsidtest: %d/%d passed\n", passed, passed + failed);
	return (failed != 0);
}
