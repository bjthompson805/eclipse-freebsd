/*
 * fileidtest PATH...: a file found again by its volume and file ID, the way
 * LaunchServices and Foundation find files: for each PATH, stat's st_dev
 * and st_ino, statfs's f_fsid, getattrlist's FSID and FILEID, then
 * fsgetpath (the path for that FSID and FILEID) and openbyid_np, which must
 * find the same file again.  Build: sh semtest.sh fileidtest; run in the
 * Apple jail.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/fsgetpath.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

int openbyid_np(fsid_t *fsid, fsobj_id_t *objid, int flags);

struct ids {
	uint32_t	len;
	fsid_t		fsid;
	uint64_t	fileid;
} __attribute__((packed));

int
main(int argc, char **argv)
{
	struct attrlist al;
	struct ids ids;
	struct statfs sfs;
	struct stat sb, sb2;
	fsobj_id_t obj;
	char path[1024];
	ssize_t n;
	int bad = 0, fd, i;

	for (i = 1; i < argc; i++) {
		printf("%s\n", argv[i]);
		if (stat(argv[i], &sb) != 0 || statfs(argv[i], &sfs) != 0) {
			printf("  stat/statfs: %s\n", strerror(errno));
			bad++;
			continue;
		}
		printf("  stat: dev %#x ino %llu; statfs: fsid %#x:%#x %s on %s\n",
		    (unsigned)sb.st_dev, (unsigned long long)sb.st_ino,
		    (unsigned)sfs.f_fsid.val[0], (unsigned)sfs.f_fsid.val[1],
		    sfs.f_fstypename, sfs.f_mntonname);
		memset(&al, 0, sizeof(al));
		al.bitmapcount = ATTR_BIT_MAP_COUNT;
		al.commonattr = ATTR_CMN_FSID | ATTR_CMN_FILEID;
		if (getattrlist(argv[i], &al, &ids, sizeof(ids), 0) != 0) {
			printf("  getattrlist: %s\n", strerror(errno));
			bad++;
			continue;
		}
		printf("  getattrlist: fsid %#x:%#x fileid %llu\n",
		    (unsigned)ids.fsid.val[0], (unsigned)ids.fsid.val[1],
		    (unsigned long long)ids.fileid);
		{
			/* the path relative to the volume (ATTR_CMNEXT_RELPATH) */
			struct {
				uint32_t	len;
				attrreference_t	ref;
				char		buf[1024];
			} __attribute__((packed)) rp;

			memset(&al, 0, sizeof(al));
			al.bitmapcount = ATTR_BIT_MAP_COUNT;
			al.forkattr = ATTR_CMNEXT_RELPATH;
			if (getattrlist(argv[i], &al, &rp, sizeof(rp),
			    FSOPT_ATTR_CMN_EXTENDED) != 0)
				printf("  relpath: %s\n", strerror(errno));
			else
				printf("  relpath: %s\n",
				    (char *)&rp.ref + rp.ref.attr_dataoffset);
		}
		n = fsgetpath(path, sizeof(path), &ids.fsid, ids.fileid);
		if (n < 0) {
			printf("  fsgetpath: FAIL %s\n", strerror(errno));
			bad++;
		} else
			printf("  fsgetpath: %s\n", path);
		obj.fid_objno = (uint32_t)ids.fileid;
		obj.fid_generation = (uint32_t)(ids.fileid >> 32);
		fd = openbyid_np(&ids.fsid, &obj, O_RDONLY);
		if (fd < 0) {
			printf("  openbyid_np: FAIL %s\n", strerror(errno));
			bad++;
		} else {
			fstat(fd, &sb2);
			printf("  openbyid_np: %s\n", sb2.st_ino == sb.st_ino &&
			    sb2.st_dev == sb.st_dev ? "same file" : "FAIL other file");
			if (sb2.st_ino != sb.st_ino || sb2.st_dev != sb.st_dev)
				bad++;
			close(fd);
		}
	}
	return (bad != 0);
}
