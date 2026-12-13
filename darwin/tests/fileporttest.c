/*
 * fileporttest: fileport_makeport (430) and fileport_makefd (431), as
 * libxpc and launchd use them.  A pipe's write end becomes a fileport,
 * comes back as a new close-on-exec descriptor, directly and after
 * traveling in a Mach message; a non-file port and unsendable files are
 * refused; and once every right and descriptor is gone, the reader sees
 * EOF, so the port gave its file reference back.
 */
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <stdio.h>
#include <string.h>
#include <sys/event.h>
#include <sys/wait.h>
#include <unistd.h>

#pragma clang diagnostic ignored "-Wdeprecated-declarations"	/* syscall */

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

static int
makeport(int fd, mach_port_t *namep)
{

	return (syscall(430, fd, namep) == 0 ? 0 : errno);
}

static int
makefd(mach_port_t name)
{

	return (syscall(431, name));
}

/* Send a send right to name through a new port, and receive it back. */
static mach_port_t
travel(mach_port_t name)
{
	mach_port_t q;
	struct {
		mach_msg_header_t h;
		mach_msg_body_t b;
		mach_msg_port_descriptor_t p;
	} sm;
	struct {
		mach_msg_header_t h;
		mach_msg_body_t b;
		mach_msg_port_descriptor_t p;
		mach_msg_trailer_t t;
	} rm;

	mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &q);
	mach_port_insert_right(mach_task_self(), q, q,
	    MACH_MSG_TYPE_MAKE_SEND);
	memset(&sm, 0, sizeof(sm));
	sm.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0) |
	    MACH_MSGH_BITS_COMPLEX;
	sm.h.msgh_size = sizeof(sm);
	sm.h.msgh_remote_port = q;
	sm.b.msgh_descriptor_count = 1;
	sm.p.name = name;
	sm.p.disposition = MACH_MSG_TYPE_MOVE_SEND;
	sm.p.type = MACH_MSG_PORT_DESCRIPTOR;
	memset(&rm, 0, sizeof(rm));
	if (mach_msg(&sm.h, MACH_SEND_MSG, sizeof(sm), 0, MACH_PORT_NULL, 0,
	    MACH_PORT_NULL) != 0 ||
	    mach_msg(&rm.h, MACH_RCV_MSG, 0, sizeof(rm), q, 0,
	    MACH_PORT_NULL) != 0)
		return (MACH_PORT_NULL);
	mach_port_mod_refs(mach_task_self(), q, MACH_PORT_RIGHT_RECEIVE, -1);
	mach_port_deallocate(mach_task_self(), q);
	return (rm.p.name);
}

int
main(void)
{
	mach_port_t name = MACH_PORT_NULL, name2, plain;
	char buf[16];
	int p[2], fd, fd2, kq;
	ssize_t n;

	pipe(p);
	expect(makeport(p[1], &name) == 0 && MACH_PORT_VALID(name),
	    "makeport of a pipe's write end");
	fd = makefd(name);
	expect(fd >= 0 && (fcntl(fd, F_GETFD) & FD_CLOEXEC) != 0,
	    "makefd: a new close-on-exec descriptor");
	expect(write(fd, "one", 3) == 3 && read(p[0], buf, 3) == 3 &&
	    memcmp(buf, "one", 3) == 0, "it writes into the same pipe");

	name2 = travel(name);
	expect(MACH_PORT_VALID(name2), "the fileport travels in a message");
	fd2 = makefd(name2);
	expect(fd2 >= 0 && write(fd2, "two", 3) == 3 &&
	    read(p[0], buf, 3) == 3 && memcmp(buf, "two", 3) == 0,
	    "and still makes a descriptor for the pipe");

	mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &plain);
	mach_port_insert_right(mach_task_self(), plain, plain,
	    MACH_MSG_TYPE_MAKE_SEND);
	errno = 0;
	expect(makefd(plain) == -1 && errno == EINVAL,
	    "makefd of a plain port: EINVAL");
	errno = 0;
	expect(makefd(0x12345) == -1 && errno == EINVAL,
	    "makefd of no such name: EINVAL");
	expect(makeport(9999, &name) == EBADF, "makeport of no descriptor: "
	    "EBADF");
	kq = kqueue();
	expect(makeport(kq, &name) == EINVAL, "makeport of a kqueue: EINVAL");

	/* everything holding the write end goes: the reader sees EOF */
	mach_port_deallocate(mach_task_self(), name2);
	close(fd);
	close(fd2);
	close(p[1]);
	usleep(100000);		/* the no-senders notification */
	n = read(p[0], buf, sizeof(buf));
	expect(n == 0, "all gone: the reader sees EOF");
	close(p[0]);

	/*
	 * A fileport in a message that is never received: destroying the
	 * port destroys the message, and its send right with it.
	 */
	{
		mach_port_t q;
		struct {
			mach_msg_header_t h;
			mach_msg_body_t b;
			mach_msg_port_descriptor_t p;
		} sm;

		pipe(p);
		makeport(p[1], &name);
		close(p[1]);
		mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &q);
		mach_port_insert_right(mach_task_self(), q, q,
		    MACH_MSG_TYPE_MAKE_SEND);
		memset(&sm, 0, sizeof(sm));
		sm.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0) |
		    MACH_MSGH_BITS_COMPLEX;
		sm.h.msgh_size = sizeof(sm);
		sm.h.msgh_remote_port = q;
		sm.b.msgh_descriptor_count = 1;
		sm.p.name = name;
		sm.p.disposition = MACH_MSG_TYPE_MOVE_SEND;
		sm.p.type = MACH_MSG_PORT_DESCRIPTOR;
		expect(mach_msg(&sm.h, MACH_SEND_MSG, sizeof(sm), 0,
		    MACH_PORT_NULL, 0, MACH_PORT_NULL) == 0,
		    "a fileport sent, never received");
		mach_port_mod_refs(mach_task_self(), q, MACH_PORT_RIGHT_RECEIVE,
		    -1);
		mach_port_deallocate(mach_task_self(), q);
		usleep(100000);
		n = read(p[0], buf, sizeof(buf));
		expect(n == 0, "its port destroyed: the reader sees EOF");
		close(p[0]);
	}

	/* A fileport its process still holds when it exits. */
	{
		pid_t pid;
		int st;

		pipe(p);
		if ((pid = fork()) == 0) {
			mach_port_t mine;

			makeport(p[1], &mine);
			close(p[1]);
			close(p[0]);
			_exit(MACH_PORT_VALID(mine) ? 0 : 1);
		}
		close(p[1]);
		waitpid(pid, &st, 0);
		usleep(100000);
		n = read(p[0], buf, sizeof(buf));
		expect(WIFEXITED(st) && WEXITSTATUS(st) == 0 && n == 0,
		    "held by a process that exits: the reader sees EOF");
		close(p[0]);
	}

	printf("fileporttest: %d/%d passed\n", passed, passed + failed);
	return (failed != 0);
}
