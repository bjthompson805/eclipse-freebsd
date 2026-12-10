#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <mach/mach_time.h>

int main(int argc, char **argv) {
	mach_timebase_info_data_t tb;
	mach_timebase_info(&tb);
	printf("hello from a dynamically linked Mach-O on FreeBSD: pid %d, argv[0] %s\n", getpid(), argv[0]);
	printf("mach_absolute_time %llu, timebase %u/%u\n", (unsigned long long)mach_absolute_time(), tb.numer, tb.denom);
	char *p = malloc(100);
	snprintf(p, 100, "malloc ok (%p)", (void *)p);
	puts(p);
	free(p);
	return 0;
}
