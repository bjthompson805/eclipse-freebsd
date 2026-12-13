/*
 * Darwin sysctl and sysctlbyname under darwin.ko: the OS identity (the
 * macOS 27 stub's, see ../identity/README.md), uname, hardware values,
 * xnu's int/quad size rule, sysctlnametomib round trips, hw.optional.arm.caps
 * against the FEAT_ flags, and refusals (unknown names, writes, short
 * buffers).  Build: semtest.sh sysctltest.
 */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/utsname.h>
#include <mach/mach_time.h>

static int fails, checks;

#define CHECK(cond, ...) do {						\
	checks++;							\
	if (cond)							\
		printf("ok   ");					\
	else {								\
		printf("FAIL ");					\
		fails++;						\
	}								\
	printf(__VA_ARGS__);						\
	printf("\n");							\
	fflush(stdout);							\
} while (0)

static const char *
str(const char *name)
{
	static char buf[8][256];
	static int n;
	char *b = buf[n++ % 8];
	size_t len = 256;

	if (sysctlbyname(name, b, &len, NULL, 0) != 0)
		snprintf(b, 256, "<errno %d>", errno);
	return (b);
}

static int64_t
num(const char *name, size_t *lenp)
{
	int64_t v = 0;
	size_t len = sizeof(v);

	if (sysctlbyname(name, &v, &len, NULL, 0) != 0)
		return (-errno);
	if (lenp != NULL)
		*lenp = len;
	return (len == 4 ? (int32_t)v : v);
}

/* xnu CAP_BIT_* (osfmk/arm/cpu_capabilities_public.h) */
static const struct { const char *name; int bit; } capbits[] = {
	{ "FEAT_FlagM", 0 }, { "FEAT_FlagM2", 1 }, { "FEAT_FHM", 2 },
	{ "FEAT_DotProd", 3 }, { "FEAT_SHA3", 4 }, { "FEAT_RDM", 5 },
	{ "FEAT_LSE", 6 }, { "FEAT_SHA256", 7 }, { "FEAT_SHA512", 8 },
	{ "FEAT_SHA1", 9 }, { "FEAT_AES", 10 }, { "FEAT_PMULL", 11 },
	{ "FEAT_SPECRES", 12 }, { "FEAT_SB", 13 }, { "FEAT_FRINTTS", 14 },
	{ "FEAT_LRCPC", 15 }, { "FEAT_LRCPC2", 16 }, { "FEAT_FCMA", 17 },
	{ "FEAT_JSCVT", 18 }, { "FEAT_PAuth", 19 }, { "FEAT_PAuth2", 20 },
	{ "FEAT_FPAC", 21 }, { "FEAT_DPB", 22 }, { "FEAT_DPB2", 23 },
	{ "FEAT_BF16", 24 }, { "FEAT_I8MM", 25 }, { "FEAT_WFxT", 26 },
	{ "FEAT_RPRES", 27 }, { "FEAT_ECV", 28 }, { "FEAT_AFP", 29 },
	{ "FEAT_LSE2", 30 }, { "FEAT_CSV2", 31 }, { "FEAT_CSV3", 32 },
	{ "FEAT_DIT", 33 }, { "FEAT_FP16", 34 }, { "FEAT_SSBS", 35 },
	{ "FEAT_BTI", 36 }, { "FEAT_SME", 40 }, { "FEAT_SME2", 41 },
	{ "FEAT_SME_F64F64", 42 }, { "FEAT_SME_I16I64", 43 },
	{ "AdvSIMD", 49 }, { "AdvSIMD_HPFPCvt", 50 }, { "FEAT_CRC32", 51 },
	{ "SME_F32F32", 52 }, { "SME_BI32I32", 53 }, { "SME_B16F32", 54 },
	{ "SME_F16F32", 55 }, { "SME_I8I32", 56 }, { "SME_I16I32", 57 },
	{ "FEAT_PACIMP", 58 }, { "FEAT_HBC", 64 }, { "FEAT_EBF16", 65 },
	{ "FEAT_SPECRES2", 66 }, { "FEAT_CSSC", 67 },
	{ "FEAT_FPACCOMBINE", 68 }, { "FP_SyncExceptions", 73 },
};

