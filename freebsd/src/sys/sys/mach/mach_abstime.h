/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Mach absolute time as Darwin's user space gets it, for mach.ko and
 * darwin.ko.
 *
 * On every Apple silicon Mac mach_absolute_time() counts at 24 MHz, so
 * mach_timebase_info is 125/3, and Apple's arm64 binaries rely on it:
 * Swift's concurrency runtime turns a deadline in nanoseconds into ticks
 * with a fixed "* 3 / 125" (swift_dispatchEnqueueWithDeadline).  The
 * machine's counter (CNTVCT_EL0) need not run at that rate; where it counts
 * at 1 GHz, a timebase of 1/1 put each Swift deadline 42 times too early,
 * so a Task.sleep returned at once and backupd spun in one.
 *
 * So Mach absolute time is the counter scaled to 24 MHz, whatever its own
 * rate.  User space reads the counter itself only where that is the same
 * thing (see the commpage); elsewhere it takes the mach_absolute_time trap.
 */

#ifndef _SYS_MACH_MACH_ABSTIME_H_
#define	_SYS_MACH_MACH_ABSTIME_H_

#include <machine/armreg.h>

#define	MACH_ABSTIME_HZ		24000000
#define	MACH_TIMEBASE_NUMER	125	/* nanoseconds per tick: 125/3 */
#define	MACH_TIMEBASE_DENOM	3

/* The counter's rate. */
static __inline uint64_t
mach_counter_hz(void)
{
	uint64_t freq = READ_SPECIALREG(cntfrq_el0);

	return (freq != 0 ? freq : 1000000000);
}

/* True where the counter itself is Mach absolute time. */
static __inline bool
mach_counter_is_abstime(void)
{

	return (mach_counter_hz() == MACH_ABSTIME_HZ);
}

/* mach_absolute_time() */
static __inline uint64_t
mach_abstime_now(void)
{
	uint64_t cnt, freq;

	__asm __volatile("isb; mrs %0, cntvct_el0" : "=r" (cnt));
	freq = mach_counter_hz();
	if (freq == MACH_ABSTIME_HZ)
		return (cnt);
	return ((cnt / freq) * MACH_ABSTIME_HZ +
	    (cnt % freq) * MACH_ABSTIME_HZ / freq);
}

static __inline uint64_t
mach_abstime_to_ns(uint64_t abs)
{

	return ((abs / MACH_TIMEBASE_DENOM) * MACH_TIMEBASE_NUMER +
	    (abs % MACH_TIMEBASE_DENOM) * MACH_TIMEBASE_NUMER /
	    MACH_TIMEBASE_DENOM);
}

static __inline uint64_t
mach_ns_to_abstime(uint64_t ns)
{

	return ((ns / MACH_TIMEBASE_NUMER) * MACH_TIMEBASE_DENOM +
	    (ns % MACH_TIMEBASE_NUMER) * MACH_TIMEBASE_DENOM /
	    MACH_TIMEBASE_NUMER);
}

#endif /* !_SYS_MACH_MACH_ABSTIME_H_ */
