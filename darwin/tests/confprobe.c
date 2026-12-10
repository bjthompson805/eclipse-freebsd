/*
 * confprobe: Darwin's per-user directories from confstr (MDS keeps its
 * per-user databases under _CS_DARWIN_USER_CACHE_DIR).
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int
main(void)
{
	static const struct {
		int		name;
		const char	*what;
	} n[] = {
		{ _CS_DARWIN_USER_DIR, "_CS_DARWIN_USER_DIR" },
		{ _CS_DARWIN_USER_TEMP_DIR, "_CS_DARWIN_USER_TEMP_DIR" },
		{ _CS_DARWIN_USER_CACHE_DIR, "_CS_DARWIN_USER_CACHE_DIR" },
	};
	char buf[1024];
	size_t r;
	unsigned i;

	for (i = 0; i < sizeof(n) / sizeof(n[0]); i++) {
		errno = 0;
		r = confstr(n[i].name, buf, sizeof(buf));
		printf("%s: %s (r %zu, errno %d %s)\n", n[i].what,
		    r ? buf : "-", r, errno, strerror(errno));
	}
	return (0);
}
