/*
 * bsprobe: the bootstrap port a Darwin program gets, and lookups of the
 * services named on the command line (default com.apple.trustd).
 */
#include <mach/mach.h>
#include <servers/bootstrap.h>
#include <stdio.h>

int
main(int argc, char **argv)
{
	mach_port_t bp = MACH_PORT_NULL, sp;
	kern_return_t kr;
	int i;

	kr = task_get_special_port(mach_task_self(), TASK_BOOTSTRAP_PORT, &bp);
	printf("bootstrap port 0x%x (kr 0x%x), global bootstrap_port 0x%x\n",
	    bp, kr, bootstrap_port);
	for (i = 1; i < argc || i == 1; i++) {
		const char *name = argc > 1 ? argv[i] : "com.apple.trustd";

		sp = MACH_PORT_NULL;
		kr = bootstrap_look_up(bootstrap_port, name, &sp);
		printf("bootstrap_look_up(%s): 0x%x %s, port 0x%x\n", name, kr,
		    bootstrap_strerror(kr), sp);
	}
	return (0);
}
