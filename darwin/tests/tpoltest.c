/*
 * tpoltest: thread_policy_set and thread_policy_get, as xnu: a thread
 * that set nothing is timeshare and gets the default time constraint
 * (get_default set); what is set is read back; a time constraint makes
 * the extended policy report the default, and an extended policy undoes
 * it; affinity isn't supported (arm64); bad QoS values, short counts and
 * unknown flavors are invalid. coreaudiod asks for the extended policy in
 * a loop until it gets it.
 */
#include <mach/mach.h>
#include <mach/thread_policy.h>
#include <stdio.h>
#include <string.h>

/* xnu osfmk/mach/thread_policy_private.h, not in the SDK */
#define	THREAD_QOS_POLICY	9
#define	THREAD_QOS_UTILITY	3
typedef struct {
	integer_t	qos_tier;
	integer_t	tier_importance;
} thread_qos_policy_data_t;
#define	THREAD_QOS_POLICY_COUNT	2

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
main(void)
{
	thread_act_t t = mach_thread_self();
	thread_extended_policy_data_t ext;
	thread_time_constraint_policy_data_t tc;
	thread_precedence_policy_data_t prec;
	thread_affinity_policy_data_t aff;
	thread_qos_policy_data_t qos;
	mach_msg_type_number_t n;
	boolean_t def;
	kern_return_t kr;

	/* nothing set */
	n = THREAD_EXTENDED_POLICY_COUNT;
	def = FALSE;
	ext.timeshare = 7;
	kr = thread_policy_get(t, THREAD_EXTENDED_POLICY,
	    (thread_policy_t)&ext, &n, &def);
	expect(kr == KERN_SUCCESS && ext.timeshare == TRUE && !def &&
	    n == THREAD_EXTENDED_POLICY_COUNT,
	    "extended policy of a new thread: timeshare");
	n = THREAD_TIME_CONSTRAINT_POLICY_COUNT;
	def = FALSE;
	kr = thread_policy_get(t, THREAD_TIME_CONSTRAINT_POLICY,
	    (thread_policy_t)&tc, &n, &def);
	expect(kr == KERN_SUCCESS && def && tc.period == 0 &&
	    tc.computation > 0 && tc.constraint >= tc.computation &&
	    tc.preemptible, "time constraint: the default, get_default set");
	printf("  (computation %u, constraint %u)\n", tc.computation,
	    tc.constraint);
	n = THREAD_PRECEDENCE_POLICY_COUNT;
	def = FALSE;
	prec.importance = 5;
	kr = thread_policy_get(t, THREAD_PRECEDENCE_POLICY,
	    (thread_policy_t)&prec, &n, &def);
	expect(kr == KERN_SUCCESS && prec.importance == 0,
	    "precedence: 0");

	/* set and read back */
	prec.importance = 61;
	kr = thread_policy_set(t, THREAD_PRECEDENCE_POLICY,
	    (thread_policy_t)&prec, THREAD_PRECEDENCE_POLICY_COUNT);
	expect(kr == KERN_SUCCESS, "set precedence 61 (as coreaudiod)");
	prec.importance = 0;
	n = THREAD_PRECEDENCE_POLICY_COUNT;
	def = FALSE;
	kr = thread_policy_get(t, THREAD_PRECEDENCE_POLICY,
	    (thread_policy_t)&prec, &n, &def);
	expect(kr == KERN_SUCCESS && prec.importance == 61,
	    "precedence reads back 61");
	def = TRUE;
	kr = thread_policy_get(t, THREAD_PRECEDENCE_POLICY,
	    (thread_policy_t)&prec, &n, &def);
	expect(kr == KERN_SUCCESS && prec.importance == 0,
	    "and 0 with get_default");

	/* a time constraint: realtime as xnu reports it */
	tc.period = 0;
	tc.computation = tc.constraint / 4;
	tc.preemptible = TRUE;
	kr = thread_policy_set(t, THREAD_TIME_CONSTRAINT_POLICY,
	    (thread_policy_t)&tc, THREAD_TIME_CONSTRAINT_POLICY_COUNT);
	expect(kr == KERN_SUCCESS, "set a time constraint");
	memset(&tc, 0, sizeof(tc));
	n = THREAD_TIME_CONSTRAINT_POLICY_COUNT;
	def = FALSE;
	kr = thread_policy_get(t, THREAD_TIME_CONSTRAINT_POLICY,
	    (thread_policy_t)&tc, &n, &def);
	expect(kr == KERN_SUCCESS && !def && tc.computation > 0 &&
	    tc.preemptible, "it reads back, get_default clear");
	n = THREAD_EXTENDED_POLICY_COUNT;
	def = FALSE;
	kr = thread_policy_get(t, THREAD_EXTENDED_POLICY,
	    (thread_policy_t)&ext, &n, &def);
	expect(kr == KERN_SUCCESS && def && ext.timeshare,
	    "extended policy of a realtime thread: the default");
	ext.timeshare = FALSE;
	kr = thread_policy_set(t, THREAD_EXTENDED_POLICY,
	    (thread_policy_t)&ext, THREAD_EXTENDED_POLICY_COUNT);
	n = THREAD_EXTENDED_POLICY_COUNT;
	def = FALSE;
	ext.timeshare = TRUE;
	kr |= thread_policy_get(t, THREAD_EXTENDED_POLICY,
	    (thread_policy_t)&ext, &n, &def);
	expect(kr == KERN_SUCCESS && !def && !ext.timeshare,
	    "set extended (fixed): read back, realtime undone");
	n = THREAD_TIME_CONSTRAINT_POLICY_COUNT;
	def = FALSE;
	kr = thread_policy_get(t, THREAD_TIME_CONSTRAINT_POLICY,
	    (thread_policy_t)&tc, &n, &def);
	expect(kr == KERN_SUCCESS && def, "time constraint back to default");

	/* refusals */
	tc.computation = 1;
	tc.constraint = 1;
	kr = thread_policy_set(t, THREAD_TIME_CONSTRAINT_POLICY,
	    (thread_policy_t)&tc, THREAD_TIME_CONSTRAINT_POLICY_COUNT);
	expect(kr == KERN_INVALID_ARGUMENT,
	    "a computation under 10 us: invalid");
	aff.affinity_tag = 1;
	kr = thread_policy_set(t, THREAD_AFFINITY_POLICY,
	    (thread_policy_t)&aff, THREAD_AFFINITY_POLICY_COUNT);
	expect(kr == KERN_NOT_SUPPORTED, "affinity: not supported");
	qos.qos_tier = THREAD_QOS_UTILITY;
	qos.tier_importance = 1;
	kr = thread_policy_set(t, THREAD_QOS_POLICY, (thread_policy_t)&qos,
	    THREAD_QOS_POLICY_COUNT);
	expect(kr == KERN_INVALID_ARGUMENT, "QoS importance above 0: invalid");
	qos.tier_importance = -2;
	kr = thread_policy_set(t, THREAD_QOS_POLICY, (thread_policy_t)&qos,
	    THREAD_QOS_POLICY_COUNT);
	memset(&qos, 0, sizeof(qos));
	n = THREAD_QOS_POLICY_COUNT;
	def = FALSE;
	kr |= thread_policy_get(t, THREAD_QOS_POLICY, (thread_policy_t)&qos,
	    &n, &def);
	expect(kr == KERN_SUCCESS && qos.qos_tier == THREAD_QOS_UTILITY &&
	    qos.tier_importance == -2, "QoS utility, -2: read back");
	n = 1;
	def = FALSE;
	kr = thread_policy_get(t, THREAD_TIME_CONSTRAINT_POLICY,
	    (thread_policy_t)&tc, &n, &def);
	expect(kr == KERN_INVALID_ARGUMENT, "a short count: invalid");
	n = 4;
	def = FALSE;
	kr = thread_policy_get(t, 99, (thread_policy_t)&tc, &n, &def);
	expect(kr == KERN_INVALID_ARGUMENT, "an unknown flavor: invalid");

	mach_port_deallocate(mach_task_self(), t);
	printf("tpoltest: %d/%d passed\n", passed, passed + failed);
	return (failed != 0);
}
