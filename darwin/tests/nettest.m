/*
 * Darling's Security and CFNetwork under darwin.ko: SecRandomCopyBytes,
 * getaddrinfo for a numeric address and for "localhost", and an
 * NSURLSession GET from an HTTP server on 127.0.0.1:<port>.
 * Build: foundtest.sh nettest.  Run: nettest <port>
 */
#import <Foundation/Foundation.h>
#include <Security/Security.h>
#include <net/if.h>
#include <net/if_var.h>
#include <netinet/in.h>
#include <ifaddrs.h>
#include <netdb.h>
#include <stdio.h>
#include <string.h>

static int fails, checks;

#define CHECK(cond, ...) do {						\
	checks++;							\
	printf((cond) ? "ok   " : "FAIL ");				\
	if (!(cond))							\
		fails++;						\
	printf(__VA_ARGS__);						\
	printf("\n");							\
	fflush(stdout);							\
} while (0)

int
main(int argc, char **argv)
{
	@autoreleasepool {
		const char *port = argc > 1 ? argv[1] : "8765";
		uint8_t rnd[32];
		struct addrinfo hints, *ai;
		int i, nz, r;

		memset(rnd, 0, sizeof(rnd));
		r = SecRandomCopyBytes(kSecRandomDefault, sizeof(rnd), rnd);
		for (i = nz = 0; i < (int)sizeof(rnd); i++)
			nz += rnd[i] != 0;
		CHECK(r == 0 && nz > 16, "SecRandomCopyBytes (%d non-zero)", nz);

		memset(&hints, 0, sizeof(hints));
		hints.ai_socktype = SOCK_STREAM;
		r = getaddrinfo("127.0.0.1", port, &hints, &ai);
		CHECK(r == 0 && ai->ai_family == AF_INET,
		    "getaddrinfo numeric (%d)", r);
		if (r == 0)
			freeaddrinfo(ai);
		r = getaddrinfo("localhost", port, &hints, &ai);
		CHECK(r == 0, "getaddrinfo localhost (%d: %s)", r,
		    r ? gai_strerror(r) : "ok");
		if (r == 0)
			freeaddrinfo(ai);

		/* getifaddrs: sysctl NET_RT_IFLIST, lo0 as FreeBSD sets it up */
		struct ifaddrs *ifa0, *ifa;
		int link = 0, v4 = 0, v6 = 0, ll = 0;
		unsigned lo = if_nametoindex("lo0");

		r = getifaddrs(&ifa0);
		CHECK(r == 0, "getifaddrs (%d)", r == 0 ? 0 : errno);
		for (ifa = r == 0 ? ifa0 : NULL; ifa; ifa = ifa->ifa_next) {
			if (strcmp(ifa->ifa_name, "lo0") != 0 ||
			    ifa->ifa_addr == NULL)
				continue;
			if (ifa->ifa_addr->sa_family == AF_LINK) {
				struct if_data *id = ifa->ifa_data;

				link = id != NULL && id->ifi_mtu == 16384 &&
				    (ifa->ifa_flags & (IFF_UP | IFF_LOOPBACK)) ==
				    (IFF_UP | IFF_LOOPBACK);
			} else if (ifa->ifa_addr->sa_family == AF_INET) {
				struct sockaddr_in *a = (void *)ifa->ifa_addr;
				struct sockaddr_in *m = (void *)ifa->ifa_netmask;

				v4 = a->sin_addr.s_addr == htonl(0x7f000001) &&
				    m != NULL &&
				    m->sin_addr.s_addr == htonl(0xff000000);
			} else if (ifa->ifa_addr->sa_family == AF_INET6) {
				struct sockaddr_in6 *a = (void *)ifa->ifa_addr;

				if (IN6_IS_ADDR_LOOPBACK(&a->sin6_addr))
					v6 = 1;
				if (IN6_IS_ADDR_LINKLOCAL(&a->sin6_addr))
					ll = a->sin6_scope_id == lo ||
					    a->sin6_addr.s6_addr[3] == lo;
			}
		}
		if (r == 0)
			freeifaddrs(ifa0);
		CHECK(lo > 0, "if_nametoindex(lo0) = %u", lo);
		CHECK(link, "lo0 link entry: UP|LOOPBACK, if_data mtu 16384");
		CHECK(v4, "lo0 127.0.0.1 netmask 255.0.0.0");
		CHECK(v6 && ll, "lo0 ::1 and fe80::1%%lo0 (AF_INET6 = %d)",
		    AF_INET6);

		NSString *u = [NSString stringWithFormat:
		    @"http://127.0.0.1:%s/hello.txt", port];
		dispatch_semaphore_t done = dispatch_semaphore_create(0);
		__block NSInteger status = 0;
		__block NSString *body = nil;
		__block NSString *err = nil;
		NSURLSessionDataTask *t = [[NSURLSession sharedSession]
		    dataTaskWithURL: [NSURL URLWithString: u]
		    completionHandler: ^(NSData *d, NSURLResponse *resp, NSError *e) {
			status = [(NSHTTPURLResponse *)resp statusCode];
			if (d)
				body = [[NSString alloc] initWithData: d
				    encoding: NSUTF8StringEncoding];
			if (e)
				err = [e description];
			dispatch_semaphore_signal(done);
		}];
		[t resume];
		r = dispatch_semaphore_wait(done,
		    dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC));
		CHECK(r == 0 && status == 200 &&
		    [body hasPrefix: @"hello from FreeBSD"],
		    "NSURLSession GET %s: %ld %s%s", [u UTF8String], (long)status,
		    body ? [body UTF8String] : "", err ? [err UTF8String] : "");
	}
	printf("%d/%d checks passed\n", checks - fails, checks);
	return (fails != 0);
}
