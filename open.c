/* open - open anything: files, URLs, magnet and mailto links, the clipboard.
 * A plumb(6)-style rules file holds the dispatch table. This file matches,
 * checks input, fetches, sandboxes web files and launches.
 * See LICENSE file for copyright and license details. */
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <limits.h>
#include <netdb.h>
#include <poll.h>
#include <regex.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#include <curl/curl.h>

#include "config.h"

#define LEN(a)   (sizeof(a) / sizeof((a)[0]))
#define BARE     '\001'  /* a bare $ in a lexed word: an expansion starts here */
#define NCAP     10      /* $0-$9 */
#define MAXREDO  4
#define ERRKEEP  300     /* stderr bytes a failed app's note keeps */
#define LATE     120     /* s after a start in which a failure still gets a note */
#define MAXFETCH 268435456

typedef struct { char *s; size_t n, cap; } Buf;
typedef struct { char **v; int n; } Vec;
typedef struct { char *name, *val; } Pair;

enum { V_IS, V_MATCHES, V_ISFILE, V_ISDIR, V_EXISTS, V_IN, V_GT, V_FETCH, V_ADD };
static const char *verbs[] = {
	"is", "matches", "isfile", "isdir", "exists", "in", "gt", "fetch", "add",
};
enum { A_START, A_CLIENT, A_TERM, A_RUN, A_REDO, A_NONE };
static const char *acts[] = { "start", "client", "term", "run", "redo", "none" };
enum { NOFIRE, FIRED, ENDED };

typedef struct { int line, neg, verb, narg; char *obj, **arg; } Pat;
typedef struct { int line, aline, np, act, nav; Pat *p; char **av; } Set;

typedef struct {
	char *data, *wdir, *src;
	Pair *attr; int nattr;         /* added: attr add */
	char *cap[NCAP], *file, *dir;
	int parsed; char *host, *ext;  /* computed, cached */
	char *mimepath, *mime;
	int probed; char *probe, *ctype, *clen;
	int fetched; char *fetchfile;
	char *mailto;
	int depth;
} Msg;

typedef struct { char *cap[NCAP], *file, *dir; int nattr; } Snap;

typedef struct {
	int web, blocked, fd;
	char addr[INET6_ADDRSTRLEN];
	curl_off_t got, max;
	char *cdname;
} Xfer;

static Set *sets;
static int nsets;
static Pair *vars;
static int nvars;
static int dry, verbose;
static char **dls;   /* download dirs this run made */
static int *dlused;
static int ndls;
static char *tmpdir;

static void cleanup(void);

/* ---- small helpers ------------------------------------------------------ */

static void
note(const char *msg)
{
	const char *cmd = getenv("NOTIFY_CMD");
	pid_t p;
	int nul;

	if (!cmd || !*cmd)
		cmd = "notify-send";
	if ((p = fork()) == 0) {
		if ((nul = open("/dev/null", O_RDWR)) >= 0) {
			dup2(nul, 0);
			dup2(nul, 1);
			dup2(nul, 2);
		}
		execlp(cmd, cmd, "-a", "open", "open", msg, (char *)NULL);
		_exit(127);
	}
	if (p > 0)
		waitpid(p, NULL, 0);
}

static void
die(const char *fmt, ...)
{
	char buf[1024];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(buf, sizeof buf, fmt, ap);
	va_end(ap);
	fprintf(stderr, "open: %s\n", buf);
	note(buf);
	exit(1);
}

static void *
xmalloc(size_t n)
{
	void *p = malloc(n ? n : 1);

	if (!p) {
		fputs("open: out of memory\n", stderr);
		exit(1);
	}
	return p;
}

static void *
xrealloc(void *p, size_t n)
{
	if (!(p = realloc(p, n ? n : 1))) {
		fputs("open: out of memory\n", stderr);
		exit(1);
	}
	return p;
}

static char *
xstrndup(const char *s, size_t n)
{
	char *d = xmalloc(n + 1);

	memcpy(d, s, n);
	d[n] = '\0';
	return d;
}

static char *
xstrdup(const char *s)
{
	return xstrndup(s, strlen(s));
}

static void
bput(Buf *b, const char *s, size_t n)
{
	if (b->n + n + 1 > b->cap) {
		b->cap = (b->n + n + 1) * 2;
		b->s = xrealloc(b->s, b->cap);
	}
	memcpy(b->s + b->n, s, n);
	b->n += n;
	b->s[b->n] = '\0';
}

static void
bputc(Buf *b, int c)
{
	char ch = c;

	bput(b, &ch, 1);
}

static char *
bdone(Buf *b)
{
	return b->s ? b->s : xstrdup("");
}

static char *
cat(const char *a, ...)
{
	Buf b = {0};
	va_list ap;
	const char *s;

	va_start(ap, a);
	for (s = a; s; s = va_arg(ap, const char *))
		bput(&b, s, strlen(s));
	va_end(ap);
	return bdone(&b);
}

static void
vpush(Vec *v, const char *s)
{
	v->v = xrealloc(v->v, (v->n + 2) * sizeof *v->v);
	v->v[v->n++] = xstrdup(s);
	v->v[v->n] = NULL;
}

/* push opt, then path twice: a bind at the same place */
static void
vbind(Vec *v, const char *opt, const char *path)
{
	vpush(v, opt);
	vpush(v, path);
	vpush(v, path);
}

static void
vsetenv(Vec *v, const char *name, const char *val)
{
	if (!val)
		return;
	vpush(v, "--setenv");
	vpush(v, name);
	vpush(v, val);
}

static char *
lower(char *s)
{
	char *p;

	for (p = s; *p; p++)
		*p = tolower((unsigned char)*p);
	return s;
}

static const char *
base(const char *s)
{
	const char *p = strrchr(s, '/');

	return p ? p + 1 : s;
}

static int
hexval(int c)
{
	return isdigit(c) ? c - '0' : tolower(c) - 'a' + 10;
}

/* %-decode n bytes; plus: '+' is a space (a query). %00 stays as it is. */
static char *
pdecode(const char *s, size_t n, int plus)
{
	Buf b = {0};
	size_t i;

	for (i = 0; i < n; i++) {
		if (s[i] == '%' && i + 2 < n && isxdigit((unsigned char)s[i + 1]) && isxdigit((unsigned char)s[i + 2]) &&
		    (s[i + 1] != '0' || s[i + 2] != '0')) {
			bputc(&b, hexval((unsigned char)s[i + 1]) * 16 + hexval((unsigned char)s[i + 2]));
			i += 2;
		} else if (plus && s[i] == '+') {
			bputc(&b, ' ');
		} else {
			bputc(&b, s[i]);
		}
	}
	return bdone(&b);
}

static int
hasctl(const char *s)
{
	for (; *s; s++)
		if ((unsigned char)*s < 0x20 || *s == 0x7f)
			return 1;
	return 0;
}

/* dir joined with p (unless p is absolute), . and .. and // cleaned */
static char *
cleanjoin(const char *dir, const char *p)
{
	char *s = p[0] == '/' ? xstrdup(p) : cat(dir, "/", p, NULL);
	char *out = xmalloc(strlen(s) + 2), *c = s;
	size_t n = 0, l;

	while (*c) {
		while (*c == '/')
			c++;
		if (!*c)
			break;
		l = strcspn(c, "/");
		if (l == 2 && c[0] == '.' && c[1] == '.') {
			while (n > 0 && out[--n] != '/')
				;
		} else if (l != 1 || c[0] != '.') {
			out[n++] = '/';
			memcpy(out + n, c, l);
			n += l;
		}
		c += l;
	}
	if (!n)
		out[n++] = '/';
	out[n] = '\0';
	free(s);
	return out;
}

static void
cloexec(int fd)
{
	fcntl(fd, F_SETFD, FD_CLOEXEC);
}

/* in a child before exec: close every fd above stderr, so nothing open
 * inherited (from Firefox, nnn, a pipe of ours) reaches the app or bwrap */
static void
closefds(void)
{
	struct dirent *e;
	DIR *d;
	int fds[256], n, i, fd;

	if (!(d = opendir("/proc/self/fd"))) {
		for (fd = 3; fd < 1024; fd++)
			close(fd);
		return;
	}
	do {   /* collect, then close: closing while reading the dir skips entries */
		rewinddir(d);
		for (n = 0; n < (int)LEN(fds) && (e = readdir(d));)
			if ((fd = atoi(e->d_name)) > 2 && fd != dirfd(d))
				fds[n++] = fd;
		for (i = 0; i < n; i++)
			close(fds[i]);
	} while (n == (int)LEN(fds));
	closedir(d);
}

