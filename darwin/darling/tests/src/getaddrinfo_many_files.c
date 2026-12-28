// getaddrinfo() works in a process with FD_SETSIZE (1024) or more files
// open: its documentation sets no limit on them. The resolver waited for
// the reply with pselect(), so there every lookup failed at once with
// EAI_NONAME.
//
// Needs a DNS server that knows the name given (default: example.com).
#include <fcntl.h>
#include <netdb.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/socket.h>

static int lookup(const char *name)
{
	struct addrinfo hints, *res = NULL;
	int rv;

	memset(&hints, 0, sizeof(hints));
	hints.ai_socktype = SOCK_STREAM;
	rv = getaddrinfo(name, NULL, &hints, &res);
	if (rv == 0)
		freeaddrinfo(res);
	return rv;
}

int main(int argc, char **argv)
{
	const char *name = argc > 1 ? argv[1] : "example.com";
	struct rlimit rl = { FD_SETSIZE * 2, FD_SETSIZE * 2 };
	int fd, rv;

	if ((rv = lookup(name)) != 0) {
		printf("SKIP: %s: %s with few files open\n", name, gai_strerror(rv));
		return 0;
	}
	if (setrlimit(RLIMIT_NOFILE, &rl) != 0) {
		perror("setrlimit");
		return 1;
	}
	do {
		if ((fd = open("/dev/null", O_RDONLY)) < 0) {
			perror("open");
			return 1;
		}
	} while (fd < FD_SETSIZE);
	if ((rv = lookup(name)) != 0) {
		printf("FAIL: %s: %s with %d files open\n", name, gai_strerror(rv), fd + 1);
		return 1;
	}
	printf("PASS\n");
	return 0;
}
