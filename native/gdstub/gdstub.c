/*
 * gdstub: stand-in for guest daemons that need host privileges (vold, netd, lmkd). Serves every
 * socket init passes in ANDROID_SOCKET_* (FrameworkListener protocol: "SEQ COMMAND ARGS...\0"
 * in, "CODE SEQ MESSAGE\0" out) and reports success for every command. Built static so it
 * runs on any guest bionic.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdarg.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <pthread.h>
#include <signal.h>

#include "binder_stub.h"
#include "gdshell.h"
#include "gdlog.h"
#include "dnsproxy.h"

#define MAXC 64


extern char **environ;
static const char *prog = "gdstub";
const char *prog_tag = "gdstub";

static void reply(int fd, const char *seq) {
	char out[64];
	int n = snprintf(out, sizeof out, "200 %s 0", seq);
	if (write(fd, out, (size_t)n + 1) < 0) { /* client gone */ }
}

/* fwmarkd: binary FwmarkCommand messages, some with a socket descriptor attached; each is
 * answered with an int32 error code (0). */
static int fwmark_read(int fd) {
	char buf[256], ctl[CMSG_SPACE(sizeof(int) * 4)];
	struct iovec iov = { buf, sizeof buf };
	struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = ctl, .msg_controllen = sizeof ctl };
	ssize_t n = recvmsg(fd, &m, MSG_CMSG_CLOEXEC);
	if (n <= 0) return -1;
	for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c)) {
		if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
		int *fds = (int *)CMSG_DATA(c);
		for (size_t i = 0; i < (c->cmsg_len - CMSG_LEN(0)) / sizeof(int); i++) close(fds[i]);
	}
	int32_t ok = 0;
	if (send(fd, &ok, sizeof ok, MSG_NOSIGNAL) < 0) return -1;
	return 0;
}

/* ---- vold: one emulated volume (shared storage), /data/media seen at /storage/emulated ----
 * The files need no mount: gd-run.sh binds /data/media there, and mounts on /storage are voided
 * (PROOT_MOUNT_KEEP). vold reports the volume to StorageManagerService as created and mounted. */

enum { VOL_UNMOUNTED = 0, VOL_CHECKING = 1, VOL_MOUNTED = 2, TYPE_EMULATED = 2 };

static void vold_event(int fd, const char *fmt, ...) {
	char out[256];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(out, sizeof out, fmt, ap);
	va_end(ap);
	if (n > 0 && n < (int)sizeof out && write(fd, out, (size_t)n + 1) < 0) { /* client gone */ }
}

/* Android 7 and 8: events on the command socket ("CODE VOLID ARGS"). */
static void vold_socket_command(int fd, const char *cmd, const char *rest) {
	if (strcmp(cmd, "volume")) return;
	if (!strncmp(rest, "reset", 5)) {
		vold_event(fd, "650 emulated %d \"\" \"\"", TYPE_EMULATED); /* VolumeCreated */
		vold_event(fd, "651 emulated %d", VOL_UNMOUNTED);               /* VolumeStateChanged */
	} else if (!strncmp(rest, "mount emulated", 14)) {
		vold_event(fd, "651 emulated %d", VOL_CHECKING);
		vold_event(fd, "656 emulated /data/media");                     /* VolumeInternalPathChanged */
		vold_event(fd, "655 emulated /storage/emulated");               /* VolumePathChanged */
		vold_event(fd, "651 emulated %d", VOL_MOUNTED);
	}
}

static void handle(int fd, char *buf, size_t len) {
	/* buf holds one NUL-terminated command. */
	(void)len;
	char *save = NULL;
	char *seq = strtok_r(buf, " ", &save);
	char *cmd = strtok_r(NULL, " ", &save);
	char *rest = save ? save : (char *)"";
	if (!seq) return;
	gdlog(GDLOG_INFO, prog_tag, "%s %s %s", seq, cmd ? cmd : "", rest);
	if (!strcmp(prog, "vold") && cmd) vold_socket_command(fd, cmd, rest);
	reply(fd, seq);
}

/* Android 9 and later: IVold calls, and events to StorageManagerService's IVoldListener
 * (one-way). The emulated volume: "emulated" (9, 10), one per user from 11 ("emulated;0"). */
static uint32_t vold_listener;