/* run av, stdin and stderr /dev/null; its stdout, or NULL when it fails */
static char *
cmdout(char *const av[])
{
	Buf b = {0};
	char buf[4096];
	ssize_t n;
	pid_t pid;
	int p[2], st, nul;

	if (pipe(p))
		return NULL;
	if ((pid = fork()) < 0) {
		close(p[0]);
		close(p[1]);
		return NULL;
	}
	if (pid == 0) {
		if ((nul = open("/dev/null", O_RDWR)) >= 0) {
			dup2(nul, 0);
			dup2(nul, 2);
		}
		dup2(p[1], 1);
		close(p[0]);
		close(p[1]);
		execvp(av[0], av);
		_exit(127);
	}
	close(p[1]);
	while ((n = read(p[0], buf, sizeof buf)) != 0) {
		if (n < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		bput(&b, buf, n);
	}
	close(p[0]);
	while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
		;
	if (!WIFEXITED(st) || WEXITSTATUS(st)) {
		free(b.s);
		return NULL;
	}
	return bdone(&b);
}

/* fork + exec av, wait; its exit status (128+N for a signal) */
static int
waitrun(char *const av[])
{
	pid_t pid;
	int st;

	if ((pid = fork()) < 0)
		die("fork: %s", strerror(errno));
	if (pid == 0) {
		closefds();
		execvp(av[0], av);
		fprintf(stderr, "open: cannot run %s: %s\n", av[0], strerror(errno));
		_exit(127);
	}
	while (waitpid(pid, &st, 0) < 0)
		if (errno != EINTR)
			return 1;
	return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
}

static int
inpath(const char *cmd)
{
	const char *path = getenv("PATH");
	char *p, *dir, *f, *sv;
	int ok = 0;

	if (strchr(cmd, '/'))
		return access(cmd, X_OK) == 0;
	p = xstrdup(path ? path : "/usr/bin:/bin");
	for (dir = strtok_r(p, ":", &sv); dir && !ok; dir = strtok_r(NULL, ":", &sv)) {
		f = cat(dir, "/", cmd, NULL);
		ok = access(f, X_OK) == 0;
		free(f);
	}
	free(p);
	return ok;
}

/* ---- download dirs -------------------------------------------------------- */

static int
rmcb(const char *path, const struct stat *st, int flag, struct FTW *ftw)
{
	(void)st; (void)flag; (void)ftw;
	remove(path);
	return 0;
}

static void
rmtree(const char *path)
{
	nftw(path, rmcb, 16, FTW_PHYS | FTW_DEPTH);
}

/* $OPENER_TMPDIR: a 0700 directory of ours, else refuse. Sweeps dl.* > 24 h. */
static void
opentmp(void)
{
	const char *t = getenv("OPENER_TMPDIR"), *user = getenv("USER");
	char num[32], *p;
	struct stat st;
	struct dirent *e;
	DIR *d;
	time_t now = time(NULL);

	if (tmpdir)
		return;
	if (t && *t) {
		tmpdir = xstrdup(t);
	} else {
		if (!user || !*user || strchr(user, '/')) {
			snprintf(num, sizeof num, "%ld", (long)getuid());
			user = num;
		}
		tmpdir = cat("/tmp/opener-", user, NULL);
	}
	if (mkdir(tmpdir, 0700) && errno != EEXIST)
		die("cannot create temp dir: %s: %s", tmpdir, strerror(errno));
	if (lstat(tmpdir, &st) || !S_ISDIR(st.st_mode) || st.st_uid != getuid() ||
	    (st.st_mode & 077))
		die("unsafe temp dir: %s (want a directory of ours, mode 0700)", tmpdir);
	if (!(d = opendir(tmpdir)))
		return;
	while ((e = readdir(d))) {
		if (strncmp(e->d_name, "dl.", 3))
			continue;
		p = cat(tmpdir, "/", e->d_name, NULL);
		if (!lstat(p, &st) && S_ISDIR(st.st_mode) && now - st.st_mtime > 24 * 3600)
			rmtree(p);
		free(p);
	}
	closedir(d);
}

/* the download dir an argv word names (anywhere in it: file://D/x, --x=D/x), or -1 */
static int
dlof(const char *w)
{
	const char *p;
	size_t l;
	int i;

	for (i = 0; i < ndls; i++) {
		if (!dls[i])
			continue;
		l = strlen(dls[i]);
		for (p = w; (p = strstr(p, dls[i])); p++)
			if (p[l] == '/')
				return i;
	}
	return -1;
}

/* A download dir no action got is removed at exit; a used one waits for
 * the sweep (the viewer opens the path later). */
static void
cleanup(void)
{
	int i;

	for (i = 0; i < ndls; i++) {
		if (dls[i] && !dlused[i])
			rmtree(dls[i]);
		dls[i] = NULL;
	}
}

/* ---- addresses: open: links reach public hosts only ------------------------ */

static int
inrange(const unsigned char *a, const unsigned char *net, int bits)
{
	int i = 0;

	for (; bits >= 8; bits -= 8, i++)
		if (a[i] != net[i])
			return 0;
	return !bits || !((a[i] ^ net[i]) & (0xff << (8 - bits)));
}

/* OPEN_WEB_ALLOW: CIDR words that count as public (a test server, a LAN host) */
static int
allowed(int fam, const unsigned char *a)
{
	const char *env = getenv("OPEN_WEB_ALLOW");
	unsigned char n[16];
	char *s, *tok, *sl, *sv, *end;
	int ok = 0, max = fam == AF_INET ? 32 : 128;
	long bits;

	if (!env || !*env)
		return 0;
	s = xstrdup(env);
	for (tok = strtok_r(s, " ,\t", &sv); tok && !ok; tok = strtok_r(NULL, " ,\t", &sv)) {
		bits = max;
		if ((sl = strchr(tok, '/'))) {
			*sl++ = '\0';
			bits = strtol(sl, &end, 10);
			if (*end || bits < 0 || bits > max)
				continue;
		}
		if (inet_pton(fam, tok, n) == 1)
			ok = inrange(a, n, bits);
	}
	free(s);
	return ok;
}

static int
private4(const unsigned char *a)
{
	static const struct { unsigned char n[4]; int bits; } r[] = {
		{ { 0 }, 8 }, { { 10 }, 8 }, { { 100, 64 }, 10 }, { { 127 }, 8 },
		{ { 169, 254 }, 16 }, { { 172, 16 }, 12 }, { { 192, 0, 0 }, 24 },
		{ { 192, 168 }, 16 }, { { 198, 18 }, 15 }, { { 224 }, 4 }, { { 240 }, 4 },
	};
	size_t i;

	for (i = 0; i < LEN(r); i++)
		if (inrange(a, r[i].n, r[i].bits))
			return 1;
	return 0;
}

static int
public4(const unsigned char *a)
{
	return allowed(AF_INET, a) || !private4(a);
}

static int
public6(const unsigned char *a)
{
	static const unsigned char zero[12], mapped[12] = { [10] = 0xff, [11] = 0xff },
		nat64[12] = { 0, 0x64, 0xff, 0x9b }, nat64l[6] = { 0, 0x64, 0xff, 0x9b, 0, 1 },
		teredo[4] = { 0x20, 0x01, 0, 0 };

	if (!memcmp(a, mapped, 12))            /* ::ffff:0:0/96 */
		return public4(a + 12);
	if (allowed(AF_INET6, a))
		return 1;
	if (!memcmp(a, zero, 12))              /* ::, ::1, the old ::a.b.c.d */
		return 0;
	if ((a[0] & 0xfe) == 0xfc)             /* fc00::/7 */
		return 0;
	if (a[0] == 0xfe && (a[1] & 0x80))     /* fe80::/10, fec0::/10 */
		return 0;
	if (a[0] == 0xff)                      /* ff00::/8 */
		return 0;
	if (!memcmp(a, teredo, 4) || !memcmp(a, nat64l, 6))
		return 0;
	if (!memcmp(a, nat64, 12))             /* 64:ff9b::/96 */
		return !private4(a + 12);
	if (a[0] == 0x20 && a[1] == 0x02)      /* 2002::/16, 6to4 */
		return !private4(a + 2);
	return 1;
}

static int
ispublic(const struct sockaddr *sa)
{
	if (sa->sa_family == AF_INET)
		return public4((const unsigned char *)&((const struct sockaddr_in *)sa)->sin_addr);
	if (sa->sa_family == AF_INET6)
		return public6((const unsigned char *)&((const struct sockaddr_in6 *)sa)->sin6_addr);
	return 0;
}

static void
addrstr(const struct sockaddr *sa, char *out)
{
	const void *a = sa->sa_family == AF_INET
		? (const void *)&((const struct sockaddr_in *)sa)->sin_addr
		: (const void *)&((const struct sockaddr_in6 *)sa)->sin6_addr;

	if (!inet_ntop(sa->sa_family, a, out, INET6_ADDRSTRLEN))
		strcpy(out, "?");
}

/* ---- URLs ------------------------------------------------------------------ */

/* length of "scheme:" when s starts with a scheme open knows, else 0 */
static size_t
schemelen(const char *s)
{
	static const char *bare[] = { "magnet", "mailto", "open", "data" };
	size_t i = 1, j;

	if (!isalpha((unsigned char)*s))
		return 0;
	while (isalnum((unsigned char)s[i]) || s[i] == '+' || s[i] == '.' || s[i] == '-')
		i++;
	if (s[i] != ':')
		return 0;
	if (s[i + 1] == '/' && s[i + 2] == '/')
		return i + 1;
	for (j = 0; j < LEN(bare); j++)
		if (strlen(bare[j]) == i && !strncasecmp(s, bare[j], i))
			return i + 1;
	return 0;
}

static int
isurl(const char *s)
{
	size_t n = schemelen(s);

	return n && s[n] == '/' && s[n + 1] == '/';
}

static int
ishttp(const char *s)
{
	return !strncmp(s, "http://", 7) || !strncmp(s, "https://", 8);
}

/* the path of a URL: after the authority, up to ? or # */
static void
urlpath(const char *url, const char **p, size_t *n)
{
	const char *a = strstr(url, "://") + 3;

	a += strcspn(a, "/?#");
	*p = *a == '/' ? a : "";
	*n = strcspn(*p, "?#");
}

static char *
extof(const char *p, size_t n)
{
	const char *dot = NULL;
	size_t i;

	for (i = 0; i < n; i++) {
		if (p[i] == '/')
			dot = NULL;
		else if (p[i] == '.')
			dot = p + i;
	}
	return dot ? lower(xstrndup(dot + 1, p + n - dot - 1)) : xstrdup("");
}

/* host and ext from one parse of scheme://[userinfo@]host[:port][/path][?q][#f] */
static void
parse(Msg *m)
{
	const char *d = m->data, *a, *p;
	char *auth, *h;
	size_t n;

	if (m->parsed)
		return;
	m->parsed = 1;
	if (isurl(d)) {
		a = strstr(d, "://") + 3;
		auth = xstrndup(a, strcspn(a, "/?#"));
		h = strrchr(auth, '@');
		h = h ? h + 1 : auth;
		if (*h == '[') {
			h++;
			h[strcspn(h, "]")] = '\0';
		} else {
			h[strcspn(h, ":")] = '\0';
		}
		m->host = lower(xstrdup(h));
		free(auth);
		urlpath(d, &p, &n);
		m->ext = extof(p, n);
	} else {
		h = xstrndup(d, strcspn(d, "/"));
		h[strcspn(h, ":")] = '\0';
		m->host = lower(h);
		m->ext = extof(d, strlen(d));
	}
}

/* the %-decoded last path segment of a URL */
static char *
urlname(const char *url)
{
	const char *p, *s;
	size_t n;

	if (!strstr(url, "://"))
		return xstrdup("");
	urlpath(url, &p, &n);
	for (s = p + n; s > p && s[-1] != '/'; s--)
		;
	return pdecode(s, p + n - s, 0);
}

/* a download name open may use: no /, no control byte, no ., .., -x, .x */
static int
okname(const char *s)
{
	return s && *s && *s != '-' && *s != '.' && !strchr(s, '/') && !hasctl(s);
}

static int
crlf(const char *s)
{
	char *d;
	int r;

	if (strpbrk(s, "\r\n"))
		return 1;
	d = pdecode(s, strlen(s), 1);
	r = strpbrk(d, "\r\n") != NULL;
	free(d);
	return r;
}

/* mailto: the address and only to/cc/bcc/subject/body/in-reply-to: aerc
 * honors template=FILE (a template can {{exec}}) and account=. aerc cuts the
 * query at the first ? and decodes each key; so does this, then a kept pair
 * passes byte for byte. A line break in a header → refused. */
static char *
mailtofilter(const char *uri)
{
	static const char *keep[] = { "to", "cc", "bcc", "subject", "body", "in-reply-to" };
	const char *a = uri + 7, *q;
	size_t al = strcspn(a, "?"), pl, kl, i;
	char *addr = xstrndup(a, al), *pair, *k;
	Buf b = {0};
	int kept = 0;

	if (crlf(addr))
		die("mailto: a line break in the address");
	bput(&b, "mailto:", 7);
	bput(&b, addr, al);
	free(addr);
	if (a[al] != '?')
		return bdone(&b);
	for (q = a + al + 1;; q += pl + 1) {
		pl = strcspn(q, "&");
		pair = xstrndup(q, pl);
		if (!strchr(pair, ';')) {   /* old Go split on ; too */
			kl = strcspn(pair, "=");
			k = lower(pdecode(pair, kl, 1));
			for (i = 0; i < LEN(keep); i++) {
				if (strcmp(k, keep[i]))
					continue;
				if (strcmp(k, "body") && pair[kl] && crlf(pair + kl + 1))
					die("mailto: a line break in %s", k);
				bputc(&b, kept++ ? '&' : '?');
				bput(&b, pair, pl);
			}
			free(k);
		}
		free(pair);
		if (!q[pl])
			break;
	}
	return bdone(&b);
}

/* ---- libcurl: probe and fetch -------------------------------------------------- */

static int
isweb(Msg *m)
{
	return !strcmp(m->src, "web");
}

static curl_socket_t
opensock(void *u, curlsocktype purpose, struct curl_sockaddr *a)
{
	Xfer *x = u;
	int fd;

	(void)purpose;
	if (!ispublic(&a->addr)) {
		x->blocked = 1;
		addrstr(&a->addr, x->addr);
		return CURL_SOCKET_BAD;
	}
	if ((fd = socket(a->family, a->socktype, a->protocol)) >= 0)
		cloexec(fd);
	return fd;
}

static CURL *
mkcurl(const char *url, Xfer *x)
{
	static int up;
	CURL *c;

	if (!up && curl_global_init(CURL_GLOBAL_DEFAULT))
		die("libcurl init failed");
	up = 1;
	if (!(c = curl_easy_init()))
		die("libcurl init failed");
	curl_easy_setopt(c, CURLOPT_URL, url);
	curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, x->web ? "http,https" : "http,https,ftp,ftps");
	curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
	curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
	curl_easy_setopt(c, CURLOPT_MAXREDIRS, 5L);
	curl_easy_setopt(c, CURLOPT_PROXY, "");   /* no proxy, whatever the env says */
	curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(c, CURLOPT_FAILONERROR, 1L);
	curl_easy_setopt(c, CURLOPT_USERAGENT, "curl/" LIBCURL_VERSION);
	curl_easy_setopt(c, CURLOPT_HTTP_VERSION, (long)CURL_HTTP_VERSION_2TLS);   /* no QUIC */
	if (x->web) {
		curl_easy_setopt(c, CURLOPT_OPENSOCKETFUNCTION, opensock);
		curl_easy_setopt(c, CURLOPT_OPENSOCKETDATA, x);
	}
	return c;
}

