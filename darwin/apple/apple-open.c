/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * apple-open: open an application of the Apple root on this desktop.
 *
 *	apple-open APP			(Safari, calc, /Applications/X.app, ...)
 *	apple-open -l			(the applications there are)
 *	apple-open -d -u USER -s SCRIPT -r ROOT -l LIBEXEC	(the daemon)
 *
 * The Apple root's session (its jail, rc.d/darwin's apple_start) and its
 * display (darwin-display-host, the paravirtual GPU's host, whose windows the
 * session's windows are shown in) run only while something of the session
 * is open.  Starting them takes root, and the windows are a Wayland
 * client's, of the desktop of whoever asks.  So there are two halves:
 *
 * - The daemon (-d), root's, which the darwin service runs.  It listens on
 *   SOCKET and serves USER alone (the peer's credentials).  For a request
 *   it starts darwin-display-host, if it isn't running, on the Wayland connection
 *   the request brought; then darwin-video-host, the video decoder for macOS (as
 *   USER; without it macOS decodes on the CPU) and darwin-fairplay-host, which
 *   macOS's iCloud sign-in needs; then the jail, if it isn't
 *   running (SCRIPT oneapple_start), and waits for USER's login session in
 *   it; then it opens APP there (Apple's open -a).  When the session has stayed idle
 *   (the session's agent, eclipse-darwin-display-agent, says so with a file in ROOT) it
 *   stops the jail and the hosts.  darwin-display-host ends when its compositor
 *   does; the jail is then stopped too.
 * - The command, anyone's, which connects to the compositor as any Wayland
 *   client does (WAYLAND_DISPLAY in XDG_RUNTIME_DIR) and hands that
 *   connection to the daemon with the application's name: no desktop
 *   environment has a part in it, and root opens nothing of the user's.
 *   It finds APP in ROOT itself first (app_find), so a wrong name is told at
 *   once, without macOS started for it, and sends its path in macOS.
 *
 * Messages: the command sends "open APP" with the connection's descriptor
 * (SCM_RIGHTS); the daemon answers with lines of text, the last one "ok"
 * or "error: ...".  While it waits for something it says for what, every
 * TELL_SECS at least, and a wait ends in an error with the reason.  With no
 * terminal to show that on, the command shows the error as a notification.
 *
 * Run as apple-desktop (a link to this), the command asks for the whole
 * desktop instead: "desktop", and the daemon starts what "open" starts,
 * then writes DESKTOP_FILE in ROOT, a number new each time.  The session's
 * agent then shows the built-in display (the macOS desktop, with its Dock)
 * in a host window of its own, which it closes and opens again for a new
 * number, so the window comes to the workspace the command was run on.
 * Every "open APP" is written to OPENS_FILE (when, and APP) for the agent:
 * a window of an application opened so gets a display of its own while the
 * desktop is shown, and the others opened on the desktop stay there.
 */

#include <sys/param.h>
#include <sys/ioctl.h>
#include <sys/jail.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/un.h>
#include <sys/wait.h>

#include <ctype.h>
#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <jail.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <syslog.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define	ROOT		"/compat/apple"		/* the command's, without -r */
#define	SOCKET		"/var/run/apple-open.sock"
#define	HOST_LOG	"/var/log/darwin-display-host.log"
#define	HELPER_SECS	5	/* one of helpers attaches within this */
#define	HELPER_AGAIN	60	/* and is started again after this */
#define	IDLE_FILE	"/private/tmp/eclipse-darwin.displays.idle"
/* eclipse-darwin-display-agent's too: the desktop asked for, and the applications opened */
#define	DESKTOP_FILE	"/private/tmp/eclipse-darwin.displays.desktop"
#define	DESKTOP_CLOSED	"/private/tmp/eclipse-darwin.displays.desktop-closed"
#define	OPENS_FILE	"/private/tmp/eclipse-darwin.displays.opens"
/* rc.d/darwin's apple_user is done and won't restart the jail */
#define	READY_FILE	"/var/run/apple-user.ready"
/* what it is doing, and why there will be no login; and apple_setup runs */
#define	STATUS_FILE	"/var/run/apple-user.status"
#define	FAILED_FILE	"/var/run/apple-user.failed"
#define	SETUP_FILE	"/var/run/apple-setup.state"
#define	IDLE_SECS	20	/* idle this long: the session stops */
#define	OPEN_GRACE	90	/* an open's window may take this long */
#define	HOST_SECS	20	/* darwin-display-host attaches within this */
#define	SESSION_SECS	300	/* the login session is up within this */
#define	REGISTER_SECS	30	/* and LaunchServices knows its applications */
#define	TELL_SECS	15	/* the client hears something this often */
#define	SWEEP_AFTER	15	/* what macOS's start needed is swapped out so
				 * long after what was asked for is open */
#define	SWEEP_SECS	5	/* if it isn't used for so long */
#define	BUSY_SECS	5	/* no word from the daemon: another's turn */

static const char *user, *script, *root, *libexec;
static pid_t host = -1;
static int host_status;	/* how the last one ended (wait(2)) */
static bool hosting;	/* host started, and the session not stopped since */
static time_t opened;
static bool fresh;	/* the jail started, and nothing opened in it yet */
static time_t sweep_at;	/* when to sweep its memory, or 0 */

/* FreeBSD programs that do something for macOS, started before it. */
static struct helper {
	const char *name, *device, *log;
	const char *needs;	/* not without this file */
	const char *arg;	/* its argument; or NULL: -u USER */
	const char *without;	/* what it means that it doesn't run */
	pid_t pid;
	time_t started;
} helpers[] = {
	/* the Mac's video decoder */
	{ "darwin-video-host", "/dev/darwin_pvvideo",
	    "/var/log/darwin-video-host.log", NULL, NULL,
	    "macOS decodes videos on the CPU", -1, 0 },
	/* Apple's FairPlay driver (darwin/fairplay), from the Mac's macOS */
	{ "darwin-fairplay-host", "/dev/darwin_fairplay",
	    "/var/log/darwin-fairplay-host.log",
	    "/var/db/darwin-fairplay/driver.txt", "/var/db/darwin-fairplay",
	    "macOS can't set up this Mac's identity for iCloud", -1, 0 },
};
static volatile sig_atomic_t stop;

static void idle_check(void);

static void
on_signal(int sig __unused)
{

	stop = 1;
}

/* A line to the client (and none if it has gone). */
static void
say(int c, const char *fmt, ...)
{
	char line[512];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(line, sizeof(line) - 1, fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	if (n > (int)sizeof(line) - 2)
		n = sizeof(line) - 2;
	line[n++] = '\n';
	(void)send(c, line, n, MSG_NOSIGNAL);
}

/* argv run and waited for, its output to /dev/null; its exit status. */
static int
run(char *const argv[])
{
	pid_t pid;
	int fd, status;

	if ((pid = fork()) < 0)
		return (-1);
	if (pid == 0) {
		if ((fd = open("/dev/null", O_RDWR)) >= 0) {
			dup2(fd, 0);
			dup2(fd, 1);
			dup2(fd, 2);
		}
		closefrom(3);
		execv(argv[0], argv);
		_exit(127);
	}
	while (waitpid(pid, &status, 0) < 0)
		if (errno != EINTR)
			return (-1);
	return (WIFEXITED(status) ? WEXITSTATUS(status) : -1);
}

/*
 * argv run and waited for, the lines it writes passed on to client c: its
 * standard error's, and its output's too if all.  Its exit status.
 */
static int
run_say(int c, char *const argv[], bool all)
{
	char buf[400];
	struct pollfd pfd;
	size_t len = 0;
	ssize_t n;
	pid_t pid, done = 0;
	int fd, p[2], status = -1;

	if (pipe(p) != 0)
		return (-1);
	if ((pid = fork()) < 0) {
		close(p[0]);
		close(p[1]);
		return (-1);
	}
	if (pid == 0) {
		if ((fd = open("/dev/null", O_RDWR)) >= 0) {
			dup2(fd, 0);
			dup2(fd, 1);
		}
		if (all)
			dup2(p[1], 1);
		dup2(p[1], 2);
		closefrom(3);
		/* (the daemon's is ignored, and a script's pipes want it) */
		signal(SIGPIPE, SIG_DFL);
		execv(argv[0], argv);
		_exit(127);
	}
	close(p[1]);
	pfd.fd = p[0];
	pfd.events = POLLIN;
	/* until argv ends, not end of file: what it left running in the
	 * background may have the pipe */
	for (;;) {
		if (done == 0)
			done = waitpid(pid, &status, WNOHANG);
		if (poll(&pfd, 1, done == 0 ? 200 : 0) <= 0) {
			if (done != 0)
				break;
			continue;
		}
		n = read(p[0], buf + len, 1);
		if (n == 0) {
			if (done == 0)
				while ((done = waitpid(pid, &status, 0)) < 0 &&
				    errno == EINTR)
					;
			break;
		}
		if (n < 0)
			continue;
		if (buf[len] == '\n' || len == sizeof(buf) - 2) {
			buf[len + (buf[len] != '\n')] = '\0';
			if (buf[0] != '\0')
				say(c, "%s", buf);
			len = 0;
		} else
			len++;
	}
	close(p[0]);
	return (done == pid && WIFEXITED(status) ? WEXITSTATUS(status) : -1);
}

/* The last line of the file path (of its last 4 KB); false if it has none. */
static bool
last_line(const char *path, char *line, size_t size)
{
	char buf[4096], *p;
	struct stat st;
	ssize_t n;
	int fd;

	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return (false);
	n = fstat(fd, &st) != 0 ? -1 : pread(fd, buf, sizeof(buf) - 1,
	    MAX(st.st_size - (off_t)sizeof(buf) + 1, 0));
	close(fd);
	while (n > 0 && buf[n - 1] == '\n')
		n--;
	if (n <= 0)
		return (false);
	buf[n] = '\0';
	p = strrchr(buf, '\n');
	strlcpy(line, p != NULL ? p + 1 : buf, size);
	return (true);
}

/* Whether client c has closed its end. */
static bool
client_gone(int c)
{
	char b;

	return (recv(c, &b, 1, MSG_PEEK | MSG_DONTWAIT) == 0);
}

static bool
jail_up(void)
{

	return (jail_getid("apple") >= 0);
}

static bool
host_up(void)
{

	if (host > 0 && waitpid(host, &host_status, WNOHANG) == host)
		host = -1;
	return (host > 0);
}

/* Whether a host's log has the line it prints once it is attached. */
static bool
log_attached(const char *path)
{
	static char buf[65536];
	ssize_t n;
	int fd;

	if ((fd = open(path, O_RDONLY)) < 0)
		return (false);
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return (false);
	buf[n] = '\0';
	return (strstr(buf, "attached") != NULL);
}

/*
 * darwin-display-host started on the Wayland connection wl (libwayland's
 * WAYLAND_SOCKET), if it isn't running; false if it didn't attach.
 */
static bool
host_start(int c, int wl)
{
	char path[MAXPATHLEN];
	int fd, i;

	if (host_up())
		return (true);
	if (wl < 0) {
		say(c, "error: no Wayland connection came with the request");
		return (false);
	}
	say(c, "starting the display");
	snprintf(path, sizeof(path), "%s/darwin-display-host", libexec);
	/* (the last one's kept: it may say why that one ended) */
	(void)rename(HOST_LOG, HOST_LOG ".old");
	if ((host = fork()) < 0) {
		say(c, "error: fork: %s", strerror(errno));
		return (false);
	}
	if (host == 0) {
		if ((fd = open(HOST_LOG, O_WRONLY | O_CREAT | O_TRUNC,
		    0644)) >= 0) {
			dup2(fd, 1);
			dup2(fd, 2);
		}
		if ((fd = open("/dev/null", O_RDONLY)) >= 0)
			dup2(fd, 0);
		/* (3: the descriptor's flags are cleared by dup2) */
		dup2(wl, 3);
		closefrom(4);
		setenv("WAYLAND_SOCKET", "3", 1);
		unsetenv("WAYLAND_DISPLAY");
		(void)chdir("/");
		execl(path, path, (char *)NULL);
		fprintf(stderr, "apple-open: %s: %s\n", path, strerror(errno));
		_exit(127);
	}
	hosting = true;
	for (i = 0; i < HOST_SECS * 5 && !stop; i++) {
		if (!host_up()) {
			say(c, "error: darwin-display-host ended (%s)", HOST_LOG);
			return (false);
		}
		if (log_attached(HOST_LOG))
			return (true);
		usleep(200000);
	}
	say(c, "error: darwin-display-host didn't attach (%s)", HOST_LOG);
	return (false);
}

static void
host_stop(void)
{
	int i;

	if (!host_up())
		return;
	kill(host, SIGINT);
	for (i = 0; i < 50 && host_up(); i++)
		usleep(200000);
	if (host_up()) {
		kill(host, SIGKILL);
		(void)waitpid(host, NULL, 0);
		host = -1;
	}
}

static bool
helper_up(struct helper *h)
{

	if (h->pid > 0 && waitpid(h->pid, NULL, WNOHANG) == h->pid)
		h->pid = -1;
	return (h->pid > 0);
}

/*
 * A helper, if it isn't running.  macOS's programs ask once whether there is
 * what it does, so this comes before the jail.  macOS does without it:
 * nothing here is an error.
 */
static void
helper_start(struct helper *h)
{
	char path[MAXPATHLEN], line[400];
	int fd, i;

	snprintf(path, sizeof(path), "%s/%s", libexec, h->name);
	if (helper_up(h) || access(path, X_OK) != 0 ||
	    access(h->device, F_OK) != 0 ||
	    (h->needs != NULL && access(h->needs, F_OK) != 0))
		return;
	h->started = time(NULL);
	(void)unlink(h->log);
	if ((h->pid = fork()) < 0)
		return;
	if (h->pid == 0) {
		if ((fd = open(h->log, O_WRONLY | O_CREAT | O_TRUNC,
		    0644)) >= 0) {
			dup2(fd, 1);
			dup2(fd, 2);
		}
		if ((fd = open("/dev/null", O_RDONLY)) >= 0)
			dup2(fd, 0);
		closefrom(3);
		(void)chdir("/");
		if (h->arg != NULL)
			execl(path, path, h->arg, (char *)NULL);
		else
			execl(path, path, "-u", user, (char *)NULL);
		fprintf(stderr, "apple-open: %s: %s\n", path, strerror(errno));
		_exit(127);
	}
	for (i = 0; i < HELPER_SECS * 10 && !stop && helper_up(h); i++) {
		if (log_attached(h->log))
			return;
		usleep(100000);
	}
	if (!last_line(h->log, line, sizeof(line)))
		line[0] = '\0';
	h->started = 0;		/* no use in trying again (idle_check) */
	syslog(LOG_WARNING, "%s: %s didn't attach: %s", h->without, h->name,
	    line);
}

static void
helpers_start(void)
{

	for (size_t i = 0; i < nitems(helpers); i++)
		helper_start(&helpers[i]);
}

static void
helper_stop(struct helper *h)
{
	int i;

	if (!helper_up(h))
		return;
	kill(h->pid, SIGTERM);
	for (i = 0; i < 20 && helper_up(h); i++)
		usleep(100000);
	if (helper_up(h)) {
		kill(h->pid, SIGKILL);
		(void)waitpid(h->pid, NULL, 0);
		h->pid = -1;
	}
}

static void
helpers_stop(void)
{

	for (size_t i = 0; i < nitems(helpers); i++)
		helper_stop(&helpers[i]);
}

static void
session_stop(const char *why)
{
	char *const stop_argv[] = { "/bin/sh", __DECONST(char *, script),
	    "oneapple_stop", NULL };
	char path[MAXPATHLEN];

	syslog(LOG_NOTICE, "stopping the Apple session: %s", why);
	if (jail_up())
		(void)run(stop_argv);
	helpers_stop();
	host_stop();
	hosting = false;
	snprintf(path, sizeof(path), "%s%s", root, IDLE_FILE);
	(void)unlink(path);
	snprintf(path, sizeof(path), "%s%s", root, DESKTOP_FILE);
	(void)unlink(path);
	snprintf(path, sizeof(path), "%s%s", root, DESKTOP_CLOSED);
	(void)unlink(path);
	snprintf(path, sizeof(path), "%s%s", root, OPENS_FILE);
	(void)unlink(path);
}

/*
 * text written to ROOT's file name in place (a new file renamed over it,
 * so the agent never reads half of it), readable by all; false if not.
 */
static bool
root_write(const char *name, const char *text)
{
	char path[MAXPATHLEN], tmp[MAXPATHLEN];
	size_t len = strlen(text);
	int fd;

	snprintf(path, sizeof(path), "%s%s", root, name);
	snprintf(tmp, sizeof(tmp), "%s.new", path);
	if ((fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW,
	    0644)) < 0)
		return (false);
	if (write(fd, text, len) != (ssize_t)len) {
		close(fd);
		(void)unlink(tmp);
		return (false);
	}
	close(fd);
	return (rename(tmp, path) == 0);
}

/* The last part of an application's path, or its name as it is. */
static const char *
app_base(const char *app)
{
	const char *p = strrchr(app, '/');

	return (p != NULL && p[1] != '\0' ? p + 1 : app);
}

/*
 * app, opened now, added to OPENS_FILE ("SECONDS APP" lines), and the lines
 * older than OPEN_GRACE dropped: a window of it on the desktop is to get a
 * display of its own.  (By its name: the path its process has can be
 * another one, as Safari's, which is in a cryptex.)
 */
static void
opens_add(const char *app)
{
	char path[MAXPATHLEN], line[256], *text;
	size_t len = 0, size = 4096;
	time_t now = time(NULL);
	long t;
	FILE *f;

	if ((text = malloc(size)) == NULL)
		return;
	text[0] = '\0';
	snprintf(path, sizeof(path), "%s%s", root, OPENS_FILE);
	if ((f = fopen(path, "r")) != NULL) {
		while (fgets(line, sizeof(line), f) != NULL)
			if (sscanf(line, "%ld ", &t) == 1 &&
			    now - t <= OPEN_GRACE && len + strlen(line) < size)
				len = strlcat(text, line, size);
		fclose(f);
	}
	if (len + strlen(app) + 32 < size) {
		snprintf(text + len, size - len, "%ld %s\n", (long)now, app);
		(void)root_write(OPENS_FILE, text);
	}
	free(text);
}

/* USER's uid in the Apple root, as text in uid; false if there is none. */
static bool
apple_uid(char *uid, size_t size)
{
	char *const argv[] = { "/usr/sbin/jexec", "apple", "/usr/bin/id", "-u",
	    __DECONST(char *, user), NULL };
	int p[2], status;
	pid_t pid;
	ssize_t n;

	if (pipe(p) != 0 || (pid = fork()) < 0)
		return (false);
	if (pid == 0) {
		dup2(p[1], 1);
		closefrom(3);
		execv(argv[0], argv);
		_exit(127);
	}
	close(p[1]);
	n = read(p[0], uid, size - 1);
	close(p[0]);
	(void)waitpid(pid, &status, 0);
	if (n <= 0)
		return (false);
	uid[n] = '\0';
	uid[strcspn(uid, "\n")] = '\0';
	return (uid[0] != '\0' && uid[strspn(uid, "0123456789")] == '\0');
}

/*
 * The display (darwin-display-host, on the Wayland connection wl) and the Apple
 * session, started for client c if they aren't running, and USER's login
 * session in it: its uid there in uid (uidsize bytes).  False, with c told
 * why, if not.
 */
static bool
session_ready(int c, int wl, char *uid, size_t uidsize)
{
	char *const setup_argv[] = { "/bin/sh", __DECONST(char *, script),
	    "oneapple_setup", NULL };
	char *const start_argv[] = { "/bin/sh", __DECONST(char *, script),
	    "oneapple_start", NULL };
	/* (SCRIPT is another package's: an older one makes the user itself) */
	char *const has_setup_argv[] = { "/usr/bin/grep", "-q",
	    "^apple_setup_cmd=", __DECONST(char *, script), NULL };
	char domain[32], path[MAXPATHLEN], line[400];
	char last[400] = "starting macOS";
	time_t begun, now, since, told;

	/*
	 * The user made, if it isn't there yet, with no display: rc.d/darwin
	 * says why.  (SETUP_FILE: eclipse-setup-apple-desktop is at it, and
	 * the jail that runs is its; this waits for it.)
	 */
	if ((!jail_up() || access(SETUP_FILE, F_OK) == 0) &&
	    run(has_setup_argv) == 0 && run_say(c, setup_argv, true) != 0) {
		/* (it said why, unless it was the script that failed) */
		say(c, "error: macOS could not be set up; to try again, run "
		    "this again");
		return (false);
	}
	/*
	 * The display ended and idle_check hasn't seen it yet: that session
	 * can't be shown by another one (its textures went with the first;
	 * the screen stood still), so it goes too, and macOS starts again.
	 */
	if (hosting && !host_up())
		idle_check();
	opened = time(NULL);
	if (!host_start(c, wl))
		return (false);
	helpers_start();
	if (!jail_up()) {
		say(c, "starting the Apple session");
		snprintf(path, sizeof(path), "%s%s", root, IDLE_FILE);
		(void)unlink(path);
		if (run_say(c, start_argv, false) != 0 || !jail_up()) {
			say(c, "error: the Apple jail didn't start (%s "
			    "oneapple_start)", script);
			helpers_stop();
			host_stop();
			return (false);
		}
		fresh = true;
		sweep_at = 0;
	}
	/*
	 * The user's login session, launchd's gui/UID, once rc.d/darwin's
	 * apple_user is done with it (READY_FILE).  apple_user restarts the
	 * jail when it changed a setting, and the gui/UID domain was up
	 * before that: an application opened in it then was killed with the
	 * session it had just been reported open in.  Meanwhile c is told
	 * what apple_user is doing (STATUS_FILE), and why it gave up if it
	 * did (FAILED_FILE).  A session that didn't come up is stopped, so
	 * that the next request starts afresh.
	 */
	begun = since = told = time(NULL);
	while (!stop) {
		opened = now = time(NULL);
		if (access(READY_FILE, F_OK) == 0 && jail_up() &&
		    apple_uid(uid, uidsize)) {
			char *const argv[] = { "/usr/sbin/jexec", "apple",
			    "/bin/launchctl", "print", domain, NULL };

			snprintf(domain, sizeof(domain), "gui/%s", uid);
			if (run(argv) == 0)
				return (true);
		}
		if (last_line(FAILED_FILE, line, sizeof(line))) {
			say(c, "error: %s", line);
			session_stop("macOS didn't log the user in");
			return (false);
		}
		if (!host_up()) {
			say(c, "error: the display (darwin-display-host) ended (%s)",
			    HOST_LOG);
			return (false);		/* idle_check stops the rest */
		}
		if (last_line(STATUS_FILE, line, sizeof(line)) &&
		    strcmp(line, last) != 0) {
			strlcpy(last, line, sizeof(last));
			say(c, "%s", last);
			since = told = now;
		} else if (now - told >= TELL_SECS) {
			say(c, "still %s (%ld s)", last, (long)(now - since));
			told = now;
		}
		if (now - begun >= SESSION_SECS) {
			if (!last_line(HOST_LOG, line, sizeof(line)))
				line[0] = '\0';
			say(c, "the display's last message: %s", line);
			say(c, "error: no login session for %s after %d s: "
			    "macOS was still %s (%s, /var/log/messages)", user,
			    SESSION_SECS, last, HOST_LOG);
			session_stop("the login session didn't come up");
			return (false);
		}
		/* The one who asked has gone (^C): the session may come up
		 * all the same, and idle_check stops it if it isn't used. */
		if (client_gone(c))
			return (false);
		sleep(1);
	}
	say(c, "error: the darwin service is stopping");
	return (false);
}

/*
 * The first thing in a new session is open: most of what its ~500 processes
 * have in memory was for the start, and goes to swap in a while
 * (sys/compat/darwin/darwin_idle.c).
 */
static void
sweep_soon(void)
{

	if (fresh)
		sweep_at = time(NULL) + SWEEP_AFTER;
	fresh = false;
}

static void
sweep(void)
{
	int secs = SWEEP_SECS;

	sweep_at = 0;
	if (sysctlbyname("compat.darwin.idle_sweep", NULL, NULL, &secs,
	    sizeof(secs)) != 0)
		syslog(LOG_NOTICE, "macOS's unused memory isn't swapped out: "
		    "%m");
}

/*
 * The request "desktop" with the Wayland connection wl, for client c: the
 * session's agent told to show the whole desktop, in a host window on the
 * workspace the command was run on (see the top).
 */
static void
serve_desktop(int c, int wl)
{
	static long last;
	char uid[16], text[32];
	long gen;

	if (!session_ready(c, wl, uid, sizeof(uid)))
		return;
	/* (new each time, and across daemons: the agent compares them) */
	gen = (long)time(NULL);
	if (gen <= last)
		gen = last + 1;
	last = gen;
	snprintf(text, sizeof(text), "%ld\n", gen);
	if (!root_write(DESKTOP_FILE, text)) {
		say(c, "error: %s%s: %s", root, DESKTOP_FILE, strerror(errno));
		return;
	}
	sweep_soon();
	say(c, "ok");
}

/* The request "open APP" with the Wayland connection wl, for client c. */
static void
serve_open(int c, const char *app, int wl)
{
	char uid[16];

	if (app[0] == '\0' || app[0] == '-' || strlen(app) > 200 ||
	    app[strcspn(app, "\n\r")] != '\0') {
		say(c, "error: not an application's name");
		return;
	}
	if (!session_ready(c, wl, uid, sizeof(uid)))
		return;
	say(c, "opening %s", app_base(app));
	opens_add(app_base(app));
	{
		/*
		 * A new window, not the last session's restored
		 * (-ApplePersistenceIgnoreState): a session can be stopped
		 * with the application open (the memory guard), and Safari
		 * restoring that state came up with no window on the screen
		 * (no Dock, so no spaces to restore onto).
		 *
		 * With none of this daemon's environment (env -i) and the
		 * user's own HOME (sudo -H): open hands its environment to
		 * the application, and with the host root's HOME (/root, no
		 * such directory there) the application's sandboxed helpers
		 * gave up at their start ("failed to resolve user's home
		 * directory"; ImageIO's, every 10 seconds, which Safari's
		 * About panel waited for).
		 */
		char *const argv[] = { "/usr/sbin/jexec", "apple",
		    "/bin/launchctl", "asuser", uid, "/usr/bin/env", "-i",
		    "PATH=/usr/bin:/bin:/usr/sbin:/sbin", "/usr/bin/sudo",
		    "-H", "-u",
		    __DECONST(char *, user), "/usr/bin/open", "-a",
		    __DECONST(char *, app), "--args",
		    "-ApplePersistenceIgnoreState", "YES", NULL };
		struct stat sb;
		int status;

		/*
		 * In a session's first seconds LaunchServices doesn't know
		 * every application by name yet: open found those in
		 * /Applications (it looks there itself) and no other ("Unable
		 * to find application named 'Finder'", TextEdit, System
		 * Information), then all of them some seconds later.  So a
		 * failure in a young session (REGISTER_SECS from READY_FILE)
		 * is tried again.
		 */
		while ((status = run(argv)) != 0 && !stop &&
		    stat(READY_FILE, &sb) == 0 &&
		    time(NULL) - sb.st_mtime < REGISTER_SECS)
			sleep(1);
		opened = time(NULL);
		sweep_soon();
		if (status != 0)
			say(c, "error: open -a %s: exit status %d", app, status);
		else
			say(c, "ok");
	}
}

/* One client: its request read (with a descriptor, if it sent one). */
static void
serve(int c)
{
	union {
		struct cmsghdr hdr;
		char buf[CMSG_SPACE(sizeof(int))];
	} cm;
	char buf[512];
	struct iovec iov = { buf, sizeof(buf) - 1 };
	struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1,
	    .msg_control = &cm, .msg_controllen = sizeof(cm) };
	struct timeval tv = { 5, 0 };
	struct cmsghdr *h;
	struct passwd *pw;
	uid_t uid;
	gid_t gid;
	ssize_t n;
	int wl = -1;

	(void)setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	n = recvmsg(c, &msg, MSG_CMSG_CLOEXEC);
	for (h = n >= 0 ? CMSG_FIRSTHDR(&msg) : NULL; h != NULL;
	    h = CMSG_NXTHDR(&msg, h))
		if (h->cmsg_level == SOL_SOCKET && h->cmsg_type == SCM_RIGHTS &&
		    h->cmsg_len == CMSG_LEN(sizeof(int)))
			memcpy(&wl, CMSG_DATA(h), sizeof(wl));
	pw = getpwnam(user);
	if (getpeereid(c, &uid, &gid) != 0 || pw == NULL || uid != pw->pw_uid)
		say(c, "error: the Apple session is %s's", user);
	else if (n == 7 && strncmp(buf, "desktop", 7) == 0)
		serve_desktop(c, wl);
	else if (n <= 5 || strncmp(buf, "open ", 5) != 0)
		say(c, "error: not a request");
	else {
		buf[n] = '\0';
		serve_open(c, buf + 5, wl);
	}
	if (wl >= 0)
		close(wl);
}

/* The session stopped once it has stayed idle (see the top). */
static void
idle_check(void)
{
	char *const crashed_argv[] = { "/bin/sh", __DECONST(char *, script),
	    "oneapple_host_crashed", NULL };
	char path[MAXPATHLEN];
	struct stat st;
	time_t now = time(NULL);

	/*
	 * darwin-display-host ends when its compositor does (the desktop was quit):
	 * the session can't be shown, and its GPU work and memory would
	 * keep the compositor from starting again.
	 */
	if (hosting && !host_up()) {
		/* it crashed: the user, whose windows went, is told */
		if (WIFSIGNALED(host_status) &&
		    WTERMSIG(host_status) != SIGHUP &&
		    WTERMSIG(host_status) != SIGINT &&
		    WTERMSIG(host_status) != SIGTERM)
			(void)run(crashed_argv);
		session_stop("the display (darwin-display-host) ended");
		return;
	}
	if (!jail_up()) {
		/*
		 * Stopped by its guard, which said why in FAILED_FILE: the
		 * windows show nothing any more and go now.  By someone else,
		 * or to start again (macOS restarts: no FAILED_FILE): they
		 * may be needed again.
		 */
		if (host_up() && (access(FAILED_FILE, F_OK) == 0 ||
		    now - opened > OPEN_GRACE))
			session_stop("the Apple jail is gone");
		return;
	}
	if (sweep_at != 0 && now >= sweep_at)
		sweep();
	/* one crashed: programs opened from now on have it again */
	for (size_t i = 0; i < nitems(helpers); i++)
		if (helpers[i].started != 0 && !helper_up(&helpers[i]) &&
		    now - helpers[i].started > HELPER_AGAIN)
			helper_start(&helpers[i]);
	if (!host_up() || now - opened <= OPEN_GRACE)
		return;
	snprintf(path, sizeof(path), "%s%s", root, IDLE_FILE);
	if (stat(path, &st) == 0 && now - st.st_mtime >= IDLE_SECS)
		session_stop("nothing of it is open");
}

static int
daemon_main(void)
{
	struct sockaddr_un sun = { .sun_family = AF_UNIX };
	struct sigaction sa = { .sa_handler = on_signal };
	struct pollfd pfd;
	int s, c;

	if (user == NULL || script == NULL || root == NULL || libexec == NULL)
		errx(2, "usage: apple-open -d -u USER -s SCRIPT -r ROOT "
		    "-l LIBEXEC");
	if (geteuid() != 0)
		errx(1, "the daemon is root's");
	openlog("apple-open", LOG_PID, LOG_DAEMON);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);
	strlcpy(sun.sun_path, SOCKET, sizeof(sun.sun_path));
	(void)unlink(SOCKET);
	if ((s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0 ||
	    bind(s, (struct sockaddr *)&sun, sizeof(sun)) != 0 ||
	    chmod(SOCKET, 0666) != 0 || listen(s, 8) != 0)
		err(1, "%s", SOCKET);
	pfd.fd = s;
	pfd.events = POLLIN;
	while (!stop) {
		if (poll(&pfd, 1, 5000) > 0 &&
		    (c = accept4(s, NULL, NULL, SOCK_CLOEXEC)) >= 0) {
			serve(c);
			close(c);
		}
		idle_check();
	}
	/* what this started goes with it */
	if (host_up())
		session_stop("the daemon is stopping");
	(void)unlink(SOCKET);
	return (0);
}

/*
 * The applications of ROOT, found from here whether macOS runs or not:
 * where they are in ROOT, and in macOS.  (/Applications is macOS's Data
 * volume's, mounted there only while the jail runs; Safari is in a cryptex
 * and only linked to there.)  An application in the macOS user's own
 * Applications can't be seen: that home is closed to the user here.
 */
static const struct place {
	const char *dir, *mac, *title;
} places[] = {
	{ "/System/Volumes/Data/Applications", "/Applications",
	    "Applications" },
	{ "/System/Cryptexes/App/System/Applications", "/Applications",
	    "Applications" },
	{ "/System/Applications", "/System/Applications", "Applications" },
	{ "/System/Volumes/Data/Applications/Utilities",
	    "/Applications/Utilities", "Utilities" },
	{ "/System/Applications/Utilities", "/System/Applications/Utilities",
	    "Utilities" },
	{ "/System/Library/CoreServices/Applications",
	    "/System/Library/CoreServices/Applications", "System tools" },
	/* macOS's own parts (the Finder, the Dock): opened, but not listed */
	{ "/System/Library/CoreServices", "/System/Library/CoreServices",
	    NULL },
};

static struct app {
	char *name;			/* without .app */
	const struct place *place;
	const char *sub;		/* the folder in place, or "" */
} *apps;
static size_t napps;

static int
app_compare(const void *a, const void *b)
{
	const struct app *x = a, *y = b;

	return (strcasecmp(x->name, y->name));
}

/* The applications in place's folder sub ("": itself) added to apps. */
static void
apps_read(const struct place *pl, const char *sub)
{
	char path[MAXPATHLEN];
	struct dirent *e;
	struct stat sb;
	size_t len;
	DIR *d;

	snprintf(path, sizeof(path), "%s%s%s%s", root, pl->dir,
	    sub[0] != '\0' ? "/" : "", sub);
	if ((d = opendir(path)) == NULL)
		return;
	while ((e = readdir(d)) != NULL) {
		len = strlen(e->d_name);
		if (e->d_name[0] == '.' ||
		    fstatat(dirfd(d), e->d_name, &sb, AT_SYMLINK_NOFOLLOW) != 0 ||
		    !S_ISDIR(sb.st_mode))
			continue;
		if (len <= 4 || strcasecmp(e->d_name + len - 4, ".app") != 0) {
			/* (a vendor's folder; Utilities is a place itself) */
			if (sub[0] == '\0' && pl->title != NULL &&
			    strcmp(e->d_name, "Utilities") != 0) {
				char *s = strdup(e->d_name);

				if (s == NULL)
					err(1, NULL);
				apps_read(pl, s);
			}
			continue;
		}
		apps = reallocarray(apps, napps + 1, sizeof(*apps));
		if (apps == NULL ||
		    (apps[napps].name = strndup(e->d_name, len - 4)) == NULL)
			err(1, NULL);
		apps[napps].place = pl;
		apps[napps++].sub = sub;
	}
	closedir(d);
}

static void
apps_load(void)
{
	size_t i;

	if (root == NULL)
		root = ROOT;
	for (i = 0; i < nitems(places); i++)
		apps_read(&places[i], "");
	if (napps == 0)
		errx(1, "no macOS in %s; to set it up, run: sudo "
		    "eclipse-setup-apple-desktop TRANSFER", root);
	/* (stable: of two of one name, the place listed first) */
	if (mergesort(apps, napps, sizeof(*apps), app_compare) != 0)
		err(1, NULL);
}

/*
 * The applications listed: on a terminal in columns, by kind; else one
 * name a line, for a menu or a script.
 */
static int
apps_list(void)
{
	static const char *const titles[] = { "Applications", "Utilities",
	    "System tools" };
	struct winsize ws;
	size_t i, j, n, row, rows, cols, width = 0, *of;
	int tty = isatty(STDOUT_FILENO), screen = 80;

	apps_load();
	if ((of = calloc(napps, sizeof(*of))) == NULL)
		err(1, NULL);
	if (!tty) {
		for (i = 0; i < napps; i++)
			if (apps[i].place->title != NULL)
				puts(apps[i].name);
		return (0);
	}
	if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0)
		screen = ws.ws_col;
	for (i = 0; i < napps; i++)
		if (apps[i].place->title != NULL &&
		    strlen(apps[i].name) > width)
			width = strlen(apps[i].name);
	width += 2;
	cols = MAX((screen - 2) / (int)width, 1);
	for (j = 0; j < nitems(titles); j++) {
		n = 0;
		for (i = 0; i < napps; i++)
			if (apps[i].place->title != NULL &&
			    strcmp(apps[i].place->title, titles[j]) == 0)
				of[n++] = i;
		if (n == 0)
			continue;
		printf("%s%s:\n", j > 0 ? "\n" : "", titles[j]);
		rows = howmany(n, cols);
		for (row = 0; row < rows; row++) {
			printf("  ");
			for (i = row; i < n; i += rows)
				printf("%-*s", i + rows < n ? (int)width : 0,
				    apps[of[i]].name);
			printf("\n");
		}
	}
	printf("\nOpen one with: apple-open NAME\n");
	return (0);
}

/* name as names are compared: without case, spaces and a last ".app". */
static void
app_key(const char *name, char *key, size_t size)
{
	size_t n = 0;

	for (; *name != '\0' && n < size - 1; name++)
		if (*name != ' ')
			key[n++] = tolower((unsigned char)*name);
	key[n] = '\0';
	if (n > 4 && strcmp(key + n - 4, ".app") == 0)
		key[n - 4] = '\0';
}

/* How many letters are to be added, dropped or changed from a to b. */
static int
distance(const char *a, const char *b)
{
	int row[256], diag, next, i, j, lb = strlen(b);

	for (j = 0; j <= lb; j++)
		row[j] = j;
	for (i = 1; a[i - 1] != '\0'; i++) {
		diag = row[0];
		row[0] = i;
		for (j = 1; j <= lb; j++) {
			next = MIN(MIN(row[j], row[j - 1]) + 1,
			    diag + (a[i - 1] != b[j - 1]));
			diag = row[j];
			row[j] = next;
		}
	}
	return (row[lb]);
}

/*
 * The application meant by name, its path in macOS to path: one of that
 * name, or the only one whose name begins so.  A path is taken as it is, if
 * there is something there.  False, with the reason in why, if there is
 * none or there are several.
 */
static bool
app_find(const char *name, char *path, size_t size, char *why, size_t whysize)
{
	char want[256], key[256], buf[MAXPATHLEN];
	const struct app *found = NULL;
	struct stat sb;
	size_t i, near = 0;
	int begins = 0;

	apps_load();
	if (name[0] == '/') {
		/* (EACCES: in the macOS user's home; macOS will know) */
		snprintf(buf, sizeof(buf), "%s%s", root, name);
		if (stat(buf, &sb) != 0 && errno != EACCES) {
			snprintf(buf, sizeof(buf), "%s/System/Volumes/Data%s",
			    root, name);
			if (lstat(buf, &sb) != 0 && errno != EACCES) {
				snprintf(why, whysize, "%s: not in macOS",
				    name);
				return (false);
			}
		}
		return (strlcpy(path, name, size) < size);
	}
	app_key(name, want, sizeof(want));
	for (i = 0; i < napps && want[0] != '\0'; i++) {
		app_key(apps[i].name, key, sizeof(key));
		if (strcmp(key, want) == 0) {
			found = &apps[i];
			begins = 1;
			break;
		}
		if (apps[i].place->title != NULL &&
		    strncmp(key, want, strlen(want)) == 0) {
			found = &apps[i];
			begins++;
		}
	}
	if (begins == 1) {
		snprintf(path, size, "%s%s%s/%s.app", found->place->mac,
		    found->sub[0] != '\0' ? "/" : "", found->sub, found->name);
		return (true);
	}
	/* those that begin so; or have it in them, or are spelled nearly so */
	why[0] = '\0';
	for (i = 0; i < napps && want[0] != '\0' && near < 8; i++) {
		if (apps[i].place->title == NULL)
			continue;
		app_key(apps[i].name, key, sizeof(key));
		if (begins > 1 ? strncmp(key, want, strlen(want)) != 0 :
		    strstr(key, want) == NULL &&
		    distance(key, want) > (int)strlen(want) / 3)
			continue;
		if (near++ > 0)
			strlcat(why, ", ", whysize);
		strlcat(why, apps[i].name, whysize);
	}
	strlcpy(buf, why, sizeof(buf));
	if (begins > 1)
		snprintf(why, whysize, "\"%s\" could be: %s", name, buf);
	else if (near > 0)
		snprintf(why, whysize, "no app \"%s\"; did you mean: %s?", name,
		    buf);
	else
		snprintf(why, whysize, "no app \"%s\"; apple-open -l lists "
		    "them", name);
	return (false);
}

static void
usage(FILE *f)
{

	fprintf(f,
	    "usage: apple-open APP    open a macOS app in a window of its own\n"
	    "       apple-open -l     list the apps\n"
	    "       apple-open -h     show this\n"
	    "       apple-desktop     open the whole macOS desktop\n"
	    "\n"
	    "APP is an app's name, or the beginning of one (capitals don't "
	    "matter),\n"
	    "or its full path in macOS:\n"
	    "\n"
	    "       apple-open safari\n"
	    "       apple-open calc\n"
	    "       apple-open system settings\n"
	    "       apple-open /System/Library/CoreServices/Finder.app\n"
	    "\n"
	    "macOS starts with the first app, and stops by itself when "
	    "nothing is open.\n");
}

/*
 * The reason why it didn't open, as a notification: started from a menu or
 * a key, no terminal shows it.  Returns only if there is a terminal.
 */
static void
notify(const char *app, const char *why)
{

	if (!isatty(STDERR_FILENO))
		execlp("notify-send", "notify-send", "-u", "critical", "-a",
		    "darwin", app == NULL ? "The Apple desktop didn't open" :
		    "The macOS app didn't open", why, (char *)NULL);
}

/* The compositor's socket, connected as libwayland-client would. */
static int
wayland_connect(void)
{
	struct sockaddr_un sun = { .sun_family = AF_UNIX };
	const char *name = getenv("WAYLAND_DISPLAY");
	const char *dir = getenv("XDG_RUNTIME_DIR");
	int fd;

	if (name == NULL || name[0] == '\0')
		name = "wayland-0";
	if (name[0] == '/')
		strlcpy(sun.sun_path, name, sizeof(sun.sun_path));
	else if (dir == NULL || dir[0] != '/')
		errx(1, "no Wayland session here (XDG_RUNTIME_DIR is not set)");
	else
		snprintf(sun.sun_path, sizeof(sun.sun_path), "%s/%s", dir, name);
	if ((fd = socket(AF_UNIX, SOCK_STREAM, 0)) < 0 ||
	    connect(fd, (struct sockaddr *)&sun, sizeof(sun)) != 0)
		err(1, "the Wayland compositor (%s)", sun.sun_path);
	return (fd);
}

static int
client_main(const char *app)
{
	union {
		struct cmsghdr hdr;
		char buf[CMSG_SPACE(sizeof(int))];
	} cm;
	struct sockaddr_un sun = { .sun_family = AF_UNIX };
	char req[256], line[512], why[512] = "";
	struct pollfd pfd;
	struct iovec iov = { req, 0 };
	struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1,
	    .msg_control = &cm, .msg_controllen = sizeof(cm) };
	FILE *f;
	int s, wl, rc = 1;

	wl = wayland_connect();
	strlcpy(sun.sun_path, SOCKET, sizeof(sun.sun_path));
	if ((s = socket(AF_UNIX, SOCK_STREAM, 0)) < 0 ||
	    connect(s, (struct sockaddr *)&sun, sizeof(sun)) != 0)
		err(1, "the Apple desktop is not running; if it is not set "
		    "up yet, run: sudo eclipse-setup-apple-desktop TRANSFER "
		    "(%s)", SOCKET);
	iov.iov_len = app == NULL ? strlcpy(req, "desktop", sizeof(req)) :
	    (size_t)snprintf(req, sizeof(req), "open %s", app);
	if (iov.iov_len >= sizeof(req))
		errx(1, "%s: too long a name", app);
	memset(&cm, 0, sizeof(cm));
	cm.hdr.cmsg_level = SOL_SOCKET;
	cm.hdr.cmsg_type = SCM_RIGHTS;
	cm.hdr.cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(&cm.hdr), &wl, sizeof(wl));
	if (sendmsg(s, &msg, 0) < 0)
		err(1, "%s", SOCKET);
	close(wl);
	if ((f = fdopen(s, "r")) == NULL)
		err(1, "fdopen");
	setlinebuf(stdout);
	/* the daemon serves one request at a time */
	pfd.fd = s;
	pfd.events = POLLIN;
	if (poll(&pfd, 1, BUSY_SECS * 1000) == 0)
		printf("the Apple session is busy with another request; "
		    "waiting for it\n");
	while (fgets(line, sizeof(line), f) != NULL) {
		line[strcspn(line, "\n")] = '\0';
		if (strcmp(line, "ok") == 0)
			rc = 0;
		else if (strncmp(line, "error: ", 7) == 0) {
			warnx("%s", line + 7);
			/* (the first says the reason) */
			if (why[0] == '\0')
				strlcpy(why, line + 7, sizeof(why));
		} else
			printf("%s\n", line);
	}
	if (rc != 0 && why[0] == '\0') {
		strlcpy(why, "the darwin service stopped before it answered "
		    "(/var/log/messages)", sizeof(why));
		warnx("%s", why);
	}
	if (rc != 0)
		notify(app, why);
	return (rc);
}