/* Reads past an incoming interface token; returns the argument offset. */
static size_t skip_token(const uint8_t *in, size_t inlen) {
	int api = api_level();
	size_t pos = 4 + (api >= 29 ? 4 : 0) + (api >= 30 ? 4 : 0);
	if (pos + 4 > inlen) return inlen;
	uint32_t n;
	memcpy(&n, in + pos, 4);
	return pos + 4 + (((size_t)n + 1) * 2 + 3) / 4 * 4;
}

static int32_t arg32(const uint8_t *in, size_t inlen, size_t pos) {
	int32_t v = 0;
	if (pos + 4 <= inlen) memcpy(&v, in + pos, 4);
	return v;
}

/* Skips a String16 argument at POS; returns the next offset. */
static size_t skip_string16(const uint8_t *in, size_t inlen, size_t pos) {
	int32_t n = arg32(in, inlen, pos);
	if (n < 0) return pos + 4;
	return pos + 4 + (((size_t)n + 1) * 2 + 3) / 4 * 4;
}

static void listener_call(uint32_t code, const char *vol, int n, const int32_t *ints, const char *s1) {
	if (!vold_listener) return;
	struct parcel p = { .len = 0 };
	put_token(&p, "android.os.IVoldListener");
	put_string16(&p, vol);
	for (int i = 0; i < n; i++) put32(&p, (uint32_t)ints[i]);
	if (s1) put_string16(&p, s1);
	binder_stub_oneway(vold_listener, code, &p);
}

enum { L_VOLUME_CREATED = 5, L_STATE_CHANGED = 6, L_PATH_CHANGED = 8, L_INTERNAL_PATH_CHANGED = 9 };

static void volume_created(const char *vol, int user) {
	int api = api_level();
	struct parcel p = { .len = 0 };
	if (!vold_listener) return;
	put_token(&p, "android.os.IVoldListener");
	put_string16(&p, vol);
	put32(&p, TYPE_EMULATED);
	put_string16(&p, ""); /* diskId */
	put_string16(&p, ""); /* partGuid */
	if (api >= 30) put32(&p, (uint32_t)user);
	binder_stub_oneway(vold_listener, L_VOLUME_CREATED, &p);
}

static void volume_state(const char *vol, int state, int user) {
	int32_t a[2] = { state, user };
	listener_call(L_STATE_CHANGED, vol, api_level() >= 35 ? 2 : 1, a, NULL);
}

static void volume_path(uint32_t code, const char *vol, const char *path) {
	struct parcel p = { .len = 0 };
	if (!vold_listener) return;
	put_token(&p, "android.os.IVoldListener");
	put_string16(&p, vol);
	put_string16(&p, path);
	binder_stub_oneway(vold_listener, code, &p);
}

static int vold_reply(uint32_t code, const uint8_t *in, size_t inlen, struct parcel *r) {
	(void)r;
	int api = api_level();
	uint32_t c_reset = api >= 30 ? 4 : 3, c_started = api >= 30 ? 8 : 7;
	uint32_t c_mount = api >= 30 ? 15 : api >= 29 ? 14 : 12;
	size_t a = skip_token(in, inlen);
	if (code == 1 && binder_stub_txn && binder_stub_txn->offsets_size >= sizeof(binder_size_t)) {
		/* setListener(IVoldListener): its handle */
		binder_size_t off;
		memcpy(&off, (const void *)(uintptr_t)binder_stub_txn->data.ptr.offsets, sizeof off);
		if (off + sizeof(struct flat_binder_object) <= inlen) {
			struct flat_binder_object o;
			memcpy(&o, in + off, sizeof o);
			if (o.hdr.type == BINDER_TYPE_HANDLE) {
				vold_listener = o.handle;
				binder_stub_acquire(o.handle);
			}
		}
	} else if (code == c_reset && api < 30) {
		volume_created("emulated", 0);
		volume_state("emulated", VOL_UNMOUNTED, 0);
	} else if (code == c_started && api >= 30) {
		int user = arg32(in, inlen, a);
		char vol[32];
		snprintf(vol, sizeof vol, "emulated;%d", user);
		volume_created(vol, user);
		volume_state(vol, VOL_UNMOUNTED, user);
	} else if (code == c_mount) {
		char vol[64] = "";
		int32_t n = arg32(in, inlen, a);
		for (int32_t i = 0; i < n && i < (int32_t)sizeof vol - 1 && a + 4 + (size_t)i * 2 + 2 <= inlen; i++)
			vol[i] = (char)in[a + 4 + (size_t)i * 2];
		size_t b = skip_string16(in, inlen, a);
		int user = arg32(in, inlen, b + 4); /* after mountFlags */
		if (!strncmp(vol, "emulated", 8)) {
			volume_state(vol, VOL_CHECKING, user);
			volume_path(L_INTERNAL_PATH_CHANGED, vol, "/data/media");
			volume_path(L_PATH_CHANGED, vol, "/storage/emulated");
			volume_state(vol, VOL_MOUNTED, user);
		}
		gdlog(GDLOG_INFO, prog_tag, "mount %s (user %d)", vol, user);
	}
	return 0; /* the default reply: no exception, 0 */
}

