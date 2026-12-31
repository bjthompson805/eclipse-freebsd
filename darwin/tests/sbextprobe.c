/*
 * Issues Sandbox extensions as macOS's daemons do and prints what
 * libsandbox gives back.  tccd issues the generic ones, which have no value
 * (com.apple.tcc.kTCCServicePhotos), and refuses the client without a token.
 *
 * Build: sh darwin/tests/semtest.sh sbextprobe; run it in the Apple jail.
 */
#include <dlfcn.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define	CLASS	"com.apple.tcc.kTCCServicePhotos"

typedef struct {
	uint32_t val[8];
} token_t;

extern int task_info(uint32_t, uint32_t, void *, uint32_t *);
extern uint32_t mach_task_self_;

static void
show(const char *what, const char *tok)
{

	if (tok == NULL)
		printf("%-28s NULL, errno %d (%s)\n", what, errno,
		    strerror(errno));
	else
		printf("%-28s %s\n", what, tok);
}

int
main(void)
{
	char *(*generic)(const char *, uint32_t);
	char *(*generic_pid)(const char *, uint32_t, pid_t);
	char *(*generic_tok)(const char *, uint32_t, token_t);
	char *(*file)(const char *, const char *, uint32_t);
	int64_t (*consume)(const char *);
	token_t me;
	uint32_t n = 8;
	char *t;

	generic = dlsym(RTLD_DEFAULT, "sandbox_extension_issue_generic");
	generic_pid = dlsym(RTLD_DEFAULT,
	    "sandbox_extension_issue_generic_to_process_by_pid");
	generic_tok = dlsym(RTLD_DEFAULT,
	    "sandbox_extension_issue_generic_to_process");
	file = dlsym(RTLD_DEFAULT, "sandbox_extension_issue_file");
	consume = dlsym(RTLD_DEFAULT, "sandbox_extension_consume");

	memset(&me, 0, sizeof(me));
	if (task_info(mach_task_self_, 15 /* TASK_AUDIT_TOKEN */, &me, &n) != 0)
		printf("no audit token\n");

	errno = 0;
	if (file != NULL)
		show("file", file("com.apple.app-sandbox.read", "/etc", 0));
	errno = 0;
	if (generic != NULL) {
		show("generic", t = generic(CLASS, 0));
		if (t != NULL && consume != NULL)
			printf("%-28s %lld\n", "consume",
			    (long long)consume(t));
	}
	errno = 0;
	if (generic_pid != NULL)
		show("generic_to_process_by_pid", generic_pid(CLASS, 0,
		    getpid()));
	else
		printf("no generic_to_process_by_pid\n");
	errno = 0;
	if (generic_tok != NULL)
		show("generic_to_process", generic_tok(CLASS, 0, me));
	else
		printf("no generic_to_process\n");
	return (0);
}