int
main(int argc, char **argv)
{
	char name[256] = "", path[MAXPATHLEN], why[512];
	bool dflag = false, desktop;
	int ch, i;

	desktop = strcmp(getprogname(), "apple-desktop") == 0;
	/* (the daemon's -l has an argument, so this one is looked for first) */
	if (argc == 2 && !desktop && (strcmp(argv[1], "-l") == 0 ||
	    strcmp(argv[1], "--list") == 0))
		return (apps_list());
	if (argc == 2 && strcmp(argv[1], "--help") == 0) {
		usage(stdout);
		return (0);
	}
	while ((ch = getopt(argc, argv, "dhl:r:s:u:")) != -1)
		switch (ch) {
		case 'd':
			dflag = true;
			break;
		case 'h':
			usage(stdout);
			return (0);
		case 'l':
			libexec = optarg;
			break;
		case 'r':
			root = optarg;
			break;
		case 's':
			script = optarg;
			break;
		case 'u':
			user = optarg;
			break;
		default:
			usage(stderr);
			return (2);
		}
	argc -= optind;
	argv += optind;
	if (dflag)
		return (daemon_main());
	/* apple-desktop: the whole desktop (see the top) */
	if (desktop) {
		if (argc != 0) {
			usage(stderr);
			return (2);
		}
		return (client_main(NULL));
	}
	if (argc == 0) {
		usage(stderr);
		return (2);
	}
	/* (a name of several words needs no quotes) */
	for (i = 0; i < argc; i++)
		if ((i > 0 && strlcat(name, " ", sizeof(name)) >=
		    sizeof(name)) ||
		    strlcat(name, argv[i], sizeof(name)) >= sizeof(name))
			errx(1, "%s: too long a name", argv[i]);
	if (!app_find(name, path, sizeof(path), why, sizeof(why))) {
		warnx("%s", why);
		notify(name, why);
		return (1);
	}
	return (client_main(path));
}