/* Zero and empty results beyond the first `booleans` methods (FIRST_CALL_TRANSACTION on), which
 * answer true: a count of 1 would be read as an array of one missing element (Android 15's
 * NetworkStatsService reads INetd.tetherGetStats). */
static int zero_after(uint32_t code, uint32_t booleans, struct parcel *r) {
	if (code <= booleans || code >= 0x00fffff0) return 0; /* the stub's default; meta transactions */
	put32(r, 0); /* no exception */
	put32(r, 0);
	return 1;
}

static int netd_reply(uint32_t code, const uint8_t *in, size_t inlen, struct parcel *r) {
	(void)in; (void)inlen;
	return zero_after(code, 3, r); /* isAlive, firewallReplaceUidChain, bandwidthEnableDataSaver */
}

static const struct stub_service *dns_unstable;

static int dnsresolver_reply(uint32_t code, const uint8_t *in, size_t inlen, struct parcel *r) {
	(void)in; (void)inlen;
	/* Android 17: getUnstableInterface (ConnectivityService calls initialize on it). */
	if (code == 17 && api_level() >= 37 && dns_unstable) {
		put32(r, 0); /* no exception */
		put_service(r, dns_unstable);
		return 1;
	}
	return zero_after(code, 1, r); /* isAlive */
}

/* netd: INetd (true for its boolean queries: isAlive, the firewall chain calls) and, from
 * Android 10, IDnsResolver (true for isAlive). */
static void *netd_binder(void *arg) {
	(void)arg;
	static const struct stub_service svc[] = {
		{ "netd", "android.net.INetd", 1, netd_reply },
		{ "dnsresolver", "android.net.IDnsResolver", 1, dnsresolver_reply },
		{ NULL, "android.net.resolv.unstable.descriptor.IDnsResolverUnstable", 0, NULL },
	};
	dns_unstable = &svc[2];
	if (binder_stub_serve(svc, api_level() >= 29 ? 3 : 1) < 0)
		gdlog(GDLOG_ERROR, prog_tag, "netd binder services failed: %s", strerror(errno));
	return NULL;
}

/* IVold (Android 9 and later): false and empty results (no checkpoints, no encryption). */
static void *vold_binder(void *arg) {
	(void)arg;
	static const struct stub_service svc[] = { { "vold", "android.os.IVold", 0, vold_reply } };
	if (binder_stub_serve(svc, 1) < 0)
		gdlog(GDLOG_ERROR, prog_tag, "vold binder service failed: %s", strerror(errno));
	return NULL;
}

/* ---- apexservice (IApexService; ApexInfo fields of Android 11) ----
 * PackageManagerService scans the APKs of the APEX modules apexd reports as active; GuestDroid
 * unpacked them at install time and listed them in /apex/apex-info-list.xml. */

/* Transaction codes of IApexService: getActivePackages, getAllPackages, getActivePackage.
 * Android 12 added a method before getActivePackage; 13 added getStagedApexInfos (6, answered
 * with an empty list) before the others; 16 removed getActivePackage. */
static void apex_codes(int api, uint32_t *active, uint32_t *all, uint32_t *one, uint32_t *staged) {
	*staged = api >= 33 ? 6 : 0;
	*active = api >= 33 ? 7 : 6;
	*all = *active + 1;
	*one = api >= 36 ? 0 : api >= 33 ? 17 : api >= 31 ? 16 : 15;
}

struct apex_info {
	char name[128], path[256], preinstalled[256], version_name[64];
	long long version;
};

