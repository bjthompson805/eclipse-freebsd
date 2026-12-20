/*
 * notifyprobe [NAME...]: notify_register_check and notify_get_state for each
 * NAME (by default the login session's state,
 * user.uid.<uid>.com.apple.system.sessionagent.sessionstate, which
 * WindowManager reads at login: "notify_get_state(30): 1000000", and then
 * no Spaces reach the Dock).  Build: sh semtest.sh notifyprobe; run in the
 * Apple jail as the user, in the session (launchctl asuser).
 */
#include <dispatch/dispatch.h>
#include <notify.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

static void
probe(const char *name)
{
	uint64_t state = 0;
	uint32_t r;
	int tok = -1, check = 0;

	r = notify_register_check(name, &tok);
	printf("%s: register_check %u token %d", name, r, tok);
	if (r == NOTIFY_STATUS_OK) {
		r = notify_check(tok, &check);
		printf(", check %u (%d)", r, check);
		r = notify_get_state(tok, &state);
		printf(", get_state %u state %#llx", r,
		    (unsigned long long)state);
		notify_cancel(tok);
	}
	printf("\n");
}

/*
 * notify_register_dispatch registers without learning the name's id, so
 * the first notify_get_state goes to notifyd as _notify_server_get_state_3
 * (token in, id and state out) rather than _2.
 */
static void
probe_dispatch(const char *name)
{
	uint64_t state = 0;
	uint32_t r;
	int tok = -1;

	r = notify_register_dispatch(name, &tok,
	    dispatch_get_global_queue(0, 0), ^(int t) { (void)t; });
	printf("%s: register_dispatch %u token %d", name, r, tok);
	if (r == NOTIFY_STATUS_OK) {
		r = notify_get_state(tok, &state);
		printf(", get_state %u state %#llx", r,
		    (unsigned long long)state);
		r = notify_get_state(tok, &state);
		printf(", again %u state %#llx", r,
		    (unsigned long long)state);
		notify_cancel(tok);
	}
	printf("\n");
}

int
main(int argc, char **argv)
{
	char name[128];
	int i;

	if (argc > 1) {
		for (i = 1; i < argc; i++) {
			probe_dispatch(argv[i]);	/* first: no id known */
			probe(argv[i]);
		}
		return (0);
	}
	snprintf(name, sizeof(name),
	    "user.uid.%u.com.apple.system.sessionagent.sessionstate", getuid());
	probe_dispatch(name);	/* first: no id known */
	probe(name);
	probe("com.apple.system.loginwindow.desktopUp");
	probe("com.apple.system.timezone");
	return (0);
}