static void
blocked(Xfer *x)
{
	if (x->blocked)
		die("open: link to a private address: %s", x->addr);
}

/* probe = the CURLcode of a HEAD, ctype = its content type, clen = its length */
static void
probe(Msg *m)
{
	Xfer x = {0};
	CURL *c;
	CURLcode rc;
	curl_off_t len = -1;
	char num[32], *ct = NULL;

	if (m->probed)
		return;
	m->probed = 1;
	m->probe = m->ctype = m->clen = "";
	if (!ishttp(m->data))
		return;
	x.web = isweb(m);
	c = mkcurl(m->data, &x);
	curl_easy_setopt(c, CURLOPT_NOBODY, 1L);
	curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 2L);
	curl_easy_setopt(c, CURLOPT_TIMEOUT, 10L);
	rc = curl_easy_perform(c);
	blocked(&x);
	snprintf(num, sizeof num, "%d", (int)rc);
	m->probe = xstrdup(num);
	m->clen = "0";
	if (rc == CURLE_OK) {
		if (!curl_easy_getinfo(c, CURLINFO_CONTENT_TYPE, &ct) && ct) {
			m->ctype = lower(xstrndup(ct, strcspn(ct, "; \t")));
		}
		if (!curl_easy_getinfo(c, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &len) && len > 0) {
			snprintf(num, sizeof num, "%lld", (long long)len);
			m->clen = xstrdup(num);
		}
	}
	curl_easy_cleanup(c);
}