static int attr(const char *tag, const char *key, char *out, size_t len) {
	char pat[64];
	snprintf(pat, sizeof pat, " %s=\"", key);
	const char *p = strstr(tag, pat);
	if (!p) return -1;
	p += strlen(pat);
	const char *e = strchr(p, '"');
	if (!e) return -1;
	size_t n = (size_t)(e - p) < len - 1 ? (size_t)(e - p) : len - 1;
	memcpy(out, p, n);
	out[n] = 0;
	return 0;
}

static int read_apex_list(struct apex_info *out, int max) {
	FILE *f = fopen("/apex/apex-info-list.xml", "re");
	if (!f) return 0;
	static char buf[65536];
	size_t n = fread(buf, 1, sizeof buf - 1, f);
	fclose(f);
	buf[n] = 0;
	int count = 0;
	for (char *p = strstr(buf, "<apex-info "); p && count < max; p = strstr(p + 1, "<apex-info ")) {
		char *end = strstr(p, "/>");
		if (!end) break;
		char tag[2048], v[32] = "0";
		size_t tl = (size_t)(end - p) < sizeof tag - 1 ? (size_t)(end - p) : sizeof tag - 1;
		memcpy(tag, p, tl);
		tag[tl] = 0;
		struct apex_info *a = &out[count];
		memset(a, 0, sizeof *a);
		if (attr(tag, "moduleName", a->name, sizeof a->name) < 0) continue;
		attr(tag, "modulePath", a->path, sizeof a->path);
		attr(tag, "preinstalledModulePath", a->preinstalled, sizeof a->preinstalled);
		attr(tag, "versionName", a->version_name, sizeof a->version_name);
		attr(tag, "versionCode", v, sizeof v);
		a->version = atoll(v);
		count++;
	}
	return count;
}

/* An ApexInfo parcelable: its size, then its fields. */
static void put_apex_info(struct parcel *r, const struct apex_info *a) {
	size_t start = r->len;
	put32(r, 0);
	put_string16(r, a->name);
	put_string16(r, a->path);
	put_string16(r, a->preinstalled);
	put64(r, (uint64_t)a->version);
	put_string16(r, a->version_name);
	put32(r, 1); /* isFactory */
	put32(r, 1); /* isActive */
	uint32_t size = (uint32_t)(r->len - start);
	memcpy(r->data + start, &size, 4);
}

/* The String16 argument after the interface token of a request (Latin-1 characters). */
static int request_string(const uint8_t *in, size_t len, char *out, size_t outlen) {
	int api = api_level();
	size_t pos = 4 + (api >= 29 ? 4 : 0) + (api >= 30 ? 4 : 0);
	for (int k = 0; k < 2; k++) {
		if (pos + 4 > len) return -1;
		int32_t n;
		memcpy(&n, in + pos, 4);
		pos += 4;
		if (n < 0 || pos + (size_t)(n + 1) * 2 > len) return -1;
		if (k == 1) {
			size_t m = (size_t)n < outlen - 1 ? (size_t)n : outlen - 1;
			for (size_t i = 0; i < m; i++) out[i] = (char)in[pos + i * 2];
			out[m] = 0;
		}
		pos += ((size_t)(n + 1) * 2 + 3) & ~(size_t)3;
	}
	return 0;
}

static int apex_reply(uint32_t code, const uint8_t *in, size_t inlen, struct parcel *r) {
	static struct apex_info list[128];
	uint32_t active, all, one, staged;
	apex_codes(api_level(), &active, &all, &one, &staged);
	if (staged && code == staged) {
		put32(r, 0); /* no exception */
		put32(r, 0); /* no staged APEX */
		return 1;
	}
	if (code != active && code != all && (!one || code != one)) return 0;
	int n = read_apex_list(list, 128);
	put32(r, 0); /* no exception */
	if (one && code == one) {
		char name[128];
		if (request_string(in, inlen, name, sizeof name) == 0)
			for (int i = 0; i < n; i++)
				if (!strcmp(list[i].name, name)) {
					put32(r, 1);
					put_apex_info(r, &list[i]);
					return 1;
				}
		put32(r, 0); /* null */
		return 1;
	}
	put32(r, (uint32_t)n);
	for (int i = 0; i < n; i++) {
		put32(r, 1);
		put_apex_info(r, &list[i]);
	}
	return 1;
}

