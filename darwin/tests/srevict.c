/*
 * srevict: throws the resident pages of files out of memory, again and again,
 * as the page daemon would (msync(MS_INVALIDATE): every mapping of them goes,
 * in every process). A host program, for "srtest stress" (srtest.sh): the
 * dyld cache's files are its arguments.
 * Usage: srevict SECS FILE...
 */
#include <sys/param.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include <err.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#define	PART	(4UL * 1024 * 1024)

int
main(int argc, char **argv)
{
	struct { char *p; size_t len; } *f;
	struct stat sb;
	time_t end;
	unsigned long n = 0;
	size_t off;
	int fd, i, k;

	if (argc < 3)
		errx(1, "usage: srevict SECS FILE...");
	end = time(NULL) + atoi(argv[1]);
	argv += 2;
	argc -= 2;
	if ((f = calloc(argc, sizeof(*f))) == NULL)
		err(1, NULL);
	for (i = 0; i < argc; i++) {
		if ((fd = open(argv[i], O_RDONLY)) == -1 ||
		    fstat(fd, &sb) == -1)
			err(1, "%s", argv[i]);
		f[i].len = sb.st_size;
		f[i].p = mmap(NULL, f[i].len, PROT_READ, MAP_SHARED, fd, 0);
		if (f[i].p == MAP_FAILED)
			err(1, "mmap %s", argv[i]);
		close(fd);
	}
	while (time(NULL) < end) {
		i = arc4random_uniform(argc);
		off = (size_t)arc4random_uniform((f[i].len - 1) / PART + 1) *
		    PART;
		k = msync(f[i].p + off, MIN(PART, f[i].len - off),
		    MS_INVALIDATE);
		if (k == -1)
			err(1, "msync %s", argv[i]);
		n++;
		usleep(1000);
	}
	printf("srevict: %lu parts of 4 MB thrown out\n", n);
	return (0);
}
