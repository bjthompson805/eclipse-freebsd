/*
 * /dev/fsevents under darwin.ko (darwin_fsevents.c): opening it needs
 * root; FSEVENTS_CLONE makes a watcher; the watcher's ioctls; no events
 * yet (a non-blocking read is EAGAIN, kevent and poll stay quiet).
 * Build: semtest.sh fseventstest.  Run: fseventstest (as root for all of
 * it; as a user, only the refusal).
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/event.h>
#include <sys/ioctl.h>

/* SDK sys/fsevents.h */
typedef struct {
	int8_t	*event_list;
	int32_t	num_events;
	int32_t	event_queue_depth;
	int32_t	*fd;
} clone_args;
#pragma pack(push, 4)
typedef struct {
	uint32_t num_devices;
	dev_t	*devices;
} dev_filter_args;
#pragma pack(pop)
#define	FSEVENTS_CLONE			_IOW('s', 1, clone_args)
#define	FSEVENTS_DEVICE_FILTER		_IOW('s', 100, dev_filter_args)
#define	FSEVENTS_WANT_COMPACT_EVENTS	_IO('s', 101)
#define	FSEVENTS_WANT_EXTENDED_INFO	_IO('s', 102)
#define	FSEVENTS_GET_CURRENT_ID		_IOR('s', 103, uint64_t)
#define	FSEVENTS_UNMOUNT_PENDING_ACK	_IOW('s', 104, dev_t)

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
main(void)
{
	int8_t events[12];
	clone_args ca;
	dev_filter_args df;
	dev_t devs[2] = { 1, 2 };
	struct kevent kev;
	struct timespec zero = { 0, 0 };
	struct pollfd pfd;
	uint64_t id = 99;
	char buf[64];
	int dev, w = -1, kq, nb = 1, n;

	dev = open("/dev/fsevents", O_RDONLY);
	if (geteuid() != 0) {
		CHECK(dev == -1 && errno == EPERM,
		    "a user can't open /dev/fsevents (%d)", errno);
		printf("%d/%d checks passed\n", checks - fails, checks);
		return (fails != 0);
	}
	CHECK(dev >= 0, "root opens /dev/fsevents (%d)", errno);

	memset(events, 1, sizeof(events));	/* FSE_REPORT for each type */
	memset(&ca, 0, sizeof(ca));
	ca.event_list = events;
	ca.num_events = 0;
	ca.event_queue_depth = 1024;
	ca.fd = &w;
	errno = 0;
	CHECK(ioctl(dev, FSEVENTS_CLONE, &ca) == -1 && errno == EINVAL,
	    "FSEVENTS_CLONE with no event types -> EINVAL (%d)", errno);
	ca.num_events = sizeof(events);
	CHECK(ioctl(dev, FSEVENTS_CLONE, &ca) == 0 && w > dev,
	    "FSEVENTS_CLONE: watcher fd %d (%d)", w, errno);

	CHECK(ioctl(w, FSEVENTS_WANT_COMPACT_EVENTS) == 0 &&
	    ioctl(w, FSEVENTS_WANT_EXTENDED_INFO) == 0,
	    "WANT_COMPACT_EVENTS, WANT_EXTENDED_INFO (%d)", errno);
	CHECK(ioctl(w, FSEVENTS_GET_CURRENT_ID, &id) == 0 && id == 0,
	    "GET_CURRENT_ID: %llu (%d)", (unsigned long long)id, errno);
	df.num_devices = 2;
	df.devices = devs;
	CHECK(ioctl(w, FSEVENTS_DEVICE_FILTER, &df) == 0,
	    "DEVICE_FILTER of 2 (%d)", errno);
	df.num_devices = 257;
	errno = 0;
	CHECK(ioctl(w, FSEVENTS_DEVICE_FILTER, &df) == -1 && errno == EINVAL,
	    "DEVICE_FILTER of 257 -> EINVAL (%d)", errno);
	errno = 0;
	CHECK(ioctl(w, FSEVENTS_UNMOUNT_PENDING_ACK, &devs[0]) == -1 &&
	    errno == EINVAL, "UNMOUNT_PENDING_ACK, none pending -> EINVAL (%d)",
	    errno);

	n = ioctl(w, FIONBIO, &nb);
	errno = 0;
	CHECK(n == 0 && read(w, buf, sizeof(buf)) == -1 && errno == EAGAIN,
	    "non-blocking read: no events (%d)", errno);
	errno = 0;
	CHECK(write(w, buf, 1) == -1 && errno == EIO, "write -> EIO (%d)",
	    errno);
	pfd.fd = w;
	pfd.events = POLLIN;
	pfd.revents = 0;
	CHECK(poll(&pfd, 1, 0) == 0, "poll: not readable");
	kq = kqueue();
	EV_SET(&kev, w, EVFILT_READ, EV_ADD, 0, 0, NULL);
	CHECK(kevent(kq, &kev, 1, NULL, 0, NULL) == 0 &&
	    kevent(kq, NULL, 0, &kev, 1, &zero) == 0,
	    "EVFILT_READ: added, quiet (%d)", errno);
	close(kq);

	errno = 0;
	CHECK(ioctl(dev, FSEVENTS_GET_CURRENT_ID, &id) == -1 &&
	    errno == EINVAL, "the device takes only CLONE (%d)", errno);
	errno = 0;
	CHECK(read(dev, buf, sizeof(buf)) == -1 && errno == EIO,
	    "reading the device -> EIO (%d)", errno);
	close(w);
	close(dev);

	printf("%d/%d checks passed\n", checks - fails, checks);
	return (fails != 0);
}