int main(int argc, char **argv) {
	const char *base = strrchr(argv[0], '/');
	prog = base ? base + 1 : argv[0];
	prog_tag = prog;
	/* A client that closes its socket before the reply must not end the daemon. */
	signal(SIGPIPE, SIG_IGN);
	/* Multi-call: gdshell (guest command service) and gdsh (its client). */
	if (!strcmp(prog, "gdshell")) return gdshell_main();
	if (!strcmp(prog, "gdsh")) return gdsh_main(argc, argv);
	struct pollfd p[MAXC];
	char bufs[MAXC][1024];
	size_t lens[MAXC];
	int discard[MAXC]; /* 0 text commands, 1 dropped (lmkd), 2 fwmarkd, 3 dnsproxyd (threads) */
	int n = 0;
	for (char **e = environ; *e && n < MAXC / 2; e++) {
		if (strncmp(*e, "ANDROID_SOCKET_", 15)) continue;
		const char *eq = strchr(*e, '=');
		if (!eq) continue;
		int fd = atoi(eq + 1);
		int type = 0;
		socklen_t tl = sizeof type;
		if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &tl) < 0 || (type != SOCK_STREAM && type != SOCK_SEQPACKET)) continue;
		if (listen(fd, 8) < 0) continue;
		p[n].fd = fd;
		p[n].events = POLLIN;
		lens[n] = 0;
		discard[n] = type == SOCK_SEQPACKET ? 1 : !strncmp(*e + 15, "fwmarkd=", 8) ? 2 : !strncmp(*e + 15, "dnsproxyd=", 10) ? 3 : 0;
		n++;
		gdlog(GDLOG_INFO, prog_tag, "serving %.*s", (int)(eq - *e - 15), *e + 15);
	}
	/* netd (Android 7) also publishes the INetd binder service. */
	if (!strcmp(prog, "netd")) {
		pthread_t t;
		pthread_create(&t, NULL, netd_binder, NULL);
	}
	if (!strcmp(prog, "vold")) {
		pthread_t t;
		pthread_create(&t, NULL, vold_binder, NULL);
	}
	/* apexservice (Android 10 and later; apexd does not run): from Android 11 the unpacked
	 * modules, no sessions. */
	if (!strcmp(prog, "apexservice")) {
		static struct stub_service svc[] = { { "apexservice", "android.apex.IApexService", 0, NULL } };
		if (api_level() >= 30) svc[0].reply = apex_reply;
		if (binder_stub_serve(svc, 1) < 0) return 1;
		return 0;
	}
	if (!n) {
		gdlog(GDLOG_INFO, prog_tag, "no sockets from init");
		for (;;) pause();
	}
	int nl = n;
	for (;;) {
		if (poll(p, (nfds_t)n, -1) < 0) {
			if (errno == EINTR) continue;
			return 1;
		}
		for (int i = 0; i < n; i++) {
			if (!p[i].revents) continue;
			if (i < nl) {
				int c = accept4(p[i].fd, NULL, NULL, SOCK_CLOEXEC);
				if (c >= 0 && discard[i] == 3) {
					dnsproxy_client(c);
				} else if (c >= 0 && n < MAXC) {
					p[n].fd = c;
					p[n].events = POLLIN;
					p[n].revents = 0;
					lens[n] = 0;
					discard[n] = discard[i];
					n++;
				} else if (c >= 0) {
					close(c);
				}
				continue;
			}
			ssize_t r = discard[i] == 2 ? fwmark_read(p[i].fd) : read(p[i].fd, bufs[i] + lens[i], sizeof bufs[i] - lens[i] - 1);
			if (r <= 0) {
				close(p[i].fd);
				p[i] = p[n - 1];
				memcpy(bufs[i], bufs[n - 1], lens[n - 1]);
				lens[i] = lens[n - 1];
				discard[i] = discard[n - 1];
				n--;
				i--;
				continue;
			}
			if (discard[i]) continue; /* lmkd commands are dropped; fwmarkd ones are answered */
			lens[i] += (size_t)r;
			size_t start = 0;
			for (size_t k = 0; k < lens[i]; k++) {
				if (bufs[i][k] != 0) continue;
				handle(p[i].fd, bufs[i] + start, k - start);
				start = k + 1;
			}
			memmove(bufs[i], bufs[i] + start, lens[i] - start);
			lens[i] -= start;
			if (lens[i] == sizeof bufs[i] - 1) lens[i] = 0;
		}
	}
}
