/*
 * darwintest: a freestanding arm64 macOS program (no libSystem) for darwin.ko.
 * Checks the initial registers/stack (main's argc, argv, envp, apple), BSD
 * calls and Mach traps through `svc #0x80`, and the error convention.
 *
 * Build (on FreeBSD): see build.sh. Run with compat.darwin.nodyld=1.
 */
typedef unsigned long u64;
typedef long i64;

static i64 err;			/* errno of the last failed call */

static i64
sc(i64 num, u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6)
{
	register u64 x0 __asm("x0") = a0;
	register u64 x1 __asm("x1") = a1;
	register u64 x2 __asm("x2") = a2;
	register u64 x3 __asm("x3") = a3;
	register u64 x4 __asm("x4") = a4;
	register u64 x5 __asm("x5") = a5;
	register u64 x6 __asm("x6") = a6;
	register i64 x16 __asm("x16") = num;
	u64 carry;

	__asm volatile("svc #0x80\n\tcset %[c], cs"
	    : "+r"(x0), "+r"(x1), [c] "=r"(carry)
	    : "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x6), "r"(x16)
	    : "memory", "cc");
	if (carry) {
		err = (i64)x0;
		return (-1);
	}
	return ((i64)x0);
}

static u64
len(const char *s)
{
	u64 n = 0;

	while (s[n])
		n++;
	return (n);
}

static void
put(const char *s)
{
	sc(4, 1, (u64)s, len(s), 0, 0, 0, 0);
}

static void
puthex(u64 v)
{
	char b[19];
	int i;

	b[0] = '0';
	b[1] = 'x';
	for (i = 0; i < 16; i++)
		b[2 + i] = "0123456789abcdef"[(v >> (60 - 4 * i)) & 0xf];
	b[18] = 0;
	put(b);
}

static int fails;

static void
check(const char *what, int ok)
{
	put(ok ? "  ok   " : "  FAIL ");
	put(what);
	put("\n");
	if (!ok)
		fails++;
}

int
main(int argc, char **argv, char **envp, char **apple)
{
	struct {
		unsigned bits, size, remote, local, voucher;
		int id;
		char body[64];
	} msg;
	i64 pid, task, port, kr;
	int i;

	put("darwintest: hello from a Mach-O on FreeBSD\n");
	put("  argc ");
	puthex(argc);
	put("\n");
	for (i = 0; i < argc; i++) {
		put("  argv: ");
		put(argv[i]);
		put("\n");
	}
	check("envp follows argv's NULL", envp == argv + argc + 1);
	for (i = 0; apple[i] != 0; i++) {
		put("  apple: ");
		put(apple[i]);
		put("\n");
	}
	check("apple[0] is executable_path=", apple[0] != 0 &&
	    apple[0][0] == 'e' && apple[0][10] == '_');
	check("sp alignment (16)", (((u64)__builtin_frame_address(0)) & 15) == 0);

	pid = sc(20, 0, 0, 0, 0, 0, 0, 0);
	put("  getpid ");
	puthex(pid);
	put("\n");
	check("getpid > 0", pid > 0);

	/* 8 is enosys in xnu too (old creat) */
	kr = sc(8, 0, 0, 0, 0, 0, 0, 0);
	check("unassigned syscall 8 -> ENOSYS (78)", kr == -1 && err == 78);
	kr = sc(4, 1, 0, 1, 0, 0, 0, 0);
	check("write(1, NULL, 1) -> EFAULT (14)", kr == -1 && err == 14);
	kr = sc(0, 20, 0, 0, 0, 0, 0, 0);
	check("indirect syscall(SYS_getpid)", kr == pid);

	task = sc(-28, 0, 0, 0, 0, 0, 0, 0);	/* task_self_trap */
	port = sc(-26, 0, 0, 0, 0, 0, 0, 0);	/* mach_reply_port */
	put("  task_self ");
	puthex(task);
	put("  reply port ");
	puthex(port);
	put("\n");
	check("task_self_trap returns a port", task != 0 && task != -1);
	check("mach_reply_port returns a port", port != 0 && port != -1);
	for (i = 0; i < (int)sizeof(msg); i++)
		((char *)&msg)[i] = 0;
	/* mach_msg_trap(msg, MACH_RCV_MSG|MACH_RCV_TIMEOUT, 0, size, port, 0, 0) */
	kr = sc(-31, (u64)&msg, 0x102, 0, sizeof(msg), port, 0, 0);
	put("  mach_msg(RCV, timeout 0) ");
	puthex(kr);
	put("\n");
	check("mach_msg -> MACH_RCV_TIMED_OUT", kr == 0x10004003);

	put(fails ? "darwintest: FAILED\n" : "darwintest: all passed\n");
	sc(1, fails, 0, 0, 0, 0, 0, 0);		/* exit */
	return (0);
}