static size_t
wcb(char *p, size_t sz, size_t n, void *u)
{
	Xfer *x = u;
	size_t len = sz * n, off = 0;
	ssize_t w;

	if ((x->got += len) > x->max)
		return 0;
	while (off < len) {
		if ((w = write(x->fd, p + off, len - off)) < 0) {
			if (errno == EINTR)
				continue;
			return 0;
		}
		off += w;
	}
	return len;
}

/* filename= of a Content-Disposition (filename*= ignored) */
static char *
cdname(const char *p, size_t n)
{
	char *s = xstrndup(p, n), *t = s, *res = NULL;
	Buf b = {0};

	while ((t = strchr(t, ';'))) {
		t++;
		t += strspn(t, " \t");
		if (strncasecmp(t, "filename=", 9))
			continue;
		t += 9;
		if (*t == '"') {
			for (t++; *t && *t != '"'; t++) {
				if (*t == '\\' && t[1])
					t++;
				bputc(&b, *t);
			}
		} else {
			for (; *t && !strchr("; \t\r\n", *t); t++)
				bputc(&b, *t);
		}
		res = bdone(&b);
		break;
	}
	free(s);
	return res;
}

static size_t
hcb(char *p, size_t sz, size_t n, void *u)
{
	Xfer *x = u;
	size_t len = sz * n;

	if (len >= 5 && !strncmp(p, "HTTP/", 5)) {   /* each response starts over */
		free(x->cdname);
		x->cdname = NULL;
	} else if (len > 20 && !strncasecmp(p, "content-disposition:", 20)) {
		free(x->cdname);
		x->cdname = cdname(p + 20, len - 20);
	}
	return len;
}

static curl_off_t
maxfetch(const char *v)
{
	char *e;
	long long n;

	if (!v || !*v)
		return MAXFETCH;
	errno = 0;
	n = strtoll(v, &e, 10);
	return errno || *e || n <= 0 ? MAXFETCH : n;
}

static const char *getvar(Msg *m, const char *name);

/* download url into a fresh D/NAME; NULL on any error */
static char *
fetch(Msg *m, const char *url)
{
	Xfer x = {0};
	CURL *c;
	CURLcode rc;
	char *d, *pay, *name, *dst, *eff = NULL;

	if (m->fetched)
		return m->fetchfile;
	m->fetched = 1;
	opentmp();
	d = cat(tmpdir, "/dl.XXXXXX", NULL);
	if (!mkdtemp(d))
		die("cannot make a download dir in %s: %s", tmpdir, strerror(errno));
	dls = xrealloc(dls, (ndls + 1) * sizeof *dls);
	dlused = xrealloc(dlused, (ndls + 1) * sizeof *dlused);
	dls[ndls] = d;
	dlused[ndls++] = 0;
	pay = cat(d, "/payload", NULL);
	if ((x.fd = open(pay, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600)) < 0)
		die("cannot create %s: %s", pay, strerror(errno));
	x.web = isweb(m);
	x.max = maxfetch(getvar(m, "OPEN_MAX_FETCH"));
	c = mkcurl(url, &x);
	curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
	curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1024L);
	curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 20L);
	curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, wcb);
	curl_easy_setopt(c, CURLOPT_WRITEDATA, &x);
	curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, hcb);
	curl_easy_setopt(c, CURLOPT_HEADERDATA, &x);
	rc = curl_easy_perform(c);
	close(x.fd);
	blocked(&x);
	if (rc != CURLE_OK) {
		curl_easy_cleanup(c);
		rmtree(d);
		dls[ndls - 1] = NULL;
		return NULL;
	}
	name = x.cdname;
	if (!name) {
		curl_easy_getinfo(c, CURLINFO_EFFECTIVE_URL, &eff);
		name = urlname(eff ? eff : url);
	}
	if (okname(name)) {
		dst = cat(d, "/", name, NULL);
		if (!rename(pay, dst))
			pay = dst;
	}
	curl_easy_cleanup(c);
	return m->fetchfile = pay;
}

/* open: links resolve to public addresses only (opensock checks each connect) */
static void
checkhost(const char *url)
{
	struct addrinfo hints = {0}, *res, *ai;
	Msg t = {0};

	t.data = (char *)url;
	parse(&t);
	hints.ai_socktype = SOCK_STREAM;
	if (!*t.host || getaddrinfo(t.host, NULL, &hints, &res))
		die("open: link to an unknown host: %s", t.host);
	for (ai = res; ai; ai = ai->ai_next)
		if (!ispublic(ai->ai_addr))
			die("open: link to a private address: %s", t.host);
	freeaddrinfo(res);
}

/* ---- rules file ------------------------------------------------------------------ */

/* split s into words: '…' quotes ('' = '), a bare $ → BARE; -1 = open quote */
static int
lex(const char *s, char ***wv, int *wc)
{
	char **v = NULL;
	int c = 0;
	Buf b;

	for (;;) {
		while (*s == ' ' || *s == '\t')
			s++;
		if (!*s)
			break;
		memset(&b, 0, sizeof b);
		while (*s && *s != ' ' && *s != '\t') {
			if (*s != '\'') {
				bputc(&b, *s == '$' ? BARE : *s);
				s++;
				continue;
			}
			for (s++;; s++) {
				if (!*s)
					return -1;
				if (*s == '\'') {
					if (s[1] != '\'')
						break;
					s++;
				}
				bputc(&b, *s);
			}
			s++;
		}
		v = xrealloc(v, (c + 1) * sizeof *v);
		v[c++] = bdone(&b);
	}
	*wv = v;
	*wc = c;
	return 0;
}

static char *
unbare(char *s)
{
	char *p;

	for (p = s; *p; p++)
		if (*p == BARE)
			*p = '$';
	return s;
}

