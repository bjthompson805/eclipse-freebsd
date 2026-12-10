/*
 * Prints ioctl numbers, termios and statfs layouts and constants as the
 * headers it is compiled against define them: built for Darwin (SDK, run
 * under darwin.ko) and for FreeBSD, the two outputs are compared to see
 * what darwin.ko must translate.  Build: semtest.sh abiprobe (Darwin),
 * cc -o abiprobe-fbsd abiprobe.c (FreeBSD).
 */
#include <stddef.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <termios.h>

#define	V(x)	printf("%-14s %#lx\n", #x, (unsigned long)(x))
#define	O(t, m)	printf("%-24s off %3zu size %zu\n", #t "." #m, \
		    offsetof(t, m), sizeof(((t *)0)->m))

int
main(void)
{
	V(TIOCGETA); V(TIOCSETA); V(TIOCSETAW); V(TIOCSETAF);
	V(TIOCGWINSZ); V(TIOCSWINSZ); V(TIOCGPGRP); V(TIOCSPGRP);
	V(TIOCSCTTY); V(TIOCNOTTY); V(TIOCOUTQ); V(TIOCSTI); V(TIOCEXCL);
	V(TIOCNXCL); V(TIOCFLUSH); V(TIOCDRAIN); V(TIOCSBRK); V(TIOCCBRK);
	V(TIOCMGET); V(TIOCMSET); V(TIOCGETD); V(TIOCSETD);
#ifdef TIOCPTYGRANT
	V(TIOCPTYGRANT); V(TIOCPTYGNAME); V(TIOCPTYUNLK);
#endif
	V(FIONREAD); V(FIONBIO); V(FIOASYNC); V(FIOCLEX); V(FIONCLEX);
#ifdef FIONWRITE
	V(FIONWRITE); V(FIONSPACE);
#endif
	printf("termios %zu\n", sizeof(struct termios));
	O(struct termios, c_iflag); O(struct termios, c_oflag);
	O(struct termios, c_cflag); O(struct termios, c_lflag);
	O(struct termios, c_cc); O(struct termios, c_ispeed);
	O(struct termios, c_ospeed);
	V(NCCS); V(VEOF); V(VEOL); V(VEOL2); V(VERASE); V(VWERASE); V(VKILL);
	V(VREPRINT); V(VINTR); V(VQUIT); V(VSUSP); V(VDSUSP); V(VSTART);
	V(VSTOP); V(VLNEXT); V(VDISCARD); V(VMIN); V(VTIME); V(VSTATUS);
	V(IGNBRK); V(BRKINT); V(IGNPAR); V(PARMRK); V(INPCK); V(ISTRIP);
	V(INLCR); V(IGNCR); V(ICRNL); V(IXON); V(IXOFF); V(IXANY);
	V(IMAXBEL); V(OPOST); V(ONLCR); V(OXTABS); V(ONOEOT); V(OCRNL);
	V(ONOCR); V(ONLRET); V(CIGNORE); V(CSIZE); V(CS8); V(CSTOPB);
	V(CREAD); V(PARENB); V(PARODD); V(HUPCL); V(CLOCAL); V(CCTS_OFLOW);
	V(CRTS_IFLOW); V(CDTR_IFLOW); V(CDSR_OFLOW); V(CCAR_OFLOW);
	V(ECHOKE); V(ECHOE); V(ECHOK); V(ECHO); V(ECHONL); V(ECHOPRT);
	V(ECHOCTL); V(ISIG); V(ICANON); V(ALTWERASE); V(IEXTEN); V(EXTPROC);
	V(TOSTOP); V(FLUSHO); V(NOKERNINFO); V(PENDIN); V(NOFLSH);
	V(B9600); V(B38400); V(B115200); V(B230400);
#ifdef __APPLE__
	printf("statfs64 %zu\n", sizeof(struct statfs));
#else
	printf("statfs %zu\n", sizeof(struct statfs));
#endif
	O(struct statfs, f_bsize); O(struct statfs, f_iosize);
	O(struct statfs, f_blocks); O(struct statfs, f_bfree);
	O(struct statfs, f_bavail); O(struct statfs, f_files);
	O(struct statfs, f_ffree); O(struct statfs, f_fsid);
	O(struct statfs, f_owner); O(struct statfs, f_type);
	O(struct statfs, f_flags); O(struct statfs, f_fstypename);
	O(struct statfs, f_mntonname); O(struct statfs, f_mntfromname);
#ifdef __APPLE__
	O(struct statfs, f_fssubtype); O(struct statfs, f_flags_ext);
	O(struct statfs, f_reserved);
#endif
	V(MNT_RDONLY); V(MNT_SYNCHRONOUS); V(MNT_NOEXEC); V(MNT_NOSUID);
	V(MNT_UNION); V(MNT_ASYNC); V(MNT_EXPORTED); V(MNT_LOCAL);
	V(MNT_QUOTA); V(MNT_ROOTFS); V(MNT_NOATIME);
	V(MFSNAMELEN); V(MNAMELEN);
	return (0);
}