int
main(void)
{
	struct utsname u;
	struct timeval bt;
	mach_timebase_info_data_t tb;
	char host[256], name[64], buf[16];
	uint8_t caps[16];
	int mib[4], v32, i, bad;
	int64_t v;
	size_t len, mlen;

	/* The macOS 27 stub's identity */
	CHECK(strcmp(str("kern.ostype"), "Darwin") == 0, "kern.ostype %s",
	    str("kern.ostype"));
	CHECK(strcmp(str("kern.osrelease"), "27.2.0") == 0,
	    "kern.osrelease %s", str("kern.osrelease"));
	CHECK(strcmp(str("kern.osversion"), "26B131") == 0,
	    "kern.osversion %s", str("kern.osversion"));
	CHECK(strcmp(str("kern.osproductversion"), "27.2.1") == 0,
	    "kern.osproductversion %s", str("kern.osproductversion"));
	/* libtrace's boot UUID: 36 characters, upper case, the same twice */
	{
		const char *a = str("kern.bootsessionuuid");
		const char *b = str("kern.bootsessionuuid");

		CHECK(strlen(a) == 36 && a[8] == '-' && a[14] == '4' &&
		    strspn(a, "0123456789ABCDEF-") == 36 && strcmp(a, b) == 0,
		    "kern.bootsessionuuid %s", a);
	}
	CHECK(strncmp(str("kern.version"), "Darwin Kernel Version 27.2.0: ",
	    30) == 0 && strstr(str("kern.version"), "xnu-13432.41.4~25") != NULL,
	    "kern.version %s", str("kern.version"));
	CHECK(num("kern.osrevision", NULL) == 199506, "kern.osrevision %lld",
	    (long long)num("kern.osrevision", NULL));
	/* the workqueue's limits: ints, constrained below the whole */
	{
		int64_t wq = num("kern.wq_max_threads", &len);
		int64_t wqc = num("kern.wq_max_constrained_threads", NULL);

		CHECK(len == 4 && wq >= 64 && wq <= 512 && wqc > 0 && wqc <= wq,
		    "kern.wq_max_threads %lld, constrained %lld",
		    (long long)wq, (long long)wqc);
	}

	/* uname: Libc reads {1,1} {1,10} {1,2} {1,4} {6,1} */
	CHECK(uname(&u) == 0 && strcmp(u.sysname, "Darwin") == 0 &&
	    strcmp(u.release, "27.2.0") == 0 && strcmp(u.machine, "arm64") == 0,
	    "uname %s %s %s %s", u.sysname, u.nodename, u.release, u.machine);
	gethostname(host, sizeof(host));
	CHECK(host[0] != '\0' && strcmp(u.nodename, host) == 0,
	    "hostname matches nodename");

	/* Machine */
	CHECK(strcmp(str("hw.model"), "Mac17,4") == 0 &&
	    strcmp(str("hw.product"), "Mac17,4") == 0 &&
	    strcmp(str("hw.target"), "J815AP") == 0 &&
	    strcmp(str("hw.machine"), "arm64") == 0,
	    "hw.model %s product %s target %s machine %s", str("hw.model"),
	    str("hw.product"), str("hw.target"), str("hw.machine"));
	CHECK(num("hw.cputype", NULL) == 0x0100000c &&
	    num("hw.cpusubtype", NULL) == 0 &&
	    num("hw.cpufamily", NULL) == 492472296,
	    "hw.cputype %#llx cpusubtype %lld cpufamily %#llx",
	    (long long)num("hw.cputype", NULL),
	    (long long)num("hw.cpusubtype", NULL),
	    (long long)num("hw.cpufamily", NULL));
	CHECK(strcmp(str("machdep.cpu.brand_string"), "Apple M5") == 0,
	    "machdep.cpu.brand_string %s", str("machdep.cpu.brand_string"));
	CHECK(num("hw.ncpu", NULL) == sysconf(_SC_NPROCESSORS_CONF) &&
	    num("hw.ncpu", NULL) > 0, "hw.ncpu %lld = sysconf %ld",
	    (long long)num("hw.ncpu", NULL), sysconf(_SC_NPROCESSORS_CONF));
	CHECK(num("hw.pagesize", NULL) == getpagesize(),
	    "hw.pagesize %lld = getpagesize", (long long)num("hw.pagesize",
	    NULL));
	mach_timebase_info(&tb);
	v = num("hw.tbfrequency", NULL);
	CHECK(v > 0 && 1000000000ULL * tb.denom / tb.numer == (uint64_t)v,
	    "hw.tbfrequency %lld matches mach_timebase_info %u/%u",
	    (long long)v, tb.numer, tb.denom);
	CHECK(num("hw.memsize", &len) > (1LL << 30) && len == 8,
	    "hw.memsize %lld (8 bytes)", (long long)num("hw.memsize", NULL));
	CHECK(strcmp(str("hw.perflevel0.name"), "Super") == 0 &&
	    num("hw.perflevel0.logicalcpu", NULL) +
	    num("hw.perflevel1.logicalcpu", NULL) == 10,
	    "perflevels %s/%s", str("hw.perflevel0.name"),
	    str("hw.perflevel1.name"));

	/* xnu's size rule: a quad into a 4-byte buffer comes back as an int */
	v32 = 0;
	len = sizeof(v32);
	CHECK(sysctlbyname("hw.pagesize", &v32, &len, NULL, 0) == 0 &&
	    len == 4 && v32 == getpagesize(), "hw.pagesize into int: %d", v32);
	len = 0;
	CHECK(sysctlbyname("hw.pagesize", NULL, &len, NULL, 0) == 0 &&
	    len == 8, "hw.pagesize size query: %zu", len);
	mib[0] = CTL_HW;
	mib[1] = HW_PAGESIZE;
	v = 0;
	len = sizeof(v);
	CHECK(sysctl(mib, 2, &v, &len, NULL, 0) == 0 && len == 4 &&
	    (int32_t)v == getpagesize(), "{6,7} (pagesize_compat) is an int");

	/* sysctlnametomib round trips, fixed and OID_AUTO */
	mlen = 4;
	CHECK(sysctlnametomib("kern.osrelease", mib, &mlen) == 0 &&
	    mlen == 2 && mib[0] == CTL_KERN && mib[1] == KERN_OSRELEASE,
	    "nametomib kern.osrelease {%d,%d}", mib[0], mib[1]);
	mlen = 4;
	CHECK(sysctlnametomib("hw.optional.arm.FEAT_LSE", mib, &mlen) == 0,
	    "nametomib hw.optional.arm.FEAT_LSE {%d,%d}", mib[0], mib[1]);
	v32 = 0;
	len = sizeof(v32);
	CHECK(sysctl(mib, (u_int)mlen, &v32, &len, NULL, 0) == 0 && v32 == 1,
	    "read back by MIB: %d", v32);
	mlen = 4;
	CHECK(sysctlnametomib("kern.nonexistent", mib, &mlen) == -1 &&
	    errno == ENOENT, "nametomib unknown name: ENOENT");

	/* boottime: Darwin's timeval, in the past */
	mib[0] = CTL_KERN;
	mib[1] = KERN_BOOTTIME;
	len = sizeof(bt);
	CHECK(sysctl(mib, 2, &bt, &len, NULL, 0) == 0 && len == sizeof(bt) &&
	    bt.tv_sec > 1700000000 && bt.tv_sec < time(NULL),
	    "kern.boottime %ld", (long)bt.tv_sec);

	/* caps: 10 bytes, each bit as its FEAT_ flag */
	memset(caps, 0, sizeof(caps));
	len = sizeof(caps);
	CHECK(sysctlbyname("hw.optional.arm.caps", caps, &len, NULL, 0) == 0 &&
	    len == 10, "hw.optional.arm.caps: %zu bytes", len);
	bad = 0;
	for (i = 0; i < (int)(sizeof(capbits) / sizeof(capbits[0])); i++) {
		snprintf(name, sizeof(name), "hw.optional.arm.%s",
		    capbits[i].name);
		if (num(name, NULL) != ((caps[capbits[i].bit / 8] >>
		    (capbits[i].bit % 8)) & 1)) {
			printf("     %s %lld, caps bit %d\n", capbits[i].name,
			    (long long)num(name, NULL), capbits[i].bit);
			bad++;
		}
	}
	CHECK(bad == 0, "caps bits agree with the %zu FEAT_ flags",
	    sizeof(capbits) / sizeof(capbits[0]));
	CHECK(num("hw.optional.arm.FEAT_SME", NULL) == 0 &&
	    num("hw.optional.arm.FEAT_MTE", NULL) == 0 &&
	    num("hw.optional.arm.FEAT_PAuth", NULL) == 1 &&
	    num("hw.optional.neon", NULL) == 1,
	    "SME 0, MTE 0, PAuth 1, neon 1");

	/* Refusals */
	len = sizeof(buf);
	CHECK(sysctlbyname("kern.nonexistent", buf, &len, NULL, 0) == -1 &&
	    errno == ENOENT, "unknown name: ENOENT");
	len = 4;
	CHECK(sysctlbyname("kern.osrelease", buf, &len, NULL, 0) == -1 &&
	    errno == ENOMEM, "short buffer: ENOMEM");
	CHECK(sysctlbyname("kern.osrelease", NULL, NULL, "28.0.0", 7) == -1 &&
	    errno == EPERM, "write: EPERM");

	/* kern.procargs2 / kern.procargs of this process */
	{
		int pmib[3] = { CTL_KERN, KERN_PROCARGS2, getpid() };
		char pa[8192], *path, *arg0;
		size_t plen = 0, need;
		int pargc;

		CHECK(sysctl(pmib, 3, NULL, &plen, NULL, 0) == 0 && plen > 4,
		    "procargs2 size query: %zu", plen);
		need = plen;
		plen = sizeof(pa);
		CHECK(sysctl(pmib, 3, pa, &plen, NULL, 0) == 0 &&
		    plen <= need, "procargs2: %zu bytes", plen);
		memcpy(&pargc, pa, sizeof(pargc));
		path = pa + sizeof(int);
		arg0 = path + strlen(path);
		while (*arg0 == '\0' && arg0 < pa + plen)
			arg0++;
		CHECK(pargc == 1 && strstr(path, "sysctltest") != NULL &&
		    strstr(arg0, "sysctltest") != NULL,
		    "procargs2: argc %d, path %s, argv[0] %s", pargc, path, arg0);
		char saved[1024];
		strlcpy(saved, path, sizeof(saved));
		pmib[1] = KERN_PROCARGS;
		plen = sizeof(pa);
		CHECK(sysctl(pmib, 3, pa, &plen, NULL, 0) == 0 &&
		    strcmp(pa, saved) == 0, "procargs: starts with the path");
		pmib[2] = 1;	/* init: another uid */
		plen = sizeof(pa);
		CHECK(sysctl(pmib, 3, pa, &plen, NULL, 0) == -1 &&
		    errno == EINVAL, "procargs of another user's process: "
		    "EINVAL");
	}

	printf("%d/%d checks passed\n", checks - fails, checks);
	return (fails != 0);
}