static void
loadrules(const char *path)
{
	FILE *f;
	char *line = NULL, **w, *p;
	size_t cap = 0, n;
	ssize_t len;
	int ln = 0, cur = -1, wc, i, neg;
	Set *s;
	Pat *pt;
	Buf b;

	if (!(f = fopen(path, "r")))
		die("cannot read the rules: %s: %s", path, strerror(errno));
	for (;; ln++) {
		len = getline(&line, &cap, f);
		if (len >= 0 && len && line[len - 1] == '\n')
			line[--len] = '\0';
		p = len >= 0 ? line + strspn(line, " \t") : "";
		if (len < 0 || !*p || *p == '#') {   /* a set ends here */
			if (cur >= 0 && sets[cur].act < 0)
				die("rules:%d: a rule set without plumb", sets[cur].line);
			cur = -1;
			if (len < 0)
				break;
			continue;
		}
		n = strspn(line, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz_0123456789");
		if (n && !isdigit((unsigned char)line[0]) && line[n] == '=') {
			if (cur >= 0)
				die("rules:%d: NAME=value inside a rule set", ln + 1);
			if (lex(line + n + 1, &w, &wc))
				die("rules:%d: unclosed quote", ln + 1);
			memset(&b, 0, sizeof b);
			for (i = 0; i < wc; i++) {
				if (i)
					bputc(&b, ' ');
				bput(&b, w[i], strlen(w[i]));
			}
			vars = xrealloc(vars, (nvars + 1) * sizeof *vars);
			vars[nvars].name = xstrndup(line, n);
			vars[nvars++].val = unbare(bdone(&b));
			continue;
		}
		if (lex(line, &w, &wc))
			die("rules:%d: unclosed quote", ln + 1);
		if (cur < 0) {
			sets = xrealloc(sets, (nsets + 1) * sizeof *sets);
			cur = nsets++;
			memset(&sets[cur], 0, sizeof *sets);
			sets[cur].line = ln + 1;
			sets[cur].act = -1;
		}
		s = &sets[cur];
		if (s->act >= 0)
			die("rules:%d: a pattern after plumb", ln + 1);
		if (!strcmp(w[0], "plumb")) {
			if (wc < 2)
				die("rules:%d: plumb without an action", ln + 1);
			for (i = 0; i < (int)LEN(acts) && strcmp(w[1], acts[i]); i++)
				;
			if (i == (int)LEN(acts))
				die("rules:%d: unknown action: %s", ln + 1, w[1]);
			if (i == A_NONE ? wc != 2 : i == A_REDO ? wc != 3 : wc < 3)
				die("rules:%d: wrong argument count for %s", ln + 1, w[1]);
			s->act = i;
			s->aline = ln + 1;
			s->av = w + 2;
			s->nav = wc - 2;
			continue;
		}
		if (wc < 3)
			die("rules:%d: want OBJECT VERB ARG", ln + 1);
		neg = w[1][0] == '!';
		for (i = 0; i < (int)LEN(verbs) && strcmp(w[1] + neg, verbs[i]); i++)
			;
		if (i == (int)LEN(verbs))
			die("rules:%d: unknown verb: %s", ln + 1, w[1] + neg);
		if (i != V_IN && wc != 3)
			die("rules:%d: %s takes one argument", ln + 1, verbs[i]);
		if (neg && (i == V_FETCH || i == V_ADD))
			die("rules:%d: %s cannot be negated", ln + 1, verbs[i]);
		if (i == V_ADD && strcmp(w[0], "attr"))
			die("rules:%d: add needs the object attr", ln + 1);
		s->p = xrealloc(s->p, (s->np + 1) * sizeof *s->p);
		pt = &s->p[s->np++];
		pt->line = ln + 1;
		pt->obj = unbare(w[0]);
		pt->neg = neg;
		pt->verb = i;
		pt->arg = w + 2;
		pt->narg = wc - 2;
	}
	free(line);
	fclose(f);
}

/* ---- matching ----------------------------------------------------------------------- */

static const char *
getmime(Msg *m)
{
	char *path = m->file, *out, *av[7];
	struct stat st;

	if (!path) {
		path = cleanjoin(m->wdir, m->data);
		if (stat(path, &st)) {
			free(path);
			return "";
		}
	}
	if (m->mimepath && !strcmp(m->mimepath, path))
		return m->mime;
	av[0] = "file"; av[1] = "-b"; av[2] = "-L"; av[3] = "--mime-type";
	av[4] = "--"; av[5] = path; av[6] = NULL;
	out = cmdout(av);
	if (out) {
		out[strcspn(out, "; \t\r\n")] = '\0';
		lower(out);
	}
	if (!out || !strchr(out, '/')) {
		free(out);
		out = xstrdup("application/octet-stream");
	}
	m->mimepath = xstrdup(path);
	return m->mime = out;
}

static const char *
computed(Msg *m, const char *n)
{
	if (!strcmp(n, "host") || !strcmp(n, "ext")) {
		parse(m);
		return *n == 'h' ? m->host : m->ext;
	}
	if (!strcmp(n, "mime"))
		return getmime(m);
	if (!strcmp(n, "probe") || !strcmp(n, "ctype") || !strcmp(n, "clen")) {
		probe(m);
		return *n == 'p' ? m->probe : n[1] == 't' ? m->ctype : m->clen;
	}
	if (!strcmp(n, "mailto") && !strncmp(m->data, "mailto:", 7)) {
		if (!m->mailto)
			m->mailto = mailtofilter(m->data);
		return m->mailto;
	}
	return NULL;
}

static const char *
field(Msg *m, const char *n)
{
	if (!strcmp(n, "data"))
		return m->data;
	if (!strcmp(n, "wdir"))
		return m->wdir;
	if (!strcmp(n, "src"))
		return m->src;
	return NULL;
}

static const char *
attr(Msg *m, const char *n)
{
	int i;

	for (i = m->nattr - 1; i >= 0; i--)
		if (!strcmp(m->attr[i].name, n))
			return m->attr[i].val;
	return computed(m, n);
}

/* $0-$9, $file, $dir → data, wdir, src → attributes → environment → NAME=value */
static const char *
getvar(Msg *m, const char *n)
{
	const char *v;
	int i;

	if (isdigit((unsigned char)n[0]) && !n[1])
		return m->cap[n[0] - '0'];
	if (!strcmp(n, "file"))
		return m->file;
	if (!strcmp(n, "dir"))
		return m->dir;
	if ((v = field(m, n)) || (v = attr(m, n)) || (v = getenv(n)))
		return v;
	for (i = nvars - 1; i >= 0; i--)
		if (!strcmp(vars[i].name, n))
			return vars[i].val;
	return NULL;
}

/* expand the BARE $NAMEs of w; an unset one is an error in an action */
static char *
expand(Msg *m, const char *w, int line, int strict)
{
	Buf b = {0};
	const char *s, *e, *v;
	char *name;

	for (s = w; *s; s++) {
		if (*s != BARE) {
			bputc(&b, *s);
			continue;
		}
		e = s + 1;
		if (isdigit((unsigned char)*e))
			e++;
		else if (isalpha((unsigned char)*e) || *e == '_')
			while (isalnum((unsigned char)*e) || *e == '_')
				e++;
		if (e == s + 1) {
			bputc(&b, '$');
			continue;
		}
		name = xstrndup(s + 1, e - s - 1);
		if (!(v = getvar(m, name)) && strict)
			die("rules:%d: $%s unset", line, name);
		if (v)
			bput(&b, v, strlen(v));
		free(name);
		s = e - 1;
	}
	return bdone(&b);
}

static const char *
object(Msg *m, const char *n, const char *arg)
{
	const char *v;

	if (!strcmp(n, "arg"))
		return arg ? arg : "";
	if ((v = field(m, n)) || (v = attr(m, n)))
		return v;
	return "";
}

static int
num(const char *s, long long *v)
{
	char *e;

	errno = 0;
	*v = strtoll(s, &e, 10);
	return *s && !errno && !*e;
}

static int
matches(Msg *m, Pat *p, const char *o, const char *re)
{
	regmatch_t pm[NCAP];
	regex_t rx;
	char err[128];
	size_t i;
	int rc, r;

	if ((rc = regcomp(&rx, re, REG_EXTENDED))) {
		regerror(rc, &rx, err, sizeof err);
		die("rules:%d: bad regex: %s", p->line, err);
	}
	r = !regexec(&rx, o, NCAP, pm, 0) && pm[0].rm_so == 0 &&
		(size_t)pm[0].rm_eo == strlen(o);
	if (r && !p->neg)
		for (i = 0; i < NCAP; i++)
			m->cap[i] = i > rx.re_nsub ? NULL : pm[i].rm_so < 0 ? ""
				: xstrndup(o + pm[i].rm_so, pm[i].rm_eo - pm[i].rm_so);
	regfree(&rx);
	return r;
}

/* object == w, or object ends in .w */
static int
inword(const char *o, const char *w)
{
	size_t lo = strlen(o), lw = strlen(w);

	return !strcmp(o, w) || (lo > lw && o[lo - lw - 1] == '.' && !strcmp(o + lo - lw, w));
}

static int
pattern(Msg *m, Pat *p)
{
	const char *o;
	char *a = NULL, *w, *tok, *sv, *f, *eq;
	struct stat st;
	long long x, y;
	int r = 0, i;

	if (p->verb != V_IN)
		a = expand(m, p->arg[0], p->line, 0);
	o = object(m, p->obj, a);
	switch (p->verb) {
	case V_IS:
		r = !strcmp(o, a);
		break;
	case V_MATCHES:
		r = matches(m, p, o, a);
		break;
	case V_ISFILE:
	case V_ISDIR:
	case V_EXISTS:
		if (!*a)
			break;
		f = cleanjoin(m->wdir, a);
		if (!stat(f, &st))
			r = p->verb == V_EXISTS || (p->verb == V_ISDIR) == !!S_ISDIR(st.st_mode);
		if (r && !p->neg) {
			if (S_ISDIR(st.st_mode))
				m->dir = f;
			else
				m->file = f;
		}
		break;
	case V_IN:
		for (i = 0; i < p->narg && !r; i++) {
			w = expand(m, p->arg[i], p->line, 0);
			for (tok = strtok_r(w, " \t", &sv); tok && !r; tok = strtok_r(NULL, " \t", &sv))
				r = inword(o, tok);
			free(w);
		}
		break;
	case V_GT:
		r = num(o, &x) && num(a, &y) && x > y;
		break;
	case V_FETCH:
		if ((f = fetch(m, a)))
			m->file = f;
		return f != NULL;
	case V_ADD:
		if (!(eq = strchr(a, '=')) || eq == a)
			die("rules:%d: attr add wants NAME=value", p->line);
		m->attr = xrealloc(m->attr, (m->nattr + 1) * sizeof *m->attr);
		m->attr[m->nattr].name = xstrndup(a, eq - a);
		m->attr[m->nattr++].val = xstrdup(eq + 1);
		return 1;
	}
	return p->neg ? !r : r;
}

/* ---- launching ------------------------------------------------------------------------ */

static int
interm(void)
{
	pid_t fg;

	if (!isatty(0) || !isatty(1))
		return 0;
	fg = tcgetpgrp(0);
	return fg >= 0 && fg == getpgrp();
}

/* start: A setsids and forks B = the app (stdin/stdout /dev/null, stderr a
 * pipe A drains, keeping ERRKEEP bytes). When B exits, A reports status +
 * bytes. With grace, open waits 0.5 s for that report: a quick failure
 * (no display, a profile lock) fails loudly, never a silent exit 0. A
 * failure after that (mpv: the stream answers 403) finds the report pipe
 * closed, so A sends the note itself, for LATE s: a later exit ends a
 * session, it is no failed start. */
static void
launch(char **av, const char *name, int grace)
{
	char keep[ERRKEEP], buf[4096], rep[sizeof(int) + ERRKEEP + 1];
	char msg[ERRKEEP + 128];
	size_t nk = 0;
	ssize_t n;
	int rp[2], ep[2], nul, st = 0, reaped = 0, eof = 0, pr, status, late = LATE;
	struct pollfd pf;
	time_t t0;
	pid_t a, b;

#ifdef OPENTEST
	if (getenv("OPEN_LATE"))
		late = atoi(getenv("OPEN_LATE"));
#endif

	if (pipe(rp))
		die("pipe: %s", strerror(errno));
	cloexec(rp[0]);
	cloexec(rp[1]);
	if ((a = fork()) < 0)
		die("fork: %s", strerror(errno));
	if (a == 0) {
		close(rp[0]);
		setsid();
		signal(SIGPIPE, SIG_IGN);
		nul = open("/dev/null", O_RDWR);
		if (pipe(ep))
			_exit(1);
		cloexec(ep[0]);
		t0 = time(NULL);
		if ((b = fork()) == 0) {
			signal(SIGPIPE, SIG_DFL);
			dup2(nul, 0);
			dup2(nul, 1);
			dup2(ep[1], 2);
			closefds();
			execvp(av[0], av);
			fputs(strerror(errno), stderr);
			_exit(127);
		}
		close(ep[1]);
		dup2(nul, 0);
		dup2(nul, 1);
		dup2(nul, 2);
		if (b < 0) {
			status = 127;
			memcpy(rep, &status, sizeof status);
			memcpy(rep + sizeof status, "fork failed", 11);
			if (write(rp[1], rep, sizeof status + 11) < 0) {
				/* open is gone */
			}
			_exit(1);
		}
		/* drain until EOF: B's children may hold its stderr, and a write
		 * to a closed pipe would kill them */
		while (!eof) {
			pf.fd = ep[0];
			pf.events = POLLIN;
			pr = poll(&pf, 1, reaped ? -1 : 50);
			if (pr > 0) {
				if ((n = read(ep[0], buf, sizeof buf)) > 0) {
					if ((size_t)n > ERRKEEP - nk)
						n = ERRKEEP - nk;
					memcpy(keep + nk, buf, n);
					nk += n;
					continue;
				}
				if (n == 0 || errno != EINTR)
					eof = 1;
			}
			if (!reaped && (eof || pr == 0) && waitpid(b, &st, eof ? 0 : WNOHANG) == b) {
				reaped = 1;
				/* the bytes B wrote just before its exit */
				pf.fd = ep[0];
				while (!eof && nk < ERRKEEP && poll(&pf, 1, 0) > 0) {
					if ((n = read(ep[0], keep + nk, ERRKEEP - nk)) <= 0)
						eof = 1;
					else
						nk += n;
				}
				status = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
				memcpy(rep, &status, sizeof status);
				memcpy(rep + sizeof status, keep, nk);
				if (write(rp[1], rep, sizeof status + nk) < 0 && status
				    && time(NULL) - t0 < late) {
					/* open waits no more: the note is ours */
					while (nk && keep[nk - 1] == '\n')
						nk--;
					if (nk)
						snprintf(msg, sizeof msg, "'%s' failed: %.*s", name, (int)nk, keep);
					else
						snprintf(msg, sizeof msg, "'%s' failed: exit status %d", name, status);
					note(msg);
				}
				close(rp[1]);
			}
		}
		_exit(0);
	}
	close(rp[1]);
	pf.fd = rp[0];
	pf.events = POLLIN;
	if (grace && poll(&pf, 1, 500) > 0 && (n = read(rp[0], rep, sizeof rep - 1)) >= (ssize_t)sizeof status) {
		memcpy(&status, rep, sizeof status);
		rep[n] = '\0';
		if (status) {
			for (n--; n >= (ssize_t)sizeof status && rep[n] == '\n'; n--)
				rep[n] = '\0';
			die("'%s' failed: %s", name, rep + sizeof status);
		}
	}
	close(rp[0]);
}

/* A running CMD of ours: take its session env (the D-Bus bus, the display)
 * so the URL goes over its remote, not into a second instance. */
static int
borrow(const char *cmd)
{
	static const char *keys[] = {
		"DBUS_SESSION_BUS_ADDRESS=", "DISPLAY=", "XAUTHORITY=", "XDG_RUNTIME_DIR=",
	};
	const char *want = base(cmd);
	char p[300], exe[PATH_MAX], comm[32], *env, *kv, *eq;
	struct dirent *e;
	struct stat st;
	FILE *f;
	DIR *d;
	Buf b;
	ssize_t n;
	size_t i, l;
	int hit;

	if (!(d = opendir("/proc")))
		return 0;
	while ((e = readdir(d))) {
		if (!isdigit((unsigned char)e->d_name[0]) || atol(e->d_name) == (long)getpid())
			continue;
		snprintf(p, sizeof p, "/proc/%s", e->d_name);
		if (stat(p, &st) || st.st_uid != getuid())
			continue;
		snprintf(p, sizeof p, "/proc/%s/exe", e->d_name);
		if ((n = readlink(p, exe, sizeof exe - 1)) > 0) {
			exe[n] = '\0';
			if ((l = strlen(exe)) > 10 && !strcmp(exe + l - 10, " (deleted)"))
				exe[l - 10] = '\0';
			hit = !strcmp(base(exe), want);
		} else {
			snprintf(p, sizeof p, "/proc/%s/comm", e->d_name);
			if (!(f = fopen(p, "r")))
				continue;
			hit = fgets(comm, sizeof comm, f) != NULL;
			fclose(f);
			comm[strcspn(comm, "\n")] = '\0';
			hit = hit && !strncmp(comm, want, 15) && strlen(comm) == (strlen(want) < 15 ? strlen(want) : 15);
		}
		if (!hit)
			continue;
		snprintf(p, sizeof p, "/proc/%s/environ", e->d_name);
		if (!(f = fopen(p, "r")))
			continue;
		memset(&b, 0, sizeof b);
		while ((n = fread(exe, 1, sizeof exe, f)) > 0)
			bput(&b, exe, n);
		fclose(f);
		snprintf(p, sizeof p, "/proc/%s", e->d_name);
		if (!b.s || stat(p, &st) || st.st_uid != getuid()) {   /* the pid was reused */
			free(b.s);
			continue;
		}
		for (env = b.s; env < b.s + b.n; env += strlen(env) + 1)
			for (i = 0; i < LEN(keys); i++)
				if (!strncmp(env, keys[i], strlen(keys[i]))) {
					kv = xstrdup(env);
					eq = strchr(kv, '=');
					*eq = '\0';
					setenv(kv, eq + 1, 1);
					free(kv);
				}
		free(b.s);
		closedir(d);
		return 1;
	}
	closedir(d);
	return 0;
}

/* bwrap argv for a viewer of a web file: no network, no home, no /run */
static char **
sandbox(char **av, int term, int here)
{
	static const char *base_args[] = {
		"bwrap", "--unshare-all", "--die-with-parent", "--clearenv",
		"--ro-bind", "/usr", "/usr", "--symlink", "usr/bin", "/bin",
		"--symlink", "usr/bin", "/sbin", "--symlink", "usr/lib", "/lib",
		"--symlink", "usr/lib", "/lib64", "--ro-bind", "/etc", "/etc",
		"--ro-bind-try", "/var/cache/fontconfig", "/var/cache/fontconfig",
		"--dev", "/dev", "--proc", "/proc", "--tmpfs", "/tmp",
	};
	const char *home = getenv("HOME"), *disp = getenv("DISPLAY"),
		*xa = getenv("XAUTHORITY"), *rt = getenv("XDG_RUNTIME_DIR"),
		*lang = getenv("LANG"), *ti = TIOCSTI_PATH, *chdir = NULL;
	char tb[8] = "", *s;
	size_t i;
	int j, k, sound = 0;
	FILE *f;
	Vec v = {0};

#ifdef OPENTEST
	if (getenv("OPENTEST_TIOCSTI"))
		ti = getenv("OPENTEST_TIOCSTI");
#endif
	if (!inpath("bwrap"))
		die("bwrap is missing: a web file never opens unsandboxed");
	if (term) {
		if ((f = fopen(ti, "r"))) {
			if (!fgets(tb, sizeof tb, f))
				tb[0] = '\0';
			fclose(f);
		}
		if (tb[0] != '0')
			die("TIOCSTI is on (%s): no terminal app for a web file", ti);
	}
	for (i = 0; i < LEN(base_args); i++)
		vpush(&v, base_args[i]);
	if (home && *home && strcmp(home, "/")) {
		vpush(&v, "--tmpfs");
		vpush(&v, home);
	}
	for (j = 0; av[j]; j++) {   /* the download dirs, read-only */
		if ((k = dlof(av[j])) < 0)
			continue;
		vbind(&v, "--ro-bind", dls[k]);
		if (!chdir)
			chdir = dls[k];
	}
	if (disp && disp[0] == ':') {
		snprintf(tb, sizeof tb, "%.*s", (int)strcspn(disp + 1, "."), disp + 1);
		s = cat("/tmp/.X11-unix/X", tb, NULL);
		vbind(&v, "--ro-bind-try", s);
		free(s);
	}
	if (xa && *xa)
		vbind(&v, "--ro-bind-try", xa);
	for (i = 0; i < LEN(sandbox_binds); i++) {
		s = !strncmp(sandbox_binds[i], "~/", 2) && home
			? cat(home, sandbox_binds[i] + 1, NULL) : xstrdup(sandbox_binds[i]);
		vbind(&v, "--ro-bind-try", s);
		free(s);
	}
	for (i = 0; i < LEN(sandbox_hide); i++) {
		if (access(sandbox_hide[i], F_OK))
			continue;
		vpush(&v, "--ro-bind");
		vpush(&v, "/dev/null");
		vpush(&v, sandbox_hide[i]);
	}
	for (i = 0; i < LEN(sandbox_sound); i++)
		sound |= !strcmp(base(av[0]), sandbox_sound[i]);
	if (sound && rt && *rt) {
		s = cat(rt, "/pipewire-0", NULL);
		vbind(&v, "--ro-bind-try", s);
		free(s);
		s = cat(rt, "/pulse/native", NULL);
		vbind(&v, "--ro-bind-try", s);
		free(s);
		vsetenv(&v, "XDG_RUNTIME_DIR", rt);
	}
#ifdef OPENTEST
	if ((s = getenv("OPENTEST_BIND")))
		vbind(&v, "--ro-bind", s);
#endif
	vsetenv(&v, "PATH", "/usr/bin");
	vsetenv(&v, "HOME", home);
	vsetenv(&v, "DISPLAY", disp);
	vsetenv(&v, "XAUTHORITY", xa);
	vsetenv(&v, "LANG", lang);
	if (term)
		vsetenv(&v, "TERM", here ? getenv("TERM") : TMUX_TERM);
	if (chdir) {
		vpush(&v, "--chdir");
		vpush(&v, chdir);
	}
	vpush(&v, "--");
	vpush(&v, av[0]);
	for (i = 0; i < LEN(sandbox_args); i++)
		if (!strcmp(base(av[0]), sandbox_args[i][0]))
			vpush(&v, sandbox_args[i][1]);
	for (j = 1; av[j]; j++)
		vpush(&v, av[j]);
	return v.v;
}

static void
say(FILE *f, const char *label, char **av)
{
	int i;

	fputs(label, f);
	for (i = 0; av[i]; i++)
		fprintf(f, " %s", av[i]);
	fputc('\n', f);
}

/* tmux window name: the program, plus the file it opens (nvim:notes.md) */
static char *
termname(char **av)
{
	struct stat st;
	int n = 0;

	while (av[n])
		n++;
	if (n > 1 && !stat(av[n - 1], &st))
		return cat(base(av[0]), ":", base(av[n - 1]), NULL);
	return xstrdup(base(av[0]));
}

static void
perform(Msg *m, int act, char **av)
{
	char **cmd = av, *label, *name = NULL;
	int i, sb = 0, here = act == A_TERM && interm();
	Vec v = {0};

	for (i = 0; av[i]; i++)
		if (dlof(av[i]) >= 0) {
			dlused[dlof(av[i])] = 1;
			sb = isweb(m);
		}
	if (sb && act == A_CLIENT)   /* a browser opens web files at their URL */
		die("a web file never opens as a file in %s", av[0]);
	if ((act == A_RUN || (act == A_TERM && !here)) && !inpath(act == A_RUN ? av[0] : "tmux-open"))
		die("cannot run %s: command not found", act == A_RUN ? av[0] : "tmux-open");
	if (act == A_TERM && !here)
		name = termname(av);
	if (sb)
		cmd = sandbox(av, act == A_TERM, here);
	label = act == A_TERM ? (here ? xstrdup("term-here") : cat("term-tmux(", name, ")", NULL))
		: xstrdup(acts[act]);
	if (sb)
		label = cat(label, "[sandbox]", NULL);
	if (dry) {
		say(stdout, label, av);
		if (verbose && sb)
			say(stderr, "open: sandbox:", cmd);
		fflush(stdout);
		return;
	}
	if (verbose && sb)
		say(stderr, "open: sandbox:", cmd);
	switch (act) {
	case A_START:
		launch(cmd, av[0], 1);
		break;
	case A_CLIENT:
		launch(cmd, av[0], !borrow(av[0]));
		break;
	case A_TERM:
		if (here) {
			cleanup();
			closefds();
			execvp(cmd[0], cmd);
			die("cannot run %s: %s", cmd[0], strerror(errno));
		}
		vpush(&v, "tmux-open");
		vpush(&v, name);
		for (i = 0; cmd[i]; i++)
			vpush(&v, cmd[i]);
		exit(waitrun(v.v));
	case A_RUN:
		exit(waitrun(cmd));
	}
}

static int plumbmsg(Msg *m);

static int
action(Msg *m, Set *s)
{
	char **av;
	Msg n;
	int i;

	if (verbose)
		fprintf(stderr, "rules:%d\n", s->line);
	if (s->act == A_NONE)
		return ENDED;
	av = xmalloc((s->nav + 1) * sizeof *av);
	for (i = 0; i < s->nav; i++)
		av[i] = expand(m, s->av[i], s->aline, 1);
	av[i] = NULL;
	if (!*av[0])
		die("rules:%d: an empty command", s->aline);
	if (s->act != A_REDO) {
		perform(m, s->act, av);
		return FIRED;
	}
	if (m->depth >= MAXREDO)
		die("rules:%d: redo deeper than %d", s->aline, MAXREDO);
	memset(&n, 0, sizeof n);
	n.data = av[0];
	n.wdir = m->wdir;
	n.src = m->src;
	n.depth = m->depth + 1;
	n.nattr = m->nattr;
	n.attr = xmalloc((m->nattr + 1) * sizeof *n.attr);
	memcpy(n.attr, m->attr, m->nattr * sizeof *n.attr);
	return plumbmsg(&n) ? FIRED : NOFIRE;
}

/* the first set whose patterns all match fires; 1 = something fired */
static int
plumbmsg(Msg *m)
{
	Snap sn;
	int i, j, ok, r;

	for (i = 0; i < nsets; i++) {
		memcpy(sn.cap, m->cap, sizeof sn.cap);
		sn.file = m->file;
		sn.dir = m->dir;
		sn.nattr = m->nattr;
		for (ok = 1, j = 0; ok && j < sets[i].np; j++)
			ok = pattern(m, &sets[i].p[j]);
		if (ok && (r = action(m, &sets[i])) != NOFIRE)
			return r == FIRED;
		memcpy(m->cap, sn.cap, sizeof sn.cap);
		m->file = sn.file;
		m->dir = sn.dir;
		m->nattr = sn.nattr;
	}
	return 0;
}

/* ---- input --------------------------------------------------------------------------------- */

/* first non-blank line, CR dropped, matching quotes stripped; a non-URL loses
 * its \  and \\ escapes and gets ~ expanded; a scheme is lowercased */
static char *
normalize(const char *in)
{
	const char *s = in, *home = getenv("HOME");
	char *line = NULL, *t, *o;
	size_t n, k, sl;

	for (;;) {
		n = strcspn(s, "\n");
		for (k = 0; k < n && isspace((unsigned char)s[k]); k++)
			;
		if (k < n) {
			line = xstrndup(s, n);
			break;
		}
		if (!s[n])
			return xstrdup("");
		s += n + 1;
	}
	n = strlen(line);
	if (n && line[n - 1] == '\r')
		line[--n] = '\0';
	if (n >= 2 && (line[0] == '"' || line[0] == '\'') && line[n - 1] == line[0]) {
		memmove(line, line + 1, n - 2);
		line[n - 2] = '\0';
	}
	if ((sl = schemelen(line))) {
		for (k = 0; k < sl; k++)
			line[k] = tolower((unsigned char)line[k]);
		return line;
	}
	for (t = o = line; *t; t++) {
		if (*t == '\\' && (t[1] == ' ' || t[1] == '\\'))
			t++;
		*o++ = *t;
	}
	*o = '\0';
	if (home && (!strcmp(line, "~") || !strncmp(line, "~/", 2))) {
		t = cat(home, line + 1, NULL);
		free(line);
		line = t;
	}
	return line;
}

/* file://HOST/PATH → PATH; HOST empty, localhost or ours */
static char *
filepath(const char *url)
{
	const char *h = url + 7, *p = h + strcspn(h, "/");
	char host[256], *path, *r;
	size_t hl = p - h;

	if (hl && !(hl == 9 && !strncasecmp(h, "localhost", 9)) &&
	    !(gethostname(host, sizeof host) == 0 && strlen(host) == hl && !strncasecmp(h, host, hl)))
		die("a file:// URL for another host: %.*s", (int)hl, h);
	path = pdecode(p, strlen(p), 0);
	r = cleanjoin("/", path);
	free(path);
	return r;
}

/* open:X from a web page: X must be an http(s), magnet or mailto URL to a
 * public host; src becomes web */
static char *
unwrap(const char *in)
{
	const char *r = in + 5, *p;
	char *x;
	size_t sl, k;

	for (p = r; (p = strchr(p, '%')); p++)
		if ((p[1] == '0' || p[1] == '1') && isxdigit((unsigned char)p[2]))
			die("open: link with control characters");
		else if (p[1] == '7' && (p[2] == 'f' || p[2] == 'F'))
			die("open: link with control characters");
	x = pdecode(r, strlen(r), 0);
	if (hasctl(x))
		die("open: link with control characters");
	if ((sl = schemelen(x)))
		for (k = 0; k < sl; k++)
			x[k] = tolower((unsigned char)x[k]);
	if (!ishttp(x) && strncmp(x, "magnet:", 7) && strncmp(x, "mailto:", 7))
		die("open: link without a URL: %s", x);
	if (ishttp(x))
		checkhost(x);
	return x;
}

/* no DISPLAY: tmux's session env in a pane that outlived an X restart, else
 * the first live X socket (one seat) */
static void
display(void)
{
	static const char *keys[] = { "DISPLAY=", "XAUTHORITY=", "DBUS_SESSION_BUS_ADDRESS=" };
	char *av[] = { "tmux", "show-environment", NULL }, *out, *l, *sv, *eq, *xa;
	const char *home = getenv("HOME");
	struct dirent *e;
	struct stat st;
	DIR *d;
	size_t i;
	long best = -1, nr;
	char sock[64];

	if (getenv("DISPLAY") && *getenv("DISPLAY"))
		return;
	if (getenv("TMUX_PANE") && (out = cmdout(av))) {
		for (l = strtok_r(out, "\n", &sv); l; l = strtok_r(NULL, "\n", &sv))
			for (i = 0; i < LEN(keys); i++)
				if (!strncmp(l, keys[i], strlen(keys[i]))) {
					eq = strchr(l, '=');
					*eq = '\0';
					setenv(l, eq + 1, 1);
				}
		free(out);
		if (getenv("DISPLAY") && *getenv("DISPLAY"))
			return;
	}
	if (!(d = opendir("/tmp/.X11-unix")))
		return;
	while ((e = readdir(d))) {
		if (e->d_name[0] != 'X' || !isdigit((unsigned char)e->d_name[1]))
			continue;
		nr = atol(e->d_name + 1);
		snprintf(sock, sizeof sock, "/tmp/.X11-unix/X%ld", nr);
		if (!stat(sock, &st) && S_ISSOCK(st.st_mode) && (best < 0 || nr < best))
			best = nr;
	}
	closedir(d);
	if (best < 0)
		return;
	snprintf(sock, sizeof sock, ":%ld", best);
	setenv("DISPLAY", sock, 1);
	if ((!getenv("XAUTHORITY") || !*getenv("XAUTHORITY")) && home) {
		xa = cat(home, "/.Xauthority", NULL);
		if (!access(xa, R_OK))
			setenv("XAUTHORITY", xa, 1);
		free(xa);
	}
}

static char *
selection(const char *which)
{
	const char *clip = getenv("CLIP_CMD");
	char *av[6], *s;

	av[0] = (char *)(clip && *clip ? clip : "xclip");
	av[1] = "-o"; av[2] = "-selection"; av[3] = (char *)which;
	av[4] = "-rmlastnl"; av[5] = NULL;
	if ((s = cmdout(av)) && !*s) {
		free(s);
		s = NULL;
	}
	return s;
}

static void
usage(void)
{
	fputs("usage: open [-n] [-v] [-d DIR] [-c|-p] [TARGET]\n"
	      "       open [-n] -g [DIR|FILE]\n", stderr);
	exit(2);
}

int
main(int argc, char *argv[])
{
	const char *rules = getenv("OPEN_RULES"), *cfg = getenv("XDG_CONFIG_HOME"),
		*home = getenv("HOME"), *gui;
	char cwd[PATH_MAX], *wdir, *target = NULL, *data, *p, *rp, *av[3];
	char *line = NULL;
	size_t cap = 0;
	ssize_t n;
	int c, mode = 'c', g = 0;
	struct stat st;
	Msg m;

#ifdef OPENTEST
	if (argc == 3 && !strcmp(argv[1], "public")) {
		struct sockaddr_in6 s6 = {0};
		struct sockaddr_in s4 = {0};
		if (inet_pton(AF_INET, argv[2], &s4.sin_addr) == 1) {
			s4.sin_family = AF_INET;
			puts(ispublic((struct sockaddr *)&s4) ? "yes" : "no");
		} else if (inet_pton(AF_INET6, argv[2], &s6.sin6_addr) == 1) {
			s6.sin6_family = AF_INET6;
			puts(ispublic((struct sockaddr *)&s6) ? "yes" : "no");
		} else {
			return 2;
		}
		return 0;
	}
#endif
	if (!getcwd(cwd, sizeof cwd))
		strcpy(cwd, "/");
	wdir = cwd;
	while ((c = getopt(argc, argv, "+nvcpgd:h")) != -1) {
		switch (c) {
		case 'n': dry = 1; break;
		case 'v': verbose = 1; break;
		case 'c': case 'p': mode = c; break;
		case 'g': g = 1; break;
		case 'd': wdir = optarg; break;
		default: usage();
		}
	}
	if (argc - optind > 1)
		die("pass one target only");
	wdir = cleanjoin(cwd, wdir);
	atexit(cleanup);
	display();

	if (g) {   /* the GUI file manager: no rules */
		p = argc > optind ? normalize(argv[optind]) : xstrdup(wdir);
		p = cleanjoin(wdir, *p ? p : wdir);
		if (stat(p, &st) || !S_ISDIR(st.st_mode)) {
			if ((rp = strrchr(p, '/')))
				*(rp == p ? rp + 1 : rp) = '\0';
			if (stat(p, &st) || !S_ISDIR(st.st_mode))
				die("not a local directory: %s", argv[optind]);
		}
		gui = getenv("FILE_MANAGER_GUI");
		av[0] = (char *)(gui && *gui ? gui : "pcmanfm");
		av[1] = p;
		av[2] = NULL;
		memset(&m, 0, sizeof m);
		m.src = "open";
		perform(&m, A_START, av);
		return 0;
	}

	if (argc > optind) {
		target = argv[optind];
	} else if (!isatty(0) && (n = getline(&line, &cap, stdin)) > 0) {
		target = line;
	}
	if (!target || !*normalize(target)) {
		target = selection(mode == 'p' ? "primary" : "clipboard");
		if (!target)
			target = selection(mode == 'p' ? "clipboard" : "primary");
	}
	data = normalize(target ? target : "");
	if (!*data)
		die("no input");

	if (rules && *rules)
		p = xstrdup(rules);
	else if (cfg && *cfg)
		p = cat(cfg, "/open/rules", NULL);
	else
		p = cat(home ? home : "", "/.config/open/rules", NULL);
	loadrules(p);

	memset(&m, 0, sizeof m);
	m.wdir = wdir;
	m.src = "open";
	if (!strncmp(data, "file://", 7))
		data = filepath(data);
	if (!strncmp(data, "open:", 5)) {
		data = unwrap(data);
		m.src = "web";
	}
	m.data = data;
	if (plumbmsg(&m))
		return 0;
	p = cleanjoin(wdir, data);
	if (!stat(p, &st))
		die("no handler for MIME type: %s", getmime(&m));
	die("not found: %s", data);
	return 1;
}
