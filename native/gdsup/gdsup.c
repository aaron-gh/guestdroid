/*
 * gdsup: supervisor for an Android guest running under proot.
 *
 * Installs a seccomp filter that sends binder ioctls (type 'b') of the guest to this process
 * through a seccomp user notification listener, and implements the binder driver protocol
 * (version 8, 64-bit) in user space. A guest open of /dev/binder opens a placeholder file;
 * the first binder ioctl on it replaces the descriptor with a memfd that holds the process's
 * transaction buffers (SECCOMP_IOCTL_NOTIF_ADDFD with SECCOMP_ADDFD_FLAG_SETFD).
 *
 * Framebuffer: a guest open of /dev/graphics/fb0 (placeholder file, -f) gets a memfd with two
 * RGBX frames; gdsup answers the FBIO* ioctls and records the panned (front) frame.
 *
 * Usage: gdsup [-v] [-r ROOT] [-c CONTROL] [-i INPUT ...] [-l LOGDW] [-q QEMU_PIPE] [-f FB0] [-1] [-C CRED_DIR] [-u KERNEL_RELEASE] [-B BPFFS_DIR] [-d WxH@DPI] [-s SHOT.ppm] -b BINDER [-b ...] -- COMMAND [ARGS...]
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <termios.h>
#include <time.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/xattr.h>
#include <dirent.h>
#include "bpffs.h"

#include <sys/resource.h>
#include <sys/utsname.h>
#include <sched.h>
#include <sys/vfs.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <linux/android/binder.h>

/* Binder freeze notifications (Linux 6.12 UAPI, after the NDK's headers). */
struct gd_frozen_state_info { binder_uintptr_t cookie; __u32 is_frozen, reserved; };
#define GD_BR_FROZEN_BINDER _IOR('r', 21, struct gd_frozen_state_info)
#define GD_BR_CLEAR_FREEZE_NOTIFICATION_DONE _IOR('r', 22, binder_uintptr_t)
#define GD_BC_REQUEST_FREEZE_NOTIFICATION _IOW('c', 19, struct binder_handle_cookie)
#define GD_BC_CLEAR_FREEZE_NOTIFICATION _IOW('c', 20, struct binder_handle_cookie)
#define GD_BC_FREEZE_NOTIFICATION_DONE _IOW('c', 21, binder_uintptr_t)
#include <linux/fb.h>
#include <net/if.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <linux/input.h>

#ifndef __NR_pidfd_open
#define __NR_pidfd_open 434
#endif
#ifndef SECCOMP_FILTER_FLAG_WAIT_KILLABLE_RECV
#define SECCOMP_FILTER_FLAG_WAIT_KILLABLE_RECV (1UL << 5)
#endif
#ifndef __NR_pidfd_getfd
#define __NR_pidfd_getfd 438
#endif

#define BUF_MAP_SIZE (4u << 20)
#define ALIGN8(x) (((x) + 7) & ~(size_t)7)

static int verbose;
static void logf_(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logf_(const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	fputs("gdsup: ", stderr);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
}
#define LOG(...) logf_(__VA_ARGS__)
#define DBG(...) do { if (verbose) logf_(__VA_ARGS__); } while (0)

/* ---- work queues ---- */

enum work_kind { W_TXN, W_CMD, W_NODE, W_DEATH, W_COMPLETE, W_FREEZE };

struct queue;
struct work {
	struct work *next;
	struct queue *in;
	enum work_kind kind;
	uint32_t cmd;           /* W_CMD: return code (BR_DEAD_REPLY, BR_FAILED_REPLY) */
	struct txn *t;          /* W_TXN */
	struct node *node;      /* W_NODE */
	struct death *death;    /* W_DEATH */
	uint64_t cookie;        /* W_FREEZE: BR_FROZEN_BINDER (not frozen) or BR_CLEAR_FREEZE_NOTIFICATION_DONE */
};

struct queue { struct work *head, *tail; };

static void q_push(struct queue *q, struct work *w) {
	w->next = NULL;
	w->in = q;
	if (q->tail) q->tail->next = w; else q->head = w;
	q->tail = w;
}

static void q_remove(struct work *w) {
	struct queue *q = w->in;
	if (!q) return;
	struct work **pp = &q->head, *prev = NULL;
	while (*pp && *pp != w) { prev = *pp; pp = &(*pp)->next; }
	if (*pp) {
		*pp = w->next;
		if (q->tail == w) q->tail = prev;
	}
	w->next = NULL;
	w->in = NULL;
}

static struct work *q_pop(struct queue *q) {
	struct work *w = q->head;
	if (w) q_remove(w);
	return w;
}

/* ---- objects ---- */

struct proc;
struct thread;

struct node {
	struct node *next;
	struct proc *proc;      /* NULL once the owner died */
	uint64_t ptr, cookie;
	int internal_strong, local_strong, local_weak;
	int has_strong, has_weak, pending_strong, pending_weak;
	struct ref *refs;       /* refs from all processes, linked by node_next */
	struct work work;
	struct queue async_todo;
	int has_async;
	uint32_t flags;
	int txn_secctx;         /* context manager that wants its callers' security context */
	int id;
};

struct death {
	uint64_t cookie;
	struct ref *ref;
	struct proc *proc;
	int clear;              /* BR_DEAD_BINDER delivered or queued, then cleared */
	int delivered;
	struct death *dnext;    /* proc->delivered list */
	struct work work;
	enum { D_DEAD, D_CLEAR } what;
};

struct ref {
	struct ref *next;       /* in proc */
	struct ref *node_next;  /* in node */
	struct proc *proc;
	struct node *node;
	uint32_t desc;
	int strong, weak;
	struct death *death;
};

struct buffer {
	struct buffer *next;    /* sorted by offset */
	size_t off, size;
	int free;
	size_t data_size, offs_size;
	struct node *async_node;
	/* Target node of a transaction, held (a strong reference) until the buffer is released, as
	 * the kernel driver does: a release of the last handle must not reach the owner while it
	 * still handles a call to that object. */
	struct node *target_node;
	int user_allowed;       /* delivered; may be freed by BC_FREE_BUFFER */
	size_t secctx_off;      /* security context string, from the buffer start (0: none) */
};

struct txn {
	int id;
	int oneway, reply;
	struct thread *from;
	pid_t from_tgid;
	uid_t sender_euid;
	struct txn *from_parent, *to_parent;
	struct proc *to_proc;
	struct thread *to_thread;
	struct node *node;
	uint32_t code, flags;
	struct buffer *buf;
	int nfds;
	struct { size_t pos; int fd; } *fds;  /* where each fd number goes (from the buffer start), supervisor fd */
	struct work work;
};

enum { LOOPER_REGISTERED = 1, LOOPER_ENTERED = 2, LOOPER_EXITED = 4 };

struct thread {
	struct thread *next;    /* in proc */
	struct thread *hnext;   /* in tid hash */
	struct proc *proc;
	pid_t tid;
	struct queue todo;
	struct txn *stack;
	int looper;
	int waiting, wait_proc_work;
	uint64_t notif_id, bwr_addr;
	struct binder_write_read bwr;
};

struct proc {
	struct proc *next;
	pid_t tgid;
	int pidfd;
	int memfd;
	int serial;
	dev_t dev;
	ino_t ino;
	uint8_t *map;
	uint64_t ubase;
	size_t usize;
	struct buffer *bufs;
	struct node *nodes;
	struct ref *refs;
	struct thread *threads;
	struct queue todo;
	struct death *delivered;
	int max_threads, requested_threads, requested_started;
	/* After the process maps its buffer, its binder descriptor becomes one end of a socket pair
	 * so it can be polled. gdsup keeps only its own end: it makes the guest end readable while
	 * work is queued, and sees a hangup when the guest closes its descriptor (binder release). */
	int poll_sv, pollable, guest_fd;
	dev_t poll_dev;
	ino_t poll_ino;
	int poll_set;
	int ctx;                /* binder domain: index of its placeholder (binder, hwbinder, vndbinder) */
	int dead;
};

static struct proc *procs;
#define NPH 16
static struct node *ctx_mgrs[NPH]; /* context manager node of each binder domain */
static int listener = -1;
static struct seccomp_notif *req;
static struct seccomp_notif_resp *resp;
static struct seccomp_notif_sizes sizes;
static int next_serial = 1, next_node_id = 1, next_txn_id = 1;

static struct { dev_t dev; ino_t ino; } placeholders[NPH];
static int nph;

#define THASH 1024
static struct thread *thash[THASH];

/* ---- guest credentials ----
 * Guest processes run with the app's real uid. gdsup keeps the uids, gids and groups each guest
 * process believes it has, answers the credential system calls from that table, and reports
 * capability changes as successful. */

struct cred {
	struct cred *next;
	pid_t tgid;
	int pidfd;
	uint32_t uid[4], gid[4]; /* real, effective, saved, filesystem */
	int ngroups;
	uint32_t groups[64];
	/* Capabilities set with capset(): effective, permitted, inheritable of words 0 and 1. Until
	 * then, root has all and other users none. */
	int caps_set;
	uint32_t caps[6];
};

static struct cred *creds;
static int epfd;
static pid_t tracer_pid; /* proot: its own credential calls see the real ids */
#define TAG_CRED 1UL

static pid_t status_field(pid_t pid, const char *key) {
	char p[64], line[256];
	size_t kl = strlen(key);
	snprintf(p, sizeof p, "/proc/%d/status", pid);
	FILE *f = fopen(p, "re");
	if (!f) return -1;
	pid_t v = -1;
	while (fgets(line, sizeof line, f))
		if (!strncmp(line, key, kl)) { v = atoi(line + kl); break; }
	fclose(f);
	return v;
}

static struct cred *cred_find(pid_t tgid) {
	for (struct cred *c = creds; c; c = c->next)
		if (c->tgid == tgid) return c;
	return NULL;
}

static struct cred *cred_get(pid_t tgid) {
	struct cred *c = cred_find(tgid);
	if (c) return c;
	c = calloc(1, sizeof *c);
	c->tgid = tgid;
	pid_t ppid = status_field(tgid, "PPid:");
	struct cred *parent = ppid > 0 ? cred_find(ppid) : NULL;
	if (parent) {
		memcpy(c->uid, parent->uid, sizeof c->uid);
		memcpy(c->gid, parent->gid, sizeof c->gid);
		c->ngroups = parent->ngroups;
		memcpy(c->groups, parent->groups, sizeof c->groups);
		c->caps_set = parent->caps_set;
		memcpy(c->caps, parent->caps, sizeof c->caps);
	}
	c->pidfd = (int)syscall(434 /* pidfd_open */, tgid, 0);
	if (c->pidfd >= 0) {
		struct epoll_event ev = { .events = EPOLLIN, .data.u64 = (uint64_t)(uintptr_t)c | TAG_CRED };
		epoll_ctl(epfd, EPOLL_CTL_ADD, c->pidfd, &ev);
	}
	c->next = creds;
	creds = c;
	return c;
}

/* -C: a file per guest process with its emulated ids ("uid R E S F" and "gid R E S F" lines),
 * from which proot (patch 0109) shows /proc/<pid>/status: Android 11 and later take a process
 * whose status shows another uid for dead. */
static const char *cred_dir;

static void cred_publish(const struct cred *c) {
	if (!cred_dir) return;
	char path[512], tmp[520], text[128];
	snprintf(path, sizeof path, "%s/%d", cred_dir, c->tgid);
	snprintf(tmp, sizeof tmp, "%s.tmp", path);
	int n = snprintf(text, sizeof text, "uid %u %u %u %u\ngid %u %u %u %u\n", c->uid[0], c->uid[1], c->uid[2], c->uid[3],
	                 c->gid[0], c->gid[1], c->gid[2], c->gid[3]);
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0) return;
	if (write(fd, text, (size_t)n) == n) rename(tmp, path);
	else unlink(tmp);
	close(fd);
}

static void cred_release(struct cred *c) {
	if (cred_dir) {
		char path[512];
		snprintf(path, sizeof path, "%s/%d", cred_dir, c->tgid);
		unlink(path);
	}
	struct cred **pp = &creds;
	while (*pp && *pp != c) pp = &(*pp)->next;
	if (*pp) *pp = c->next;
	if (c->pidfd >= 0) {
		epoll_ctl(epfd, EPOLL_CTL_DEL, c->pidfd, NULL);
		close(c->pidfd);
	}
	free(c);
}

static uid_t guest_euid(pid_t tgid) {
	struct cred *c = cred_find(tgid);
	return c ? c->uid[1] : 0;
}

/* ---- helpers ---- */

static int mem_read(pid_t pid, uint64_t addr, void *buf, size_t len) {
	if (!len) return 0;
	struct iovec l = { buf, len }, r = { (void *)(uintptr_t)addr, len };
	ssize_t n = process_vm_readv(pid, &l, 1, &r, 1, 0);
	return n == (ssize_t)len ? 0 : -1;
}

static int mem_read_str(pid_t pid, uint64_t addr, char *buf, size_t size) {
	/* Page-wise reads: a string may end just before an unmapped page. */
	size_t got = 0;
	while (got < size - 1) {
		size_t chunk = 4096 - ((addr + got) & 4095);
		if (chunk > size - 1 - got) chunk = size - 1 - got;
		if (mem_read(pid, addr + got, buf + got, chunk) < 0) return -1;
		void *z = memchr(buf + got, 0, chunk);
		if (z) return 0;
		got += chunk;
	}
	buf[size - 1] = 0;
	return 0;
}

static int mem_write(pid_t pid, uint64_t addr, const void *buf, size_t len) {
	if (!len) return 0;
	struct iovec l = { (void *)buf, len }, r = { (void *)(uintptr_t)addr, len };
	ssize_t n = process_vm_writev(pid, &l, 1, &r, 1, 0);
	return n == (ssize_t)len ? 0 : -1;
}

static pid_t tgid_of(pid_t tid) {
	char p[64], line[256];
	snprintf(p, sizeof p, "/proc/%d/status", tid);
	FILE *f = fopen(p, "re");
	if (!f) return -1;
	pid_t tgid = -1;
	while (fgets(line, sizeof line, f))
		if (!strncmp(line, "Tgid:", 5)) { tgid = atoi(line + 5); break; }
	fclose(f);
	return tgid;
}

static int respond(uint64_t id, int64_t val, int error) {
	memset(resp, 0, sizes.seccomp_notif_resp);
	resp->id = id;
	resp->val = val;
	resp->error = error;
	if (ioctl(listener, SECCOMP_IOCTL_NOTIF_SEND, resp) < 0) {
		DBG("NOTIF_SEND %llu: %s", (unsigned long long)id, strerror(errno));
		return -1;
	}
	return 0;
}

static void respond_continue(uint64_t id) {
	memset(resp, 0, sizes.seccomp_notif_resp);
	resp->id = id;
	resp->flags = SECCOMP_USER_NOTIF_FLAG_CONTINUE;
	if (ioctl(listener, SECCOMP_IOCTL_NOTIF_SEND, resp) < 0)
		DBG("NOTIF_SEND continue: %s", strerror(errno));
}

static int notif_valid(uint64_t id) {
	return ioctl(listener, SECCOMP_IOCTL_NOTIF_ID_VALID, &id) == 0;
}

static int install_fd(uint64_t id, int srcfd, int newfd, int setfd) {
	struct seccomp_notif_addfd a = {
		.id = id,
		.flags = setfd ? SECCOMP_ADDFD_FLAG_SETFD : 0,
		.srcfd = (uint32_t)srcfd,
		.newfd = setfd ? (uint32_t)newfd : 0,
		.newfd_flags = O_CLOEXEC,
	};
	return ioctl(listener, SECCOMP_IOCTL_NOTIF_ADDFD, &a);
}

/* ---- buffers ---- */

static int proc_find_mapping(struct proc *p) {
	char path[64], line[512], name[64];
	snprintf(path, sizeof path, "/proc/%d/maps", p->tgid);
	snprintf(name, sizeof name, "/memfd:gdbinder-%d ", p->serial);
	FILE *f = fopen(path, "re");
	if (!f) return -1;
	int found = 0;
	while (fgets(line, sizeof line, f)) {
		if (!strstr(line, name)) continue;
		unsigned long long s, e, off;
		if (sscanf(line, "%llx-%llx %*s %llx", &s, &e, &off) == 3 && off == 0) {
			p->ubase = s;
			p->usize = e - s;
			if (p->usize > BUF_MAP_SIZE) p->usize = BUF_MAP_SIZE;
			found = 1;
			break;
		}
	}
	fclose(f);
	if (found) DBG("proc %d: buffer at %#llx size %zu", p->tgid, (unsigned long long)p->ubase, p->usize);
	return found ? 0 : -1;
}

static struct buffer *buf_alloc(struct proc *p, size_t size) {
	if (!p->usize && proc_find_mapping(p) < 0) {
		LOG("proc %d: binder buffer not mapped", p->tgid);
		return NULL;
	}
	if (!p->bufs) {
		struct buffer *b = calloc(1, sizeof *b);
		b->off = 0;
		b->size = p->usize;
		b->free = 1;
		p->bufs = b;
	}
	if (size == 0) size = 8;
	size = ALIGN8(size);
	for (struct buffer *b = p->bufs; b; b = b->next) {
		if (!b->free || b->size < size) continue;
		if (b->size > size) {
			struct buffer *rest = calloc(1, sizeof *rest);
			rest->off = b->off + size;
			rest->size = b->size - size;
			rest->free = 1;
			rest->next = b->next;
			b->next = rest;
			b->size = size;
		}
		b->free = 0;
		b->async_node = NULL;
		b->user_allowed = 0;
		return b;
	}
	LOG("proc %d: out of binder buffer space for %zu bytes", p->tgid, size);
	return NULL;
}

static void buf_free(struct proc *p, struct buffer *b) {
	b->free = 1;
	struct buffer *prev = NULL;
	for (struct buffer *x = p->bufs; x; prev = x, x = x->next) {
		if (x != b) continue;
		if (b->next && b->next->free) {
			struct buffer *n = b->next;
			b->size += n->size;
			b->next = n->next;
			free(n);
		}
		if (prev && prev->free) {
			prev->size += b->size;
			prev->next = b->next;
			free(b);
		}
		return;
	}
}

static struct buffer *buf_by_uptr(struct proc *p, uint64_t uptr) {
	if (uptr < p->ubase) return NULL;
	size_t off = uptr - p->ubase;
	for (struct buffer *b = p->bufs; b; b = b->next)
		if (b->off == off && !b->free) return b;
	return NULL;
}

/* ---- threads and procs ---- */

/* A thread has one entry per binder instance it uses (binder, hwbinder, vndbinder). */
static struct thread *thread_get(struct proc *p, pid_t tid) {
	struct thread *t;
	for (t = thash[tid % THASH]; t; t = t->hnext)
		if (t->tid == tid && t->proc == p) return t;
	t = calloc(1, sizeof *t);
	t->proc = p;
	t->tid = tid;
	t->next = p->threads;
	p->threads = t;
	t->hnext = thash[tid % THASH];
	thash[tid % THASH] = t;
	return t;
}

static void thread_unhash(struct thread *t) {
	if (t->tid < 0) return;
	struct thread **pp = &thash[t->tid % THASH];
	while (*pp && *pp != t) pp = &(*pp)->hnext;
	if (*pp) *pp = t->hnext;
}

static struct proc *proc_by_file(dev_t dev, ino_t ino) {
	for (struct proc *p = procs; p; p = p->next)
		if (!p->dead && ((p->ino == ino && p->dev == dev) || (p->pollable && p->poll_ino == ino && p->poll_dev == dev)))
			return p;
	return NULL;
}

static void wake_thread(struct thread *t);
static void wake_proc(struct proc *p);

static void queue_thread(struct thread *t, struct work *w) {
	q_push(&t->todo, w);
}

/* ---- nodes and refs (follow drivers/android/binder.c, Linux 4.9) ---- */

static struct node *node_get(struct proc *p, uint64_t ptr) {
	for (struct node *n = p->nodes; n; n = n->next)
		if (n->ptr == ptr) return n;
	return NULL;
}

static struct node *node_new(struct proc *p, uint64_t ptr, uint64_t cookie) {
	struct node *n = calloc(1, sizeof *n);
	n->proc = p;
	n->ptr = ptr;
	n->cookie = cookie;
	n->id = next_node_id++;
	n->work.kind = W_NODE;
	n->work.node = n;
	n->next = p->nodes;
	p->nodes = n;
	return n;
}

static void node_free(struct node *n) {
	q_remove(&n->work);
	if (n->proc) {
		struct node **pp = &n->proc->nodes;
		while (*pp && *pp != n) pp = &(*pp)->next;
		if (*pp) *pp = n->next;
	}
	for (int i = 0; i < NPH; i++)
		if (n == ctx_mgrs[i]) ctx_mgrs[i] = NULL;
	free(n);
}

static void node_inc(struct node *n, int strong, int internal, struct queue *target) {
	if (strong) {
		if (internal) n->internal_strong++; else n->local_strong++;
		if (!n->has_strong && target && !n->work.in) q_push(target, &n->work);
	} else {
		if (!internal) n->local_weak++;
		if (!n->has_weak && target && !n->work.in) q_push(target, &n->work);
	}
}

static void node_dec(struct node *n, int strong, int internal) {
	if (strong) {
		if (internal) n->internal_strong--; else n->local_strong--;
		if (n->local_strong || n->internal_strong) return;
	} else {
		if (!internal) n->local_weak--;
		if (n->local_weak || n->refs) return;
	}
	if (n->proc && (n->has_strong || n->has_weak)) {
		if (!n->work.in) {
			q_push(&n->proc->todo, &n->work);
			wake_proc(n->proc);
		}
	} else if (!n->refs && !n->local_strong && !n->local_weak) {
		node_free(n);
	}
}

static struct ref *ref_get(struct proc *p, uint32_t desc) {
	for (struct ref *r = p->refs; r; r = r->next)
		if (r->desc == desc) return r;
	return NULL;
}

static struct ref *ref_for_node(struct proc *p, struct node *n) {
	for (struct ref *r = p->refs; r; r = r->next)
		if (r->node == n) return r;
	struct ref *r = calloc(1, sizeof *r);
	r->proc = p;
	r->node = n;
	uint32_t desc = (n == ctx_mgrs[p->ctx]) ? 0 : 1;
	for (;;) {
		int used = 0;
		for (struct ref *x = p->refs; x; x = x->next)
			if (x->desc == desc) { used = 1; break; }
		if (!used) break;
		desc++;
	}
	r->desc = desc;
	r->next = p->refs;
	p->refs = r;
	r->node_next = n->refs;
	n->refs = r;
	return r;
}

static void ref_delete(struct ref *r) {
	struct node *n = r->node;
	struct ref **pp = &r->proc->refs;
	while (*pp && *pp != r) pp = &(*pp)->next;
	if (*pp) *pp = r->next;
	if (r->strong) node_dec(n, 1, 1);
	pp = &n->refs;
	while (*pp && *pp != r) pp = &(*pp)->node_next;
	if (*pp) *pp = r->node_next;
	node_dec(n, 0, 1);
	if (r->death) {
		struct death *d = r->death;
		q_remove(&d->work);
		d->ref = NULL;
		if (!d->delivered) free(d); /* delivered ones wait for BC_DEAD_BINDER_DONE */
	}
	free(r);
}

static void ref_inc(struct ref *r, int strong, struct queue *target) {
	if (strong) {
		if (r->strong == 0) node_inc(r->node, 1, 1, target);
		r->strong++;
	} else {
		if (r->weak == 0) node_inc(r->node, 0, 1, target);
		r->weak++;
	}
}

static void ref_dec(struct ref *r, int strong) {
	if (strong) {
		if (r->strong == 0) return;
		r->strong--;
		if (r->strong == 0) node_dec(r->node, 1, 1);
	} else {
		if (r->weak == 0) return;
		r->weak--;
	}
	if (r->strong == 0 && r->weak == 0) ref_delete(r);
}

/* ---- transactions ---- */

static void txn_free(struct txn *t) {
	q_remove(&t->work);
	for (int i = 0; i < t->nfds; i++)
		if (t->fds[i].fd >= 0) close(t->fds[i].fd);
	free(t->fds);
	free(t);
}

static void buffer_release(struct proc *p, struct buffer *b, int failed) {
	if (b->target_node) {
		if (!p->dead) node_dec(b->target_node, 1, 0);
		b->target_node = NULL;
	}
	if (!b->offs_size || !p->map) return;
	uint8_t *base = p->map + b->off;
	uint64_t *offs = (uint64_t *)(base + ALIGN8(b->data_size));
	size_t n = b->offs_size / sizeof(uint64_t);
	for (size_t i = 0; i < n; i++) {
		if (offs[i] + sizeof(struct flat_binder_object) > b->data_size) continue;
		struct flat_binder_object *fp = (struct flat_binder_object *)(base + offs[i]);
		switch (fp->hdr.type) {
		case BINDER_TYPE_BINDER:
		case BINDER_TYPE_WEAK_BINDER: {
			struct node *nd = node_get(p, fp->binder);
			if (nd) node_dec(nd, fp->hdr.type == BINDER_TYPE_BINDER, 0);
			break;
		}
		case BINDER_TYPE_HANDLE:
		case BINDER_TYPE_WEAK_HANDLE: {
			struct ref *r = ref_get(p, fp->handle);
			if (r) ref_dec(r, fp->hdr.type == BINDER_TYPE_HANDLE);
			break;
		}
		case BINDER_TYPE_FD:
			if (failed) { /* never installed */ }
			break;
		}
	}
}

/* Pop t from its sender's stack and give the sender a failed reply. */
static void send_failed_reply(struct txn *t, uint32_t error) {
	while (t) {
		struct thread *target = t->from;
		if (target) {
			if (target->stack == t) target->stack = t->from_parent;
			struct work *w = calloc(1, sizeof *w);
			w->kind = W_CMD;
			w->cmd = error;
			queue_thread(target, w);
			wake_thread(target);
			if (t->buf && t->to_proc && !t->to_proc->dead) {
				buffer_release(t->to_proc, t->buf, 1);
				buf_free(t->to_proc, t->buf);
			}
			txn_free(t);
			return;
		}
		struct txn *next = t->from_parent;
		txn_free(t);
		t = next;
	}
}

static void return_error(struct thread *th, uint32_t cmd) {
	struct work *w = calloc(1, sizeof *w);
	w->kind = W_CMD;
	w->cmd = cmd;
	queue_thread(th, w);
}

static size_t object_size(uint32_t type) {
	switch (type) {
	case BINDER_TYPE_BINDER: case BINDER_TYPE_WEAK_BINDER:
	case BINDER_TYPE_HANDLE: case BINDER_TYPE_WEAK_HANDLE:
	case BINDER_TYPE_FD: return sizeof(struct flat_binder_object);
	case BINDER_TYPE_PTR: return sizeof(struct binder_buffer_object);
	case BINDER_TYPE_FDA: return sizeof(struct binder_fd_array_object);
	default: return 0;
	}
}

/* Security context given to a context manager that asks for its callers' (permissive guest). */
#define GUEST_SECCTX "u:r:init:s0"

static void do_transaction(struct thread *th, struct binder_transaction_data *tr, int reply, uint64_t buffers_size) {
	struct proc *p = th->proc;
	struct proc *tproc;
	struct thread *tthread = NULL;
	struct node *tnode = NULL;
	struct txn *in_reply_to = NULL;

	if (reply) {
		in_reply_to = th->stack;
		if (!in_reply_to || in_reply_to->to_thread != th) {
			LOG("%d:%d BC_REPLY with no transaction", p->tgid, th->tid);
			return_error(th, BR_FAILED_REPLY);
			return;
		}
		th->stack = in_reply_to->to_parent;
		tthread = in_reply_to->from;
		if (!tthread) {
			/* The caller died. As the kernel driver: the reply is dropped and the replier gets
			 * BR_TRANSACTION_COMPLETE (7.1's servicemanager exits on BR_DEAD_REPLY). */
			txn_free(in_reply_to);
			struct work *w = calloc(1, sizeof *w);
			w->kind = W_COMPLETE;
			queue_thread(th, w);
			return;
		}
		if (tthread->stack != in_reply_to) {
			LOG("%d:%d reply target %d has a different transaction on top", p->tgid, th->tid, tthread->tid);
			return_error(th, BR_FAILED_REPLY);
			return;
		}
		tproc = tthread->proc;
	} else {
		if (tr->target.handle) {
			struct ref *r = ref_get(p, tr->target.handle);
			if (!r) {
				LOG("%d:%d transaction to unknown handle %u", p->tgid, th->tid, tr->target.handle);
				return_error(th, BR_FAILED_REPLY);
				return;
			}
			tnode = r->node;
		} else {
			tnode = ctx_mgrs[p->ctx];
			if (!tnode) {
				return_error(th, BR_DEAD_REPLY);
				return;
			}
		}
		tproc = tnode->proc;
		if (!tproc || tproc->dead) {
			return_error(th, BR_DEAD_REPLY);
			return;
		}
		if (!(tr->flags & TF_ONE_WAY) && th->stack) {
			for (struct txn *x = th->stack; x; x = x->from_parent)
				if (x->from && x->from->proc == tproc) { tthread = x->from; break; }
		}
	}

	struct txn *t = calloc(1, sizeof *t);
	t->id = next_txn_id++;
	t->reply = reply;
	t->oneway = !reply && (tr->flags & TF_ONE_WAY);
	t->from = (!reply && !t->oneway) ? th : NULL;
	t->from_tgid = p->tgid;
	t->sender_euid = guest_euid(p->tgid);
	t->to_proc = tproc;
	t->to_thread = tthread;
	t->node = tnode;
	t->code = tr->code;
	t->flags = tr->flags;
	t->work.kind = W_TXN;
	t->work.t = t;

	size_t dsz = tr->data_size, osz = tr->offsets_size;
	if (osz % sizeof(uint64_t) || dsz > BUF_MAP_SIZE || osz > BUF_MAP_SIZE || buffers_size > BUF_MAP_SIZE || (buffers_size & 7)) {
		LOG("%d:%d bad transaction sizes %zu/%zu/%llu", p->tgid, th->tid, dsz, osz, (unsigned long long)buffers_size);
		free(t);
		return_error(th, BR_FAILED_REPLY);
		return;
	}
	size_t secctx_len = (!reply && tnode && tnode->txn_secctx) ? ALIGN8(sizeof GUEST_SECCTX) : 0;
	size_t sg_start = ALIGN8(dsz) + ALIGN8(osz);
	struct buffer *b = buf_alloc(tproc, sg_start + buffers_size + secctx_len);
	if (!b) {
		free(t);
		return_error(th, BR_FAILED_REPLY);
		return;
	}
	b->data_size = dsz;
	b->offs_size = osz;
	b->secctx_off = 0;
	b->target_node = NULL;
	if (!reply && tnode) {
		node_inc(tnode, 1, 0, NULL);
		b->target_node = tnode;
	}
	if (secctx_len) {
		b->secctx_off = sg_start + buffers_size;
		memcpy(tproc->map + b->off + b->secctx_off, GUEST_SECCTX, sizeof GUEST_SECCTX);
	}
	size_t sg_used = 0;
	t->buf = b;
	uint8_t *dst = tproc->map + b->off;
	uint64_t *offs = (uint64_t *)(dst + ALIGN8(dsz));
	if (mem_read(p->tgid, tr->data.ptr.buffer, dst, dsz) < 0 ||
	    mem_read(p->tgid, tr->data.ptr.offsets, offs, osz) < 0) {
		LOG("%d:%d cannot read transaction data", p->tgid, th->tid);
		b->offs_size = 0;
		buf_free(tproc, b);
		free(t);
		return_error(th, BR_FAILED_REPLY);
		return;
	}

	size_t nobj = osz / sizeof(uint64_t);
	for (size_t i = 0; i < nobj; i++) {
		uint32_t otype = 0;
		if (offs[i] + sizeof otype <= dsz) memcpy(&otype, dst + offs[i], sizeof otype);
		size_t osize = object_size(otype);
		if (!osize || offs[i] + osize > dsz || (offs[i] & 3)) {
			LOG("%d:%d bad object at offset %llu (type %#x)", p->tgid, th->tid, (unsigned long long)offs[i], otype);
			b->offs_size = i * sizeof(uint64_t);
			goto fail;
		}
		struct flat_binder_object *fp = (struct flat_binder_object *)(dst + offs[i]);
		switch (fp->hdr.type) {
		case BINDER_TYPE_PTR: {
			/* Scatter-gather: copy the sender's buffer after the offsets, and point the parent's
			 * pointer to the copy. */
			struct binder_buffer_object *bp = (struct binder_buffer_object *)(dst + offs[i]);
			size_t len = ALIGN8(bp->length);
			if (sg_used + len > buffers_size) {
				LOG("%d:%d scatter-gather buffers exceed %llu bytes", p->tgid, th->tid, (unsigned long long)buffers_size);
				b->offs_size = i * sizeof(uint64_t);
				goto fail;
			}
			uint8_t *copy = dst + sg_start + sg_used;
			if (bp->length && mem_read(p->tgid, bp->buffer, copy, bp->length) < 0) {
				LOG("%d:%d cannot read a scatter-gather buffer", p->tgid, th->tid);
				b->offs_size = i * sizeof(uint64_t);
				goto fail;
			}
			uint64_t new_addr = tproc->ubase + b->off + sg_start + sg_used;
			if (bp->flags & BINDER_BUFFER_FLAG_HAS_PARENT) {
				if (bp->parent >= i) { b->offs_size = i * sizeof(uint64_t); goto fail; }
				struct binder_buffer_object *parent = (struct binder_buffer_object *)(dst + offs[bp->parent]);
				if (parent->hdr.type != BINDER_TYPE_PTR || bp->parent_offset + 8 > parent->length) {
					b->offs_size = i * sizeof(uint64_t);
					goto fail;
				}
				memcpy(tproc->map + (parent->buffer - tproc->ubase) + bp->parent_offset, &new_addr, 8);
			}
			bp->buffer = new_addr;
			sg_used += len;
			break;
		}
		case BINDER_TYPE_FDA: {
			struct binder_fd_array_object *fa = (struct binder_fd_array_object *)(dst + offs[i]);
			if (fa->parent >= i) { b->offs_size = i * sizeof(uint64_t); goto fail; }
			struct binder_buffer_object *parent = (struct binder_buffer_object *)(dst + offs[fa->parent]);
			if (parent->hdr.type != BINDER_TYPE_PTR || fa->parent_offset + fa->num_fds * 4 > parent->length) {
				b->offs_size = i * sizeof(uint64_t);
				goto fail;
			}
			size_t base_off = (parent->buffer - tproc->ubase) - b->off + fa->parent_offset;
			for (uint64_t k = 0; k < fa->num_fds; k++) {
				uint32_t sender_fd;
				memcpy(&sender_fd, tproc->map + b->off + base_off + 4 * k, 4);
				int sfd = (int)syscall(__NR_pidfd_getfd, p->pidfd, (int)sender_fd, 0);
				if (sfd < 0) {
					LOG("%d:%d pidfd_getfd %u: %s", p->tgid, th->tid, sender_fd, strerror(errno));
					b->offs_size = i * sizeof(uint64_t);
					goto fail;
				}
				t->fds = realloc(t->fds, (t->nfds + 1) * sizeof *t->fds);
				t->fds[t->nfds].pos = base_off + 4 * k;
				t->fds[t->nfds].fd = sfd;
				t->nfds++;
			}
			break;
		}
		case BINDER_TYPE_BINDER:
		case BINDER_TYPE_WEAK_BINDER: {
			struct node *n = node_get(p, fp->binder);
			if (!n) {
				n = node_new(p, fp->binder, fp->cookie);
				n->flags = fp->flags;
				/* Services that check their callers' SELinux contexts (keystore2) ask for them. */
				if (fp->flags & FLAT_BINDER_FLAG_TXN_SECURITY_CTX) n->txn_secctx = 1;
			}
			if (fp->cookie != n->cookie) {
				LOG("%d:%d node %#llx cookie mismatch", p->tgid, th->tid, (unsigned long long)fp->binder);
				b->offs_size = i * sizeof(uint64_t);
				goto fail;
			}
			struct ref *r = ref_for_node(tproc, n);
			int strong = fp->hdr.type == BINDER_TYPE_BINDER;
			fp->hdr.type = strong ? BINDER_TYPE_HANDLE : BINDER_TYPE_WEAK_HANDLE;
			fp->binder = 0;
			fp->handle = r->desc;
			fp->cookie = 0;
			ref_inc(r, strong, &th->todo);
			break;
		}
		case BINDER_TYPE_HANDLE:
		case BINDER_TYPE_WEAK_HANDLE: {
			struct ref *r = ref_get(p, fp->handle);
			if (!r) {
				LOG("%d:%d object with unknown handle %u", p->tgid, th->tid, fp->handle);
				b->offs_size = i * sizeof(uint64_t);
				goto fail;
			}
			int strong = fp->hdr.type == BINDER_TYPE_HANDLE;
			struct node *n = r->node;
			if (n->proc == tproc) {
				fp->hdr.type = strong ? BINDER_TYPE_BINDER : BINDER_TYPE_WEAK_BINDER;
				fp->binder = n->ptr;
				fp->cookie = n->cookie;
				node_inc(n, strong, 0, NULL);
			} else {
				struct ref *nr = ref_for_node(tproc, n);
				fp->binder = 0;
				fp->handle = nr->desc;
				fp->cookie = 0;
				ref_inc(nr, strong, NULL);
			}
			break;
		}
		case BINDER_TYPE_FD: {
			int sfd = (int)syscall(__NR_pidfd_getfd, p->pidfd, (int)fp->handle, 0);
			if (sfd < 0) {
				LOG("%d:%d pidfd_getfd %u: %s", p->tgid, th->tid, fp->handle, strerror(errno));
				b->offs_size = i * sizeof(uint64_t);
				goto fail;
			}
			t->fds = realloc(t->fds, (t->nfds + 1) * sizeof *t->fds);
			t->fds[t->nfds].pos = offs[i] + offsetof(struct flat_binder_object, handle);
			t->fds[t->nfds].fd = sfd;
			t->nfds++;
			fp->handle = (uint32_t)-1;
			break;
		}
		default:
			LOG("%d:%d unsupported object type %#x", p->tgid, th->tid, fp->hdr.type);
			b->offs_size = i * sizeof(uint64_t);
			goto fail;
		}
	}

	{
		struct work *w = calloc(1, sizeof *w);
		w->kind = W_COMPLETE;
		queue_thread(th, w);
	}

	if (reply) {
		tthread->stack = in_reply_to->from_parent;
		txn_free(in_reply_to);
		queue_thread(tthread, &t->work);
		wake_thread(tthread);
	} else if (!t->oneway) {
		t->from_parent = th->stack;
		th->stack = t;
		if (tthread) {
			queue_thread(tthread, &t->work);
			wake_thread(tthread);
		} else {
			q_push(&tproc->todo, &t->work);
			wake_proc(tproc);
		}
	} else {
		b->async_node = tnode;
		if (tnode->has_async) {
			q_push(&tnode->async_todo, &t->work);
		} else {
			tnode->has_async = 1;
			q_push(&tproc->todo, &t->work);
			wake_proc(tproc);
		}
	}
	return;

fail:
	buffer_release(tproc, b, 1);
	buf_free(tproc, b);
	if (reply) th->stack = in_reply_to; /* leave the reply pending as the kernel does on failure */
	t->buf = NULL;
	txn_free(t);
	return_error(th, BR_FAILED_REPLY);
}

static void free_buffer_cmd(struct thread *th, uint64_t uptr) {
	struct proc *p = th->proc;
	struct buffer *b = buf_by_uptr(p, uptr);
	if (!b) {
		LOG("%d:%d BC_FREE_BUFFER %#llx: no such buffer", p->tgid, th->tid, (unsigned long long)uptr);
		return;
	}
	if (b->async_node) {
		struct node *n = b->async_node;
		struct work *w = q_pop(&n->async_todo);
		if (w) {
			q_push(&p->todo, w);
			/* Deliver after this command batch. */
		} else {
			n->has_async = 0;
		}
	}
	buffer_release(p, b, 0);
	buf_free(p, b);
}

/* ---- death notifications ---- */

static void queue_death(struct death *d, struct thread *th) {
	if (d->work.in) return;
	if (th && (th->looper & (LOOPER_REGISTERED | LOOPER_ENTERED))) {
		queue_thread(th, &d->work);
	} else {
		q_push(&d->proc->todo, &d->work);
		wake_proc(d->proc);
	}
}

/* ---- write commands ---- */

static int do_write(struct thread *th, uint8_t *buf, size_t size, size_t *consumed) {
	struct proc *p = th->proc;
	size_t pos = *consumed;
	while (pos + 4 <= size) {
		uint32_t cmd;
		memcpy(&cmd, buf + pos, 4);
		size_t len = _IOC_SIZE(cmd);
		if (pos + 4 + len > size) break;
		uint8_t *a = buf + pos + 4;
		pos += 4 + len;
		switch (cmd) {
		case BC_INCREFS:
		case BC_ACQUIRE:
		case BC_RELEASE:
		case BC_DECREFS: {
			uint32_t desc;
			memcpy(&desc, a, 4);
			struct ref *r;
			if (desc == 0 && ctx_mgrs[p->ctx] && (cmd == BC_INCREFS || cmd == BC_ACQUIRE))
				r = ref_for_node(p, ctx_mgrs[p->ctx]);
			else
				r = ref_get(p, desc);
			if (!r) {
				LOG("%d:%d refcount command %#x on unknown handle %u", p->tgid, th->tid, cmd, desc);
				break;
			}
			if (cmd == BC_INCREFS) ref_inc(r, 0, &th->todo);
			else if (cmd == BC_ACQUIRE) ref_inc(r, 1, &th->todo);
			else if (cmd == BC_RELEASE) ref_dec(r, 1);
			else ref_dec(r, 0);
			break;
		}
		case BC_INCREFS_DONE:
		case BC_ACQUIRE_DONE: {
			struct binder_ptr_cookie pc;
			memcpy(&pc, a, sizeof pc);
			struct node *n = node_get(p, pc.ptr);
			if (!n || n->cookie != pc.cookie) {
				LOG("%d:%d %s for unknown node %#llx", p->tgid, th->tid,
				    cmd == BC_ACQUIRE_DONE ? "BC_ACQUIRE_DONE" : "BC_INCREFS_DONE", (unsigned long long)pc.ptr);
				break;
			}
			if (cmd == BC_ACQUIRE_DONE) {
				n->pending_strong = 0;
				node_dec(n, 1, 0);
			} else {
				n->pending_weak = 0;
				node_dec(n, 0, 0);
			}
			break;
		}
		case BC_FREE_BUFFER: {
			uint64_t ptr;
			memcpy(&ptr, a, 8);
			free_buffer_cmd(th, ptr);
			break;
		}
		case BC_TRANSACTION:
		case BC_REPLY: {
			struct binder_transaction_data tr;
			memcpy(&tr, a, sizeof tr);
			do_transaction(th, &tr, cmd == BC_REPLY, 0);
			break;
		}
		case BC_TRANSACTION_SG:
		case BC_REPLY_SG: {
			struct binder_transaction_data_sg sg;
			memcpy(&sg, a, sizeof sg);
			do_transaction(th, &sg.transaction_data, cmd == BC_REPLY_SG, sg.buffers_size);
			break;
		}
		case BC_REGISTER_LOOPER:
			if (p->requested_threads > 0) {
				p->requested_threads--;
				p->requested_started++;
			}
			th->looper |= LOOPER_REGISTERED;
			break;
		case BC_ENTER_LOOPER:
			th->looper |= LOOPER_ENTERED;
			break;
		case BC_EXIT_LOOPER:
			th->looper |= LOOPER_EXITED;
			break;
		case BC_REQUEST_DEATH_NOTIFICATION:
		case BC_CLEAR_DEATH_NOTIFICATION: {
			struct binder_handle_cookie hc;
			memcpy(&hc, a, sizeof hc);
			struct ref *r = ref_get(p, hc.handle);
			if (!r) {
				LOG("%d:%d death command on unknown handle %u", p->tgid, th->tid, hc.handle);
				break;
			}
			if (cmd == BC_REQUEST_DEATH_NOTIFICATION) {
				if (r->death) break;
				struct death *d = calloc(1, sizeof *d);
				d->cookie = hc.cookie;
				d->ref = r;
				d->proc = p;
				d->what = D_DEAD;
				d->work.kind = W_DEATH;
				d->work.death = d;
				r->death = d;
				/* Already dead: to the process, as the kernel does (since 4.14), not to this thread. A
				 * thread that registers while handling a transaction would get BR_DEAD_BINDER while it
				 * waits for the reply to a later call, and run the recipient nested in that call
				 * (system_server then deadlocked when SystemUI died while registering an organizer). */
				if (!r->node->proc || r->node->proc->dead) queue_death(d, NULL);
			} else {
				struct death *d = r->death;
				if (!d || d->cookie != hc.cookie) break;
				r->death = NULL;
				d->ref = NULL;
				if (d->work.in) {
					/* BR_DEAD_BINDER still queued: send it, then BR_CLEAR_DEATH_NOTIFICATION_DONE after BC_DEAD_BINDER_DONE. */
					d->clear = 1;
				} else if (d->delivered) {
					d->clear = 1;
				} else {
					d->what = D_CLEAR;
					queue_death(d, th);
				}
			}
			break;
		}
		case GD_BC_REQUEST_FREEZE_NOTIFICATION:
		case GD_BC_CLEAR_FREEZE_NOTIFICATION: {
			/* Freeze notifications (Android 16 and later): guest processes are never frozen, so
			 * the state reported at once stays true. */
			struct binder_handle_cookie hc;
			memcpy(&hc, a, sizeof hc);
			struct work *w = calloc(1, sizeof *w);
			w->kind = W_FREEZE;
			w->cmd = cmd == GD_BC_REQUEST_FREEZE_NOTIFICATION ? GD_BR_FROZEN_BINDER : GD_BR_CLEAR_FREEZE_NOTIFICATION_DONE;
			w->cookie = hc.cookie;
			queue_thread(th, w);
			break;
		}
		case GD_BC_FREEZE_NOTIFICATION_DONE:
			break;
		case BC_DEAD_BINDER_DONE: {
			uint64_t cookie;
			memcpy(&cookie, a, 8);
			struct death **pp = &p->delivered;
			while (*pp && (*pp)->cookie != cookie) pp = &(*pp)->dnext;
			struct death *d = *pp;
			if (!d) break;
			*pp = d->dnext;
			d->delivered = 0;
			if (d->clear) {
				d->what = D_CLEAR;
				queue_death(d, th);
			}
			break;
		}
		default:
			LOG("%d:%d unsupported command %#x ignored", p->tgid, th->tid, cmd);
			break;
		}
	}
	*consumed = pos;
	return 0;
}

/* ---- read side ---- */

static int ready_threads(struct proc *p) {
	int n = 0;
	for (struct thread *t = p->threads; t; t = t->next)
		if (t->waiting && t->wait_proc_work) n++;
	return n;
}

/* Fill the read buffer of th. Returns bytes written to out (0 means nothing to deliver). */
static size_t fill(struct thread *th, uint64_t notif_id, uint8_t *out, size_t cap, int first) {
	struct proc *p = th->proc;
	size_t pos = 0;
	int wait_proc = th->stack == NULL && th->todo.head == NULL;
	if (first) {
		if (cap < 4) return 0;
		uint32_t c = BR_NOOP;
		memcpy(out, &c, 4);
		pos = 4;
	}
	size_t start = pos;
	for (;;) {
		struct work *w;
		if (th->todo.head) w = th->todo.head;
		else if (wait_proc && p->todo.head) w = p->todo.head;
		else break;
		if (cap - pos < 4 + sizeof(struct binder_transaction_data_secctx)) break;
		q_remove(w);
		switch (w->kind) {
		case W_CMD: {
			memcpy(out + pos, &w->cmd, 4);
			pos += 4;
			free(w);
			break;
		}
		case W_COMPLETE: {
			uint32_t c = BR_TRANSACTION_COMPLETE;
			memcpy(out + pos, &c, 4);
			pos += 4;
			free(w);
			break;
		}
		case W_FREEZE: {
			memcpy(out + pos, &w->cmd, 4);
			memcpy(out + pos + 4, &w->cookie, 8);
			pos += 12;
			if (w->cmd == GD_BR_FROZEN_BINDER) { /* struct binder_frozen_state_info: cookie, is_frozen, reserved */
				memset(out + pos, 0, 8);
				pos += 8;
			}
			free(w);
			break;
		}
		case W_NODE: {
			struct node *n = w->node;
			int strong = n->internal_strong || n->local_strong;
			int weak = n->refs || n->local_weak || strong;
			int had_strong = n->has_strong, had_weak = n->has_weak;
			if (weak && !had_weak) { n->has_weak = 1; n->pending_weak = 1; n->local_weak++; }
			if (strong && !had_strong) { n->has_strong = 1; n->pending_strong = 1; n->local_strong++; }
			if (!strong && had_strong) n->has_strong = 0;
			if (!weak && had_weak) n->has_weak = 0;
			struct binder_ptr_cookie pc = { n->ptr, n->cookie };
			uint32_t cmds[4];
			int nc = 0;
			if (weak && !had_weak) cmds[nc++] = BR_INCREFS;
			if (strong && !had_strong) cmds[nc++] = BR_ACQUIRE;
			if (!strong && had_strong) cmds[nc++] = BR_RELEASE;
			if (!weak && had_weak) cmds[nc++] = BR_DECREFS;
			if (!weak && !strong) node_free(n);
			for (int i = 0; i < nc; i++) {
				if (cap - pos < 4 + sizeof pc) break; /* cannot happen: room for a transaction was checked */
				memcpy(out + pos, &cmds[i], 4);
				memcpy(out + pos + 4, &pc, sizeof pc);
				pos += 4 + sizeof pc;
			}
			break;
		}
		case W_DEATH: {
			struct death *d = w->death;
			uint32_t c = d->what == D_CLEAR ? BR_CLEAR_DEATH_NOTIFICATION_DONE : BR_DEAD_BINDER;
			memcpy(out + pos, &c, 4);
			memcpy(out + pos + 4, &d->cookie, 8);
			pos += 12;
			if (d->what == D_CLEAR) {
				free(d);
			} else {
				d->delivered = 1;
				d->dnext = p->delivered;
				p->delivered = d;
				/* A recipient can make calls: end the read here, as the kernel does. libbinder runs
				 * commands left in its read buffer while it waits for a reply, so a second
				 * BR_DEAD_BINDER would run nested in the first recipient's call (system_server
				 * deadlocked on the window lock when SystemUI's display area organizers died). */
				goto done;
			}
			break;
		}
		case W_TXN: {
			struct txn *t = w->t;
			struct buffer *b = t->buf;
			int ok = 1;
			for (int i = 0; i < t->nfds; i++) {
				int nfd = install_fd(notif_id, t->fds[i].fd, 0, 0);
				if (nfd < 0) {
					LOG("%d:%d ADDFD: %s", p->tgid, th->tid, strerror(errno));
					ok = 0;
					break;
				}
				close(t->fds[i].fd);
				t->fds[i].fd = -1;
				uint32_t v = (uint32_t)nfd;
				memcpy(p->map + b->off + t->fds[i].pos, &v, 4);
			}
			if (!ok) {
				/* Thread no longer in the ioctl: put the transaction back. */
				if (w == &t->work) {
					if (wait_proc && !t->to_thread) {
						t->work.next = p->todo.head;
						t->work.in = &p->todo;
						p->todo.head = &t->work;
						if (!p->todo.tail) p->todo.tail = &t->work;
					} else {
						t->work.next = th->todo.head;
						t->work.in = &th->todo;
						th->todo.head = &t->work;
						if (!th->todo.tail) th->todo.tail = &t->work;
					}
				}
				return pos > start ? pos : 0;
			}
			struct binder_transaction_data tr;
			memset(&tr, 0, sizeof tr);
			uint32_t c;
			if (t->reply) {
				c = BR_REPLY;
			} else {
				c = BR_TRANSACTION;
				tr.target.ptr = t->node->ptr;
				tr.cookie = t->node->cookie;
			}
			tr.code = t->code;
			tr.flags = t->flags;
			tr.sender_pid = t->from ? t->from_tgid : 0;
			tr.sender_euid = t->sender_euid;
			tr.data_size = b->data_size;
			tr.offsets_size = b->offs_size;
			tr.data.ptr.buffer = p->ubase + b->off;
			tr.data.ptr.offsets = p->ubase + b->off + ALIGN8(b->data_size);
			b->user_allowed = 1;
			if (b->secctx_off) {
				struct binder_transaction_data_secctx sc = { .transaction_data = tr,
				                                             .secctx = p->ubase + b->off + b->secctx_off };
				c = BR_TRANSACTION_SEC_CTX;
				memcpy(out + pos, &c, 4);
				memcpy(out + pos + 4, &sc, sizeof sc);
				pos += 4 + sizeof sc;
			} else {
				memcpy(out + pos, &c, 4);
				memcpy(out + pos + 4, &tr, sizeof tr);
				pos += 4 + sizeof tr;
			}
			if (!t->reply && !t->oneway) {
				t->to_parent = th->stack;
				t->to_thread = th;
				th->stack = t;
			} else {
				t->buf = NULL;
				free(t->fds);
				free(t);
			}
			/* After a transaction or reply, return to user space as the kernel does. */
			goto done;
		}
		}
	}
done:
	if (pos == start) return 0;
	if (first && p->requested_threads == 0 && ready_threads(p) == 0 &&
	    p->requested_started < p->max_threads &&
	    (th->looper & (LOOPER_REGISTERED | LOOPER_ENTERED))) {
		p->requested_threads++;
		uint32_t c = BR_SPAWN_LOOPER;
		memcpy(out, &c, 4);
		DBG("proc %d: BR_SPAWN_LOOPER", p->tgid);
	}
	return pos;
}

/* Try to complete th's read; responds to its notification when something was delivered. */
static int complete_read(struct thread *th, uint64_t id, uint64_t bwr_addr, struct binder_write_read *bwr) {
	struct proc *p = th->proc;
	size_t avail = bwr->read_size > bwr->read_consumed ? bwr->read_size - bwr->read_consumed : 0;
	if (avail > 256 * 1024) avail = 256 * 1024;
	uint8_t *out = malloc(avail ? avail : 1);
	size_t n = fill(th, id, out, avail, bwr->read_consumed == 0);
	if (!n) {
		free(out);
		return 0;
	}
	if (mem_write(p->tgid, bwr->read_buffer + bwr->read_consumed, out, n) < 0)
		LOG("%d:%d cannot write read buffer: %s", p->tgid, th->tid, strerror(errno));
	free(out);
	bwr->read_consumed += n;
	mem_write(p->tgid, bwr_addr, bwr, sizeof *bwr);
	respond(id, 0, 0);
	return 1;
}

static void wake_thread(struct thread *t) {
	if (!t->waiting) return;
	if (!notif_valid(t->notif_id)) {
		t->waiting = 0;
		return;
	}
	t->waiting = 0;
	if (!complete_read(t, t->notif_id, t->bwr_addr, &t->bwr)) {
		/* Nothing for this thread after all. */
		t->waiting = 1;
		t->wait_proc_work = t->stack == NULL && t->todo.head == NULL;
	}
}

static void wake_proc(struct proc *p) {
	for (struct thread *t = p->threads; t && p->todo.head; t = t->next) {
		if (!t->waiting || !t->wait_proc_work) continue;
		wake_thread(t);
	}
}

/* ---- process lifecycle ---- */

static void thread_release(struct thread *th) {
	struct txn *t = th->stack, *send_reply = NULL;
	while (t) {
		if (t->to_thread == th) {
			t->to_thread = NULL;
			struct txn *next = t->to_parent;
			if (!send_reply) send_reply = t;
			t = next;
		} else if (t->from == th) {
			t->from = NULL;
			t = t->from_parent;
		} else {
			break;
		}
	}
	th->stack = NULL;
	if (send_reply) {
		send_reply->to_proc = NULL; /* buffer belongs to the dying proc */
		send_reply->buf = NULL;
		send_failed_reply(send_reply, BR_DEAD_REPLY);
	}
	struct work *w;
	while ((w = q_pop(&th->todo))) {
		if (w->kind == W_TXN) {
			struct txn *x = w->t;
			if (!x->reply && !x->oneway) { x->buf = NULL; x->to_proc = NULL; send_failed_reply(x, BR_DEAD_REPLY); }
			else { x->buf = NULL; txn_free(x); }
		} else if (w->kind == W_CMD || w->kind == W_COMPLETE) {
			free(w);
		}
	}
}

static void proc_release(struct proc *p) {
	if (p->dead) return;
	p->dead = 1;
	DBG("proc %d released", p->tgid);
	if (p->pidfd >= 0) {
		epoll_ctl(epfd, EPOLL_CTL_DEL, p->pidfd, NULL);
	}
	for (struct thread *t = p->threads; t; t = t->next) thread_release(t);
	struct work *w;
	while ((w = q_pop(&p->todo))) {
		if (w->kind == W_TXN) {
			struct txn *x = w->t;
			if (!x->reply && !x->oneway) { x->buf = NULL; x->to_proc = NULL; send_failed_reply(x, BR_DEAD_REPLY); }
			else { x->buf = NULL; txn_free(x); }
		} else if (w->kind == W_CMD || w->kind == W_COMPLETE) {
			free(w);
		}
	}
	/* Nodes: notify holders of death notifications. */
	struct node *n = p->nodes;
	p->nodes = NULL;
	while (n) {
		struct node *next = n->next;
		q_remove(&n->work);
		n->proc = NULL;
		n->next = NULL;
		for (int i = 0; i < NPH; i++)
			if (n == ctx_mgrs[i]) ctx_mgrs[i] = NULL;
		struct work *aw;
		while ((aw = q_pop(&n->async_todo))) { aw->t->buf = NULL; txn_free(aw->t); }
		if (!n->refs) {
			free(n);
		} else {
			n->local_strong = n->local_weak = 0;
			for (struct ref *r = n->refs; r; r = r->node_next)
				if (r->death && !r->proc->dead) {
					r->death->what = D_DEAD;
					queue_death(r->death, NULL);
				}
		}
		n = next;
	}
	/* Refs held by this proc. */
	while (p->refs) {
		struct ref *r = p->refs;
		if (r->death) {
			q_remove(&r->death->work);
			if (!r->death->delivered) free(r->death);
			else r->death->ref = NULL;
			r->death = NULL;
		}
		ref_delete(r);
	}
	while (p->delivered) {
		struct death *d = p->delivered;
		p->delivered = d->dnext;
		free(d);
	}
	for (struct thread *t = p->threads; t; t = t->next) {
		thread_unhash(t);
		t->tid = -1;
		t->waiting = 0;
	}
	if (p->map) munmap(p->map, BUF_MAP_SIZE);
	p->map = NULL;
	if (p->memfd >= 0) close(p->memfd);
	p->memfd = -1;
	if (p->poll_sv >= 0) close(p->poll_sv);
	p->poll_sv = -1;
	if (p->pidfd >= 0) close(p->pidfd);
	p->pidfd = -1;
	/* The proc struct, its threads and buffers stay allocated (they may be referenced by
	 * transactions); a long-running supervisor would reclaim them here. */
}

/* Whether process tgid still has a descriptor for p's binder file. */
static int proc_fd_present(struct proc *p) {
	char dir[32], path[64];
	snprintf(dir, sizeof dir, "/proc/%d/fd", p->tgid);
	DIR *d = opendir(dir);
	if (!d) return 0;
	struct dirent *e;
	int found = 0;
	while (!found && (e = readdir(d))) {
		if (e->d_name[0] == '.') continue;
		struct stat st;
		snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
		if (stat(path, &st) < 0) continue;
		found = (st.st_dev == p->dev && st.st_ino == p->ino) ||
			(p->pollable && st.st_dev == p->poll_dev && st.st_ino == p->poll_ino);
	}
	closedir(d);
	return found;
}

static struct proc *proc_new(pid_t tgid, int ctx) {
	/* A second open: after exec the old descriptor is gone (close-on-exec); otherwise the
	 * process holds two independent binder instances, as with the kernel driver. */
	for (struct proc *x = procs; x; x = x->next)
		if (x->tgid == tgid && x->ctx == ctx && !x->dead && !proc_fd_present(x)) {
			DBG("proc %d opened binder again (exec): releasing the old instance", tgid);
			proc_release(x);
		}
	struct proc *p = calloc(1, sizeof *p);
	p->tgid = tgid;
	p->ctx = ctx;
	p->serial = next_serial++;
	char name[32];
	snprintf(name, sizeof name, "gdbinder-%d", p->serial);
	p->memfd = (int)syscall(__NR_memfd_create, name, MFD_CLOEXEC);
	if (p->memfd < 0 || ftruncate(p->memfd, BUF_MAP_SIZE) < 0) {
		LOG("memfd: %s", strerror(errno));
		free(p);
		return NULL;
	}
	p->map = mmap(NULL, BUF_MAP_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, p->memfd, 0);
	if (p->map == MAP_FAILED) {
		LOG("mmap: %s", strerror(errno));
		close(p->memfd);
		free(p);
		return NULL;
	}
	struct stat st;
	fstat(p->memfd, &st);
	p->dev = st.st_dev;
	p->ino = st.st_ino;
	p->pidfd = (int)syscall(__NR_pidfd_open, tgid, 0);
	if (p->pidfd >= 0) {
		struct epoll_event ev = { .events = EPOLLIN, .data.ptr = p };
		epoll_ctl(epfd, EPOLL_CTL_ADD, p->pidfd, &ev);
	} else {
		LOG("pidfd_open %d: %s", tgid, strerror(errno));
	}
	p->poll_sv = -1;
	p->next = procs;
	procs = p;
	DBG("proc %d: new binder instance %d", tgid, p->serial);
	return p;
}

/* ---- ioctl dispatch ---- */

/* ---- credential system calls ---- */

static int id_in(uint32_t v, const uint32_t *ids) {
	return v == ids[0] || v == ids[1] || v == ids[2];
}

/* setresuid-style change of ids[0..2] (real, effective, saved); -1 leaves a value. */
static int set_ids(uint32_t *ids, int privileged, uint32_t r, uint32_t e, uint32_t sv) {
	uint32_t keep = (uint32_t)-1;
	if (!privileged) {
		if ((r != keep && !id_in(r, ids)) || (e != keep && !id_in(e, ids)) || (sv != keep && !id_in(sv, ids)))
			return -EPERM;
	}
	if (r != keep) ids[0] = r;
	if (e != keep) ids[1] = e;
	if (sv != keep) ids[2] = sv;
	ids[3] = ids[1];
	return 0;
}

static void handle_cred(void) {
	uint64_t id = req->id;
	pid_t tid = (pid_t)req->pid;
	pid_t tgid = status_field(tid, "Tgid:");
	if (tgid < 0) { respond(id, 0, -ESRCH); return; }
	if (tgid == tracer_pid) { respond_continue(id); return; }
	struct cred *c = cred_get(tgid);
	__u64 *a = req->data.args;
	uint32_t keep = (uint32_t)-1;
	int root = c->uid[1] == 0;
	/* CAP_SETUID (7) and CAP_SETGID (6) in the effective set a process gave itself (capset),
	 * as webview_zygote has to give its isolated renderers their ids. */
	int cap_setuid = root || (c->caps_set && (c->caps[0] & (1u << 7)));
	int cap_setgid = root || (c->caps_set && (c->caps[0] & (1u << 6)));
	int r = 0;
	switch (req->data.nr) {
	case __NR_getuid: respond(id, c->uid[0], 0); return;
	case __NR_geteuid: respond(id, c->uid[1], 0); return;
	case __NR_getgid: respond(id, c->gid[0], 0); return;
	case __NR_getegid: respond(id, c->gid[1], 0); return;
	case __NR_getresuid:
	case __NR_getresgid: {
		uint32_t *ids = req->data.nr == __NR_getresuid ? c->uid : c->gid;
		for (int i = 0; i < 3; i++)
			if (mem_write(tid, a[i], &ids[i], 4) < 0) { respond(id, 0, -EFAULT); return; }
		respond(id, 0, 0);
		return;
	}
	case __NR_setuid:
		if (cap_setuid) r = set_ids(c->uid, 1, (uint32_t)a[0], (uint32_t)a[0], (uint32_t)a[0]);
		else r = set_ids(c->uid, 0, keep, (uint32_t)a[0], keep);
		break;
	case __NR_setgid:
		if (cap_setgid) r = set_ids(c->gid, 1, (uint32_t)a[0], (uint32_t)a[0], (uint32_t)a[0]);
		else r = set_ids(c->gid, 0, keep, (uint32_t)a[0], keep);
		break;
	case __NR_setreuid:
	case __NR_setregid: {
		uint32_t *ids = req->data.nr == __NR_setreuid ? c->uid : c->gid;
		uint32_t rr = (uint32_t)a[0], ee = (uint32_t)a[1];
		uint32_t sv = (rr != keep || (ee != keep && ee != ids[0])) ? (ee != keep ? ee : ids[1]) : keep;
		r = set_ids(ids, req->data.nr == __NR_setreuid ? cap_setuid : cap_setgid, rr, ee, sv);
		break;
	}
	case __NR_setresuid:
		r = set_ids(c->uid, cap_setuid, (uint32_t)a[0], (uint32_t)a[1], (uint32_t)a[2]);
		break;
	case __NR_setresgid:
		r = set_ids(c->gid, cap_setgid, (uint32_t)a[0], (uint32_t)a[1], (uint32_t)a[2]);
		break;
	case __NR_setfsuid:
	case __NR_setfsgid: {
		uint32_t *ids = req->data.nr == __NR_setfsuid ? c->uid : c->gid;
		uint32_t old = ids[3];
		if ((req->data.nr == __NR_setfsuid ? cap_setuid : cap_setgid) || id_in((uint32_t)a[0], ids) || (uint32_t)a[0] == ids[3])
			ids[3] = (uint32_t)a[0];
		respond(id, old, 0);
		return;
	}
	case __NR_getgroups: {
		int size = (int)a[0];
		if (size == 0) { respond(id, c->ngroups, 0); return; }
		if (size < c->ngroups) { respond(id, 0, -EINVAL); return; }
		if (mem_write(tid, a[1], c->groups, (size_t)c->ngroups * 4) < 0) { respond(id, 0, -EFAULT); return; }
		respond(id, c->ngroups, 0);
		return;
	}
	case __NR_setgroups: {
		int n = (int)a[0];
		if (!cap_setgid) { respond(id, 0, -EPERM); return; }
		if (n < 0 || n > 64) { respond(id, 0, -EINVAL); return; }
		uint32_t g[64];
		if (mem_read(tid, a[1], g, (size_t)n * 4) < 0) { respond(id, 0, -EFAULT); return; }
		memcpy(c->groups, g, (size_t)n * 4);
		c->ngroups = n;
		break;
	}
	case __NR_capget: {
		uint32_t hdr[2];
		if (mem_read(tid, a[0], hdr, sizeof hdr) < 0) { respond(id, 0, -EFAULT); return; }
		if (hdr[0] != 0x20080522 && hdr[0] != 0x20071026 && hdr[0] != 0x19980330) {
			hdr[0] = 0x20080522;
			mem_write(tid, a[0], hdr, 4);
			respond(id, 0, a[1] ? -EINVAL : 0);
			return;
		}
		if (a[1]) {
			/* effective, permitted, inheritable for capability words 0 and 1 */
			uint32_t d[6] = { 0 };
			if (c->caps_set) memcpy(d, c->caps, sizeof d);
			else if (root) { d[0] = d[1] = 0xffffffff; d[3] = d[4] = 0x1ff; }
			size_t len = hdr[0] == 0x19980330 ? 12 : 24;
			if (mem_write(tid, a[1], d, len) < 0) { respond(id, 0, -EFAULT); return; }
		}
		break;
	}
	case __NR_capset: {
		/* Kept for capget(): system_server's EventHub, for one, checks CAP_BLOCK_SUSPEND. */
		uint32_t hdr[2];
		if (mem_read(tid, a[0], hdr, sizeof hdr) < 0) { respond(id, 0, -EFAULT); return; }
		size_t len = hdr[0] == 0x19980330 ? 12 : 24;
		uint32_t d[6] = { 0 };
		if (a[1] && mem_read(tid, a[1], d, len) < 0) { respond(id, 0, -EFAULT); return; }
		if (hdr[1] == 0 || (pid_t)hdr[1] == tgid || (pid_t)hdr[1] == tid) {
			memcpy(c->caps, d, sizeof d);
			c->caps_set = 1;
		}
		break;
	}
	case __NR_prctl:
		break;
	case __NR_getsockopt: {
		/* SO_PEERCRED: real peer pid, guest uid and gid of the peer. */
		int pfd = (int)syscall(434 /* pidfd_open */, tgid, 0);
		int sfd = pfd >= 0 ? (int)syscall(438 /* pidfd_getfd */, pfd, (int)a[0], 0) : -1;
		if (pfd >= 0) close(pfd);
		if (sfd < 0) { respond_continue(id); return; }
		struct ucred uc;
		socklen_t ul = sizeof uc;
		int ok = getsockopt(sfd, SOL_SOCKET, SO_PEERCRED, &uc, &ul) == 0;
		close(sfd);
		if (!ok) { respond_continue(id); return; }
		struct cred *pc = cred_find(uc.pid);
		uc.uid = pc ? pc->uid[1] : 0;
		uc.gid = pc ? pc->gid[1] : 0;
		uint32_t olen;
		if (mem_read(tid, a[4], &olen, 4) < 0) { respond(id, 0, -EFAULT); return; }
		if (olen > sizeof uc) olen = sizeof uc;
		if (mem_write(tid, a[3], &uc, olen) < 0 || mem_write(tid, a[4], &olen, 4) < 0) { respond(id, 0, -EFAULT); return; }
		break;
	}
	default:
		respond_continue(id);
		return;
	}
	if (r) DBG("%d: credential call %d refused (%d); uid %u/%u/%u gid %u/%u/%u", tid, (int)req->data.nr, r,
	           c->uid[0], c->uid[1], c->uid[2], c->gid[0], c->gid[1], c->gid[2]);
	else cred_publish(c);
	respond(id, 0, r);
}

/* ---- netlink emulation ---- */

#define NL_FD_MIN 960
#define NL_FD_MAX 1024

struct fakenl {
	struct fakenl *next;
	dev_t dev;
	ino_t ino;    /* guest end */
	int peer;     /* gdsup end: replies are sent here */
	int proto;
};
static struct fakenl *fakenls;

static struct fakenl *fakenl_find(pid_t tid, int fd) {
	char path[64];
	struct stat st;
	snprintf(path, sizeof path, "/proc/%d/fd/%d", tid, fd);
	if (stat(path, &st) < 0) return NULL;
	for (struct fakenl *n = fakenls; n; n = n->next)
		if (n->ino == st.st_ino && n->dev == st.st_dev) return n;
	return NULL;
}

static void handle_netlink_socket(uint64_t id, pid_t tid, int type, int proto) {
	int sv[2];
	int flags = type & (SOCK_NONBLOCK | SOCK_CLOEXEC);
	if (socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | (flags & SOCK_NONBLOCK), 0, sv) < 0) {
		respond(id, 0, -errno);
		return;
	}
	int fd = -1;
	for (int n = NL_FD_MIN; n < NL_FD_MAX; n++) {
		char path[64];
		snprintf(path, sizeof path, "/proc/%d/fd/%d", tid, n);
		if (access(path, F_OK) < 0) { fd = n; break; }
	}
	struct seccomp_notif_addfd a = {
		.id = id, .flags = SECCOMP_ADDFD_FLAG_SETFD, .srcfd = (uint32_t)sv[1],
		.newfd = (uint32_t)fd, .newfd_flags = (flags & SOCK_CLOEXEC) ? O_CLOEXEC : 0,
	};
	if (fd < 0 || ioctl(listener, SECCOMP_IOCTL_NOTIF_ADDFD, &a) < 0) {
		close(sv[0]);
		close(sv[1]);
		respond(id, 0, -EMFILE);
		return;
	}
	struct stat st;
	fstat(sv[1], &st);
	close(sv[1]);
	struct fakenl *n = calloc(1, sizeof *n);
	n->dev = st.st_dev;
	n->ino = st.st_ino;
	n->peer = sv[0];
	n->proto = proto;
	n->next = fakenls;
	fakenls = n;
	DBG("%d: netlink protocol %d emulated at fd %d", tid, proto, fd);
	respond(id, fd, 0);
}

/* Answers a request: an empty dump (NLMSG_DONE), an acknowledgement, or for a lookup the kernel
 * would answer (generic netlink families, rtnetlink GET requests) "no such object". */
/* rtnetlink dumps of links and addresses: the loopback interface, which every Linux system has
 * (Java's NetworkInterface.getNetworkInterfaces() returns null without any; Android 16's
 * EthernetTracker then fails). */
static void nl_attr(uint8_t *buf, size_t *len, uint16_t type, const void *data, size_t n) {
	struct rtattr *a = (struct rtattr *)(buf + *len);
	a->rta_type = type;
	a->rta_len = (unsigned short)RTA_LENGTH(n);
	memcpy(RTA_DATA(a), data, n);
	*len += RTA_ALIGN(a->rta_len);
}

static void netlink_loopback(struct fakenl *n, const struct nlmsghdr *req) {
	uint8_t buf[512];
	memset(buf, 0, sizeof buf);
	struct nlmsghdr *h = (struct nlmsghdr *)buf;
	size_t len = NLMSG_HDRLEN;
	h->nlmsg_flags = NLM_F_MULTI;
	h->nlmsg_seq = req->nlmsg_seq;
	if (req->nlmsg_type == RTM_GETLINK) {
		struct ifinfomsg *i = (struct ifinfomsg *)(buf + len);
		i->ifi_family = AF_UNSPEC;
		i->ifi_type = 772; /* ARPHRD_LOOPBACK */
		i->ifi_index = 1;
		i->ifi_flags = IFF_UP | IFF_LOOPBACK | IFF_RUNNING | IFF_LOWER_UP;
		len += NLMSG_ALIGN(sizeof *i);
		uint32_t mtu = 65536;
		uint8_t mac[6] = { 0 };
		nl_attr(buf, &len, IFLA_IFNAME, "lo", 3);
		nl_attr(buf, &len, IFLA_MTU, &mtu, sizeof mtu);
		nl_attr(buf, &len, IFLA_ADDRESS, mac, sizeof mac);
		nl_attr(buf, &len, IFLA_BROADCAST, mac, sizeof mac);
		h->nlmsg_type = RTM_NEWLINK;
		h->nlmsg_len = (uint32_t)len;
		send(n->peer, buf, len, MSG_DONTWAIT);
		return;
	}
	const struct ifaddrmsg *want = NLMSG_DATA(req);
	int family = req->nlmsg_len >= NLMSG_LENGTH(sizeof *want) ? want->ifa_family : AF_UNSPEC;
	for (int f = 0; f < 2; f++) {
		int fam = f ? AF_INET6 : AF_INET;
		if (family != AF_UNSPEC && family != fam) continue;
		len = NLMSG_HDRLEN;
		memset(buf + len, 0, sizeof buf - len);
		struct ifaddrmsg *a = (struct ifaddrmsg *)(buf + len);
		a->ifa_family = (uint8_t)fam;
		a->ifa_prefixlen = fam == AF_INET ? 8 : 128;
		a->ifa_scope = RT_SCOPE_HOST;
		a->ifa_index = 1;
		a->ifa_flags = IFA_F_PERMANENT;
		len += NLMSG_ALIGN(sizeof *a);
		uint8_t addr[16] = { 0 };
		if (fam == AF_INET) { addr[0] = 127; addr[3] = 1; } else addr[15] = 1;
		size_t alen = fam == AF_INET ? 4 : 16;
		nl_attr(buf, &len, IFA_ADDRESS, addr, alen);
		if (fam == AF_INET) {
			nl_attr(buf, &len, IFA_LOCAL, addr, alen);
			nl_attr(buf, &len, IFA_LABEL, "lo", 3);
		}
		h->nlmsg_type = RTM_NEWADDR;
		h->nlmsg_len = (uint32_t)len;
		send(n->peer, buf, len, MSG_DONTWAIT);
	}
}

static void netlink_reply(struct fakenl *n, const struct nlmsghdr *req) {
	int lookup = n->proto == NETLINK_GENERIC ||
		(n->proto == NETLINK_ROUTE && req->nlmsg_type >= RTM_BASE && (req->nlmsg_type - RTM_BASE) % 4 == 2);
	if (!(req->nlmsg_flags & (NLM_F_DUMP | NLM_F_ACK)) && lookup) {
		struct { struct nlmsghdr h; struct nlmsgerr e; } err;
		memset(&err, 0, sizeof err);
		err.h.nlmsg_len = sizeof err;
		err.h.nlmsg_type = NLMSG_ERROR;
		err.h.nlmsg_seq = req->nlmsg_seq;
		err.e.error = n->proto == NETLINK_GENERIC ? -ENOENT : -ENODEV;
		err.e.msg = *req;
		send(n->peer, &err, sizeof err, MSG_DONTWAIT);
	} else if (req->nlmsg_flags & NLM_F_DUMP) {
		if (n->proto == NETLINK_ROUTE && (req->nlmsg_type == RTM_GETLINK || req->nlmsg_type == RTM_GETADDR))
			netlink_loopback(n, req);
		struct { struct nlmsghdr h; int32_t v; } done = {
			{ sizeof done, NLMSG_DONE, NLM_F_MULTI, req->nlmsg_seq, 0 }, 0 };
		send(n->peer, &done, sizeof done, MSG_DONTWAIT);
	} else if (req->nlmsg_flags & NLM_F_ACK) {
		struct { struct nlmsghdr h; struct nlmsgerr e; } ack;
		memset(&ack, 0, sizeof ack);
		ack.h.nlmsg_len = sizeof ack;
		ack.h.nlmsg_type = NLMSG_ERROR;
		ack.h.nlmsg_seq = req->nlmsg_seq;
		ack.e.msg = *req;
		send(n->peer, &ack, sizeof ack, MSG_DONTWAIT);
	} else {
		static uint8_t seen[32][256 / 8];
		int pr = n->proto & 31, ty = req->nlmsg_type & 255;
		if (!(seen[pr][ty / 8] & (1 << (ty % 8)))) {
			seen[pr][ty / 8] |= (uint8_t)(1 << (ty % 8));
			LOG("netlink protocol %d: request type %u flags %#x not answered", n->proto, req->nlmsg_type, req->nlmsg_flags);
		}
	}
}

static void handle_netlink_call(void) {
	uint64_t id = req->id;
	pid_t tid = (pid_t)req->pid;
	__u64 *a = req->data.args;
	if (req->data.nr == __NR_socket && a[0] == 15 /* AF_KEY */) {
		/* PF_KEY (closed to apps): Android 15 creates and closes one for the kernel's RCU
		 * grace period (synchronizeKernelRCU); a datagram socket nobody reads stands in. */
		int sv[2];
		if (socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0, sv) < 0) { respond(id, 0, -errno); return; }
		close(sv[1]);
		struct seccomp_notif_addfd af = { .id = id, .srcfd = (uint32_t)sv[0],
			.newfd_flags = (a[1] & SOCK_CLOEXEC) ? O_CLOEXEC : 0 };
		int nfd = ioctl(listener, SECCOMP_IOCTL_NOTIF_ADDFD, &af);
		close(sv[0]);
		respond(id, nfd < 0 ? 0 : nfd, nfd < 0 ? -errno : 0);
		return;
	}
	if (req->data.nr == __NR_socket) {
		handle_netlink_socket(id, tid, (int)a[1], (int)a[2]);
		return;
	}
	struct fakenl *n = fakenl_find(tid, (int)a[0]);
	if (!n) { respond_continue(id); return; }
	switch (req->data.nr) {
	case __NR_setsockopt:
		/* Receive and send timeouts apply to the Unix socket; other options do nothing. */
		if ((int)a[1] == SOL_SOCKET && ((int)a[2] == SO_RCVTIMEO || (int)a[2] == SO_SNDTIMEO ||
		    (int)a[2] == 66 /* SO_RCVTIMEO_NEW */ || (int)a[2] == 67 /* SO_SNDTIMEO_NEW */)) { respond_continue(id); return; }
		respond(id, 0, 0);
		return;
	case __NR_bind:
	case __NR_connect:
		respond(id, 0, 0);
		return;
	case __NR_getsockname: {
		struct sockaddr_nl sa = { .nl_family = AF_NETLINK, .nl_pid = (uint32_t)tid };
		uint32_t len;
		if (mem_read(tid, a[2], &len, 4) < 0) { respond(id, 0, -EFAULT); return; }
		uint32_t w = len < sizeof sa ? len : sizeof sa;
		uint32_t full = sizeof sa;
		if (mem_write(tid, a[1], &sa, w) < 0 || mem_write(tid, a[2], &full, 4) < 0) { respond(id, 0, -EFAULT); return; }
		respond(id, 0, 0);
		return;
	}
	case __NR_write:
	case __NR_writev:
	case __NR_sendto:
	case __NR_sendmsg: {
		uint64_t buf = a[1], len = a[2];
		if (req->data.nr == __NR_writev) {
			struct iovec iov;
			if (a[2] < 1 || mem_read(tid, a[1], &iov, sizeof iov) < 0) { respond(id, 0, -EFAULT); return; }
			buf = (uint64_t)(uintptr_t)iov.iov_base;
			len = iov.iov_len;
		}
		if (req->data.nr == __NR_sendmsg) {
			struct msghdr m;
			struct iovec iov;
			if (mem_read(tid, a[1], &m, sizeof m) < 0 || m.msg_iovlen < 1 ||
			    mem_read(tid, (uint64_t)(uintptr_t)m.msg_iov, &iov, sizeof iov) < 0) { respond(id, 0, -EFAULT); return; }
			buf = (uint64_t)(uintptr_t)iov.iov_base;
			len = iov.iov_len;
		}
		/* Every request in the buffer (one send may carry several, eg. IPv4 and IPv6 dumps). */
		static uint8_t msgs[65536];
		size_t got = len < sizeof msgs ? (size_t)len : sizeof msgs;
		if (got >= sizeof(struct nlmsghdr) && mem_read(tid, buf, msgs, got) == 0) {
			for (size_t off = 0; off + sizeof(struct nlmsghdr) <= got;) {
				struct nlmsghdr h;
				memcpy(&h, msgs + off, sizeof h);
				if (h.nlmsg_len < sizeof h || off + h.nlmsg_len > got) break;
				netlink_reply(n, &h);
				off += NLMSG_ALIGN(h.nlmsg_len);
			}
		}
		respond(id, (int64_t)len, 0);
		return;
	}
	}
	respond_continue(id);
}

/* Control socket messages (see the control socket section). */
enum { CTL_FB_INFO = 1, CTL_FRAME = 2, CTL_INPUT = 10, CTL_USB_ADD = 20, CTL_USB_REMOVE = 21 };
struct ctl_msg { uint32_t kind, a, b, c, d; };
static void ctl_broadcast(const struct ctl_msg *m, int with_fb);

/* ---- framebuffer (/dev/graphics/fb0) ---- */

static struct { int set; dev_t dev; ino_t ino; } fb_ph;
static int fb_memfd = -1;
static dev_t fb_dev;
static ino_t fb_ino;
static uint8_t *fb_map;
static size_t fb_size;
static int fb_w = 720, fb_h = 1280, fb_dpi = 320;
/* -1: one screen of framebuffer memory, so gralloc allocates ordinary buffers and copies each
 * frame (Android 8 and later allocate in a separate process; framebuffer-backed buffers would
 * carry that process's addresses). */
static int fb_single;
static struct fb_var_screeninfo fb_var;
static struct fb_fix_screeninfo fb_fix;
static uint32_t fb_front;
static uint64_t fb_frames;
static const char *shot_path;
static volatile sig_atomic_t shot_requested;

static int fb_setup(void) {
	if (fb_memfd >= 0) return 0;
	fb_size = (size_t)fb_w * 4 * fb_h * 2;
	fb_memfd = (int)syscall(__NR_memfd_create, "gdfb", MFD_CLOEXEC);
	if (fb_memfd < 0 || ftruncate(fb_memfd, (off_t)fb_size) < 0) return -1;
	fb_map = mmap(NULL, fb_size, PROT_READ | PROT_WRITE, MAP_SHARED, fb_memfd, 0);
	if (fb_map == MAP_FAILED) { fb_map = NULL; return -1; }
	struct stat st;
	fstat(fb_memfd, &st);
	fb_dev = st.st_dev;
	fb_ino = st.st_ino;
	memset(&fb_var, 0, sizeof fb_var);
	fb_var.xres = fb_var.xres_virtual = (uint32_t)fb_w;
	fb_var.yres = (uint32_t)fb_h;
	fb_var.yres_virtual = (uint32_t)fb_h * (fb_single ? 1 : 2);
	fb_var.bits_per_pixel = 32;
	/* R, G, B, X bytes in memory: gralloc reports HAL_PIXEL_FORMAT_RGBX_8888. */
	fb_var.red.offset = 0;   fb_var.red.length = 8;
	fb_var.green.offset = 8; fb_var.green.length = 8;
	fb_var.blue.offset = 16; fb_var.blue.length = 8;
	fb_var.width = (uint32_t)(fb_w * 25.4 / fb_dpi + 0.5);
	fb_var.height = (uint32_t)(fb_h * 25.4 / fb_dpi + 0.5);
	fb_var.activate = FB_ACTIVATE_NOW;
	memset(&fb_fix, 0, sizeof fb_fix);
	strcpy(fb_fix.id, "gdfb");
	fb_fix.smem_len = (uint32_t)fb_w * 4 * fb_var.yres_virtual;
	fb_fix.type = FB_TYPE_PACKED_PIXELS;
	fb_fix.visual = FB_VISUAL_TRUECOLOR;
	fb_fix.ypanstep = 1;
	fb_fix.line_length = (uint32_t)fb_w * 4;
	LOG("framebuffer %dx%d, %d dpi", fb_w, fb_h, fb_dpi);
	ctl_broadcast(NULL, 1);
	return 0;
}

static void fb_show(uint32_t yoffset) {
	if (yoffset + fb_var.yres > fb_var.yres_virtual) return;
	fb_front = yoffset;
	fb_var.yoffset = yoffset;
	fb_frames++;
	struct ctl_msg m = { CTL_FRAME, yoffset, (uint32_t)fb_frames, 0, 0 };
	ctl_broadcast(&m, 0);
	if (fb_frames == 1 || fb_frames % 300 == 0) DBG("framebuffer: frame %llu", (unsigned long long)fb_frames);
}

static void fb_write_shot(void) {
	shot_requested = 0;
	if (!shot_path || !fb_map) return;
	FILE *f = fopen(shot_path, "we");
	if (!f) { LOG("%s: %s", shot_path, strerror(errno)); return; }
	fprintf(f, "P6\n%d %d\n255\n", fb_w, fb_h);
	const uint8_t *src = fb_map + (size_t)fb_front * fb_fix.line_length;
	uint8_t *row = malloc((size_t)fb_w * 3);
	for (int y = 0; y < fb_h; y++) {
		const uint8_t *s = src + (size_t)y * fb_fix.line_length;
		for (int x = 0; x < fb_w; x++) {
			row[x * 3] = s[x * 4];
			row[x * 3 + 1] = s[x * 4 + 1];
			row[x * 3 + 2] = s[x * 4 + 2];
		}
		fwrite(row, 3, (size_t)fb_w, f);
	}
	free(row);
	fclose(f);
	LOG("screenshot (frame %llu) written to %s", (unsigned long long)fb_frames, shot_path);
}

static void handle_fb_ioctl(uint64_t id, pid_t tid, uint32_t cmd, uint64_t arg) {
	switch (cmd) {
	case FBIOGET_VSCREENINFO:
		respond(id, 0, mem_write(tid, arg, &fb_var, sizeof fb_var) < 0 ? -EFAULT : 0);
		return;
	case FBIOGET_FSCREENINFO:
		respond(id, 0, mem_write(tid, arg, &fb_fix, sizeof fb_fix) < 0 ? -EFAULT : 0);
		return;
	case FBIOPUT_VSCREENINFO:
	case FBIOPAN_DISPLAY: {
		struct fb_var_screeninfo v;
		if (mem_read(tid, arg, &v, sizeof v) < 0) { respond(id, 0, -EFAULT); return; }
		/* Geometry and format are fixed; only the panning offset is taken. */
		fb_show(v.yoffset);
		if (cmd == FBIOPUT_VSCREENINFO) mem_write(tid, arg, &fb_var, sizeof fb_var);
		respond(id, 0, 0);
		return;
	}
	case FBIOBLANK:
		respond(id, 0, 0);
		return;
	default:
		if (cmd == FBIO_WAITFORVSYNC) { respond(id, 0, 0); return; }
		DBG("unsupported framebuffer ioctl %#x", cmd);
		respond(id, 0, -EINVAL);
	}
}

#define TAG_BINDER_HUP 2UL

/* Replace the (mapped) memfd descriptor with a pollable socket end. */
static void proc_make_pollable(struct proc *p, uint64_t id, int fd) {
	if (p->pollable || (!p->usize && proc_find_mapping(p) < 0)) return;
	int sv[2];
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, sv) < 0) return;
	if (install_fd(id, sv[1], fd, 1) < 0) {
		DBG("proc %d: pollable binder fd: %s", p->tgid, strerror(errno));
		close(sv[0]);
		close(sv[1]);
		return;
	}
	struct stat st;
	fstat(sv[1], &st);
	close(sv[1]);
	p->poll_sv = sv[0];
	p->pollable = 1;
	p->guest_fd = fd;
	p->poll_dev = st.st_dev;
	p->poll_ino = st.st_ino;
	p->poll_set = 0;
	struct epoll_event ev = { .events = EPOLLRDHUP, .data.u64 = (uint64_t)(uintptr_t)p | TAG_BINDER_HUP };
	epoll_ctl(epfd, EPOLL_CTL_ADD, p->poll_sv, &ev);
}

/* A copy of the guest's end of the binder socket pair, or -1. */
static int proc_guest_end(struct proc *p) {
	if (p->pidfd < 0) return -1;
	struct stat st;
	int fd = (int)syscall(__NR_pidfd_getfd, p->pidfd, p->guest_fd, 0);
	if (fd >= 0 && fstat(fd, &st) == 0 && st.st_ino == p->poll_ino && st.st_dev == p->poll_dev) return fd;
	if (fd >= 0) close(fd);
	/* Moved to another number (dup2): find it. */
	char dir[64], link[64], target[64], want[64];
	snprintf(dir, sizeof dir, "/proc/%d/fd", p->tgid);
	snprintf(want, sizeof want, "socket:[%lu]", (unsigned long)p->poll_ino);
	DIR *d = opendir(dir);
	if (!d) return -1;
	struct dirent *e;
	fd = -1;
	while ((e = readdir(d))) {
		snprintf(link, sizeof link, "%s/%s", dir, e->d_name);
		ssize_t n = readlink(link, target, sizeof target - 1);
		if (n <= 0) continue;
		target[n] = 0;
		if (strcmp(target, want)) continue;
		p->guest_fd = atoi(e->d_name);
		fd = (int)syscall(__NR_pidfd_getfd, p->pidfd, p->guest_fd, 0);
		break;
	}
	closedir(d);
	return fd;
}

static void poll_update(struct proc *p) {
	if (p->dead || !p->pollable) return;
	int want = p->todo.head != NULL;
	for (struct thread *t = p->threads; t && !want; t = t->next)
		if (!t->waiting && t->todo.head) want = 1;
	char c = 0;
	if (want && !p->poll_set) {
		if (send(p->poll_sv, &c, 1, MSG_DONTWAIT) == 1) p->poll_set = 1;
	} else if (!want && p->poll_set) {
		int g = proc_guest_end(p);
		if (g < 0) return;
		while (recv(g, &c, 1, MSG_DONTWAIT) == 1) {}
		close(g);
		p->poll_set = 0;
	}
}

/* The guest closed its binder descriptor (IPCThreadState::stopProcess, exec, exit). As the
 * driver's flush does, threads blocked in a read return (with BR_NOOP only); then the binder
 * instance is released. */
static void proc_hangup(struct proc *p) {
	if (p->dead) return;
	DBG("proc %d closed its binder descriptor", p->tgid);
	for (struct thread *t = p->threads; t; t = t->next) {
		if (!t->waiting) continue;
		t->waiting = 0;
		if (!notif_valid(t->notif_id)) continue;
		struct binder_write_read *bwr = &t->bwr;
		if (bwr->read_consumed == 0 && bwr->read_size >= 4) {
			uint32_t c = BR_NOOP;
			mem_write(p->tgid, bwr->read_buffer, &c, 4);
			bwr->read_consumed = 4;
		}
		mem_write(p->tgid, t->bwr_addr, bwr, sizeof *bwr);
		respond(t->notif_id, 0, 0);
	}
	proc_release(p);
}

/* ---- control socket (host app) ----
 * SOCK_SEQPACKET messages. gdsup sends CTL_FB_INFO (with the framebuffer memfd) when the
 * framebuffer exists and to each new client, and CTL_FRAME on each posted frame; clients send
 * CTL_INPUT with evdev events for an input device. */

struct ctl_event { uint16_t type, code; int32_t value; };
struct ctl_input { uint32_t kind, device, count; struct ctl_event ev[64]; };

#define MAXCLIENTS 4
static int ctl_listen = -1;
static int ctl_clients[MAXCLIENTS] = { -1, -1, -1, -1 };

static void ctl_send(int c, const void *msg, size_t len, int passfd) {
	struct iovec iov = { (void *)msg, len };
	char cbuf[CMSG_SPACE(sizeof(int))];
	struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1 };
	if (passfd >= 0) {
		m.msg_control = cbuf;
		m.msg_controllen = sizeof cbuf;
		struct cmsghdr *cm = CMSG_FIRSTHDR(&m);
		cm->cmsg_level = SOL_SOCKET;
		cm->cmsg_type = SCM_RIGHTS;
		cm->cmsg_len = CMSG_LEN(sizeof(int));
		memcpy(CMSG_DATA(cm), &passfd, sizeof passfd);
	}
	sendmsg(c, &m, MSG_DONTWAIT | MSG_NOSIGNAL);
}

static void ctl_send_fb_info(int c) {
	if (fb_memfd < 0) return;
	struct ctl_msg m = { CTL_FB_INFO, (uint32_t)fb_w, (uint32_t)fb_h, fb_fix.line_length, (uint32_t)fb_size };
	ctl_send(c, &m, sizeof m, fb_memfd);
	struct ctl_msg f = { CTL_FRAME, fb_front, (uint32_t)fb_frames, 0, 0 };
	ctl_send(c, &f, sizeof f, -1);
}

static void ctl_broadcast(const struct ctl_msg *m, int with_fb) {
	for (int i = 0; i < MAXCLIENTS; i++) {
		if (ctl_clients[i] < 0) continue;
		if (with_fb) ctl_send_fb_info(ctl_clients[i]);
		else ctl_send(ctl_clients[i], m, sizeof *m, -1);
	}
}

/* ---- input devices (/dev/input/eventN) ----
 * Placeholders (-i, in order: touchscreen, keyboard). The first evdev ioctl replaces the
 * descriptor with a SOCK_SEQPACKET end; gdsup answers the EVIOC* ioctls and writes the events
 * the host app sends as one message per batch, which EventHub reads with read(). */

#define NINPUT 2
static struct inputdev {
	int set;
	dev_t ph_dev;
	ino_t ph_ino;
	int peer;
	dev_t dev;
	ino_t ino;
} inputs[NINPUT];
static int ninputs;
static const char *input_names[NINPUT] = { "GuestDroid Touchscreen", "GuestDroid Keyboard" };

static void set_bit(uint8_t *bits, unsigned bit) { bits[bit / 8] |= (uint8_t)(1u << (bit % 8)); }
static int lid_closed; /* SW_LID of the keyboard device, as the host last sent it */

static void handle_evdev_ioctl(uint64_t id, pid_t tid, int dev, uint32_t cmd, uint64_t arg) {
	unsigned nr = _IOC_NR(cmd), size = _IOC_SIZE(cmd);
	uint8_t buf[256];
	memset(buf, 0, sizeof buf);
	if (size > sizeof buf) size = sizeof buf;
	int touch = dev == 0;
	if (cmd == EVIOCGVERSION) {
		int v = EV_VERSION;
		respond(id, 0, mem_write(tid, arg, &v, sizeof v) < 0 ? -EFAULT : 0);
		return;
	}
	if (cmd == EVIOCGID) {
		struct input_id iid = { BUS_VIRTUAL, 0x18d1, (uint16_t)(0x4700 + dev), 1 };
		respond(id, 0, mem_write(tid, arg, &iid, sizeof iid) < 0 ? -EFAULT : 0);
		return;
	}
	if (cmd == EVIOCSCLOCKID || cmd == EVIOCGRAB || nr == 0x03 /* EVIOCSREP */) {
		respond(id, 0, 0);
		return;
	}
	if (_IOC_DIR(cmd) == _IOC_READ && nr == 0x06) { /* EVIOCGNAME */
		size_t n = strlen(input_names[dev]) + 1;
		if (n > size) n = size;
		respond(id, (int64_t)n, mem_write(tid, arg, input_names[dev], n) < 0 ? -EFAULT : 0);
		return;
	}
	if (_IOC_DIR(cmd) == _IOC_READ && (nr == 0x07 || nr == 0x08)) { /* EVIOCGPHYS, EVIOCGUNIQ */
		respond(id, 0, -ENOENT);
		return;
	}
	int fill = -1;
	if (_IOC_DIR(cmd) == _IOC_READ && nr == 0x09) { /* EVIOCGPROP */
		if (touch) set_bit(buf, INPUT_PROP_DIRECT);
		fill = 1;
	} else if (_IOC_DIR(cmd) == _IOC_READ && nr >= 0x18 && nr <= 0x1b) { /* key, LED, sound, switch state */
		if (nr == 0x1b && !touch && lid_closed) set_bit(buf, SW_LID); /* EVIOCGSW */
		fill = 1;
	} else if (_IOC_DIR(cmd) == _IOC_READ && nr >= 0x20 && nr < 0x40) { /* EVIOCGBIT */
		unsigned ev = nr - 0x20;
		if (ev == 0) {
			set_bit(buf, EV_SYN);
			set_bit(buf, EV_KEY);
			if (touch) set_bit(buf, EV_ABS);
			else set_bit(buf, EV_SW);
		} else if (ev == EV_SW && !touch) {
			set_bit(buf, SW_LID); /* the host's fold: closed when folded (device states, 14 and later) */
		} else if (ev == EV_KEY) {
			if (touch) set_bit(buf, BTN_TOUCH);
			else for (unsigned k = KEY_ESC; k <= KEY_MICMUTE; k++) set_bit(buf, k);
		} else if (ev == EV_ABS && touch) {
			set_bit(buf, ABS_MT_SLOT);
			set_bit(buf, ABS_MT_POSITION_X);
			set_bit(buf, ABS_MT_POSITION_Y);
			set_bit(buf, ABS_MT_TRACKING_ID);
		}
		fill = 1;
	} else if (_IOC_DIR(cmd) == _IOC_READ && nr >= 0x40 && nr < 0x80) { /* EVIOCGABS */
		unsigned abs = nr - 0x40;
		struct input_absinfo ai = { 0 };
		if (abs == ABS_MT_POSITION_X) ai.maximum = fb_w - 1;
		else if (abs == ABS_MT_POSITION_Y) ai.maximum = fb_h - 1;
		else if (abs == ABS_MT_SLOT) ai.maximum = 9;
		else if (abs == ABS_MT_TRACKING_ID) ai.maximum = 65535;
		else { respond(id, 0, -EINVAL); return; }
		respond(id, 0, mem_write(tid, arg, &ai, sizeof ai) < 0 ? -EFAULT : 0);
		return;
	}
	if (fill > 0) {
		respond(id, size, mem_write(tid, arg, buf, size) < 0 ? -EFAULT : 0);
		return;
	}
	DBG("input %d: unsupported ioctl %#x", dev, cmd);
	respond(id, 0, -EINVAL);
}

static void input_inject(const struct ctl_input *in, size_t len) {
	if (len < offsetof(struct ctl_input, ev) || in->device >= (uint32_t)ninputs) return;
	unsigned n = in->count;
	if (n > 64 || offsetof(struct ctl_input, ev) + n * sizeof(struct ctl_event) > len) return;
	for (unsigned i = 0; i < n; i++)
		if (in->ev[i].type == EV_SW && in->ev[i].code == SW_LID) lid_closed = in->ev[i].value != 0;
	struct inputdev *d = &inputs[in->device];
	if (d->peer < 0) return;
	struct input_event ev[64];
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	for (unsigned i = 0; i < n; i++) {
		ev[i].time.tv_sec = ts.tv_sec;
		ev[i].time.tv_usec = ts.tv_nsec / 1000;
		ev[i].type = in->ev[i].type;
		ev[i].code = in->ev[i].code;
		ev[i].value = in->ev[i].value;
	}
	send(d->peer, ev, n * sizeof ev[0], MSG_DONTWAIT | MSG_NOSIGNAL);
}

/* ---- host USB devices ----
 * The host app opens a device (UsbManager) and sends its usbfs descriptor with the host path of
 * a placeholder it wrote in the guest's /dev/bus/usb: a file with the device's descriptors, which
 * the guest's USB host service reads. The first usbfs ioctl on a placeholder descriptor puts
 * the device's descriptor in its place; the kernel then runs the ioctl on the device. */

struct ctl_usb { uint32_t kind; char path[252]; };
struct usbdev { int fd; dev_t dev; ino_t ino; char path[252]; };
#define MAXUSB 16
static struct usbdev usbdevs[MAXUSB] = { [0 ... MAXUSB - 1] = { .fd = -1 } };

static void usb_add(const struct ctl_usb *m, int fd) {
	struct stat st;
	if (fd < 0) return;
	if (stat(m->path, &st) < 0) {
		LOG("USB device %s: %s", m->path, strerror(errno));
		close(fd);
		return;
	}
	for (int i = 0; i < MAXUSB; i++) {
		if (usbdevs[i].fd >= 0) continue;
		usbdevs[i].fd = fd;
		usbdevs[i].dev = st.st_dev;
		usbdevs[i].ino = st.st_ino;
		memcpy(usbdevs[i].path, m->path, sizeof usbdevs[i].path);
		LOG("USB device %s", m->path);
		return;
	}
	close(fd);
}

static void usb_remove(const struct ctl_usb *m) {
	for (int i = 0; i < MAXUSB; i++) {
		if (usbdevs[i].fd < 0 || strncmp(usbdevs[i].path, m->path, sizeof usbdevs[i].path)) continue;
		close(usbdevs[i].fd);
		usbdevs[i].fd = -1;
		LOG("USB device %s removed", m->path);
	}
}

static void ctl_read(int slot) {
	union { struct ctl_input in; struct ctl_usb usb; } u;
	char cbuf[CMSG_SPACE(sizeof(int))];
	struct iovec iov = { &u, sizeof u };
	struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = cbuf, .msg_controllen = sizeof cbuf };
	ssize_t n = recvmsg(ctl_clients[slot], &mh, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
	if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
		epoll_ctl(epfd, EPOLL_CTL_DEL, ctl_clients[slot], NULL);
		close(ctl_clients[slot]);
		ctl_clients[slot] = -1;
		return;
	}
	int fd = -1;
	for (struct cmsghdr *c = n > 0 ? CMSG_FIRSTHDR(&mh) : NULL; c; c = CMSG_NXTHDR(&mh, c))
		if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) memcpy(&fd, CMSG_DATA(c), sizeof fd);
	if (n >= 4 && u.in.kind == CTL_INPUT) input_inject(&u.in, (size_t)n);
	else if (n >= (ssize_t)sizeof u.usb && u.usb.kind == CTL_USB_ADD) {
		u.usb.path[sizeof u.usb.path - 1] = 0;
		usb_add(&u.usb, fd);
		fd = -1;
	} else if (n >= (ssize_t)sizeof u.usb && u.usb.kind == CTL_USB_REMOVE) {
		u.usb.path[sizeof u.usb.path - 1] = 0;
		usb_remove(&u.usb);
	}
	if (fd >= 0) close(fd);
}

static void handle_cred(void);

/* ---- /dev/ion (Android 9 to 11: Codec2's buffers) ----
 * Kernels without ION: the guest's /dev/ion is a plain file, and its ioctls are answered here
 * with the current (4.12 and later) interface: one system heap, buffers that are memfds. */
struct gd_ion_allocation_data { uint64_t len; uint32_t heap_id_mask, flags, fd, unused; };
struct gd_ion_heap_query { uint32_t cnt, reserved0; uint64_t heaps; uint32_t reserved1, reserved2; };
struct gd_ion_heap_data { char name[32]; uint32_t type, heap_id, reserved0, reserved1, reserved2; };

static void handle_ion_ioctl(uint64_t id, pid_t tid, int fd, uint32_t cmd, uint64_t arg) {
	char path[64], target[512];
	snprintf(path, sizeof path, "/proc/%d/fd/%d", tid, fd);
	ssize_t n = readlink(path, target, sizeof target - 1);
	if (n < 8 || (target[n] = 0, strcmp(target + n - 8, "/dev/ion"))) {
		respond_continue(id);
		return;
	}
	if (_IOC_NR(cmd) == 8 && _IOC_SIZE(cmd) == sizeof(struct gd_ion_heap_query)) { /* ION_IOC_HEAP_QUERY */
		struct gd_ion_heap_query q;
		if (mem_read(tid, arg, &q, sizeof q) < 0) { respond(id, 0, -EFAULT); return; }
		if (q.heaps && q.cnt >= 1) {
			struct gd_ion_heap_data h = { .name = "ion_system_heap", .type = 0, .heap_id = 0 };
			if (mem_write(tid, q.heaps, &h, sizeof h) < 0) { respond(id, 0, -EFAULT); return; }
		}
		q.cnt = 1;
		respond(id, 0, mem_write(tid, arg, &q, sizeof q) < 0 ? -EFAULT : 0);
		return;
	}
	if (_IOC_NR(cmd) == 0 && _IOC_SIZE(cmd) == sizeof(struct gd_ion_allocation_data)) { /* ION_IOC_ALLOC */
		struct gd_ion_allocation_data a;
		if (mem_read(tid, arg, &a, sizeof a) < 0) { respond(id, 0, -EFAULT); return; }
		int m = (int)syscall(__NR_memfd_create, "ion", MFD_CLOEXEC);
		if (m < 0 || ftruncate(m, (off_t)a.len) < 0) {
			if (m >= 0) close(m);
			respond(id, 0, -ENOMEM);
			return;
		}
		int gfd = install_fd(id, m, 0, 0);
		close(m);
		if (gfd < 0) { respond(id, 0, -EMFILE); return; }
		a.fd = (uint32_t)gfd;
		respond(id, 0, mem_write(tid, arg, &a, sizeof a) < 0 ? -EFAULT : 0);
		return;
	}
	respond(id, 0, -ENOTTY); /* ION_IOC_FREE and the rest of the legacy interface: libion uses the current one */
}

static void handle_ioctl(void) {
	uint64_t id = req->id;
	pid_t tid = (pid_t)req->pid;
	int fd = (int)req->data.args[0];
	uint32_t cmd = (uint32_t)req->data.args[1];
	uint64_t arg = req->data.args[2];
	if (_IOC_TYPE(cmd) == 'g' && _IOC_DIR(cmd) == _IOC_NONE) {
		/* proot's carrier for a credential call that Android's app seccomp policy traps:
		 * ioctl(arg0, _IO('g', syscall number), arg1, arg2, arg3). */
		__u64 *a = req->data.args;
		req->data.nr = (int)_IOC_NR(cmd);
		a[1] = a[2];
		a[2] = a[3];
		a[3] = a[4];
		handle_cred();
		return;
	}
	char path[64];
	struct stat st;
	snprintf(path, sizeof path, "/proc/%d/fd/%d", tid, fd);
	if (stat(path, &st) < 0) {
		respond_continue(id);
		return;
	}
	if (_IOC_TYPE(cmd) == 'E') {
		for (int i = 0; i < ninputs; i++) {
			struct inputdev *d = &inputs[i];
			if (d->set && st.st_dev == d->ph_dev && st.st_ino == d->ph_ino) {
				int sv[2];
				if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) < 0 || install_fd(id, sv[1], fd, 1) < 0) {
					respond(id, 0, -EIO);
					return;
				}
				struct stat ss;
				fstat(sv[1], &ss);
				close(sv[1]);
				if (d->peer >= 0) close(d->peer);
				d->peer = sv[0];
				fcntl(d->peer, F_SETFL, O_NONBLOCK);
				d->dev = ss.st_dev;
				d->ino = ss.st_ino;
				DBG("input %d opened by %d", i, tid);
				handle_evdev_ioctl(id, tid, i, cmd, arg);
				return;
			}
			if (d->peer >= 0 && st.st_dev == d->dev && st.st_ino == d->ino) {
				handle_evdev_ioctl(id, tid, i, cmd, arg);
				return;
			}
		}
		respond_continue(id);
		return;
	}
	if (_IOC_TYPE(cmd) == 'I') {
		handle_ion_ioctl(id, tid, fd, cmd, arg);
		return;
	}
	if (_IOC_TYPE(cmd) == 'U') {
		for (int i = 0; i < MAXUSB; i++) {
			if (usbdevs[i].fd < 0 || st.st_dev != usbdevs[i].dev || st.st_ino != usbdevs[i].ino) continue;
			if (install_fd(id, usbdevs[i].fd, fd, 1) < 0) {
				LOG("USB device for %d: %s", tid, strerror(errno));
				respond(id, 0, -EIO);
				return;
			}
			DBG("USB device %s opened by %d", usbdevs[i].path, tid);
			break;
		}
		respond_continue(id);
		return;
	}
	if (_IOC_TYPE(cmd) == 'F') {
		if (fb_ph.set && st.st_dev == fb_ph.dev && st.st_ino == fb_ph.ino) {
			if (fb_setup() < 0 || install_fd(id, fb_memfd, fd, 1) < 0) {
				LOG("framebuffer setup for %d: %s", tid, strerror(errno));
				respond(id, 0, -EIO);
				return;
			}
		} else if (!(fb_memfd >= 0 && st.st_dev == fb_dev && st.st_ino == fb_ino)) {
			respond_continue(id);
			return;
		}
		handle_fb_ioctl(id, tid, cmd, arg);
		return;
	}
	struct proc *p = NULL;
	for (int i = 0; i < nph; i++) {
		if (placeholders[i].dev == st.st_dev && placeholders[i].ino == st.st_ino) {
			pid_t tgid = tgid_of(tid);
			if (tgid < 0) { respond(id, 0, -ESRCH); return; }
			p = proc_new(tgid, i);
			if (!p) { respond(id, 0, -ENOMEM); return; }
			if (install_fd(id, p->memfd, fd, 1) < 0) {
				LOG("ADDFD replace fd %d in %d: %s", fd, tid, strerror(errno));
				proc_release(p);
				respond(id, 0, -EIO);
				return;
			}
			break;
		}
	}
	if (!p) p = proc_by_file(st.st_dev, st.st_ino);
	if (!p) {
		if (_IOC_TYPE(cmd) == 'b') LOG("binder ioctl %#x on unknown fd %d of %d", cmd, fd, tid);
		respond_continue(id);
		return;
	}
	proc_make_pollable(p, id, fd);
	if (p->pollable && st.st_ino == p->poll_ino && st.st_dev == p->poll_dev) p->guest_fd = fd;
	struct thread *th = thread_get(p, tid);
	if (th->waiting) th->waiting = 0; /* previous wait was interrupted */

	switch (cmd) {
	case BINDER_VERSION: {
		struct binder_version v = { BINDER_CURRENT_PROTOCOL_VERSION };
		if (mem_write(tid, arg, &v, sizeof v) < 0) { respond(id, 0, -EFAULT); return; }
		respond(id, 0, 0);
		return;
	}
	case BINDER_SET_MAX_THREADS: {
		uint32_t m;
		if (mem_read(tid, arg, &m, 4) < 0) { respond(id, 0, -EFAULT); return; }
		p->max_threads = (int)m;
		respond(id, 0, 0);
		return;
	}
	case BINDER_SET_CONTEXT_MGR:
	case BINDER_SET_CONTEXT_MGR_EXT: {
		if (ctx_mgrs[p->ctx]) { respond(id, 0, -EBUSY); return; }
		struct flat_binder_object fbo = { 0 };
		if (cmd == BINDER_SET_CONTEXT_MGR_EXT && mem_read(tid, arg, &fbo, sizeof fbo) < 0) { respond(id, 0, -EFAULT); return; }
		struct node *n = node_new(p, fbo.binder, fbo.cookie);
		n->local_weak++;
		n->local_strong++;
		n->has_strong = 1;
		n->has_weak = 1;
		n->txn_secctx = (fbo.flags & FLAT_BINDER_FLAG_TXN_SECURITY_CTX) != 0;
		ctx_mgrs[p->ctx] = n;
		LOG("proc %d is the context manager of binder domain %d", p->tgid, p->ctx);
		respond(id, 0, 0);
		return;
	}
	case BINDER_GET_NODE_DEBUG_INFO: {
		struct binder_node_debug_info info;
		if (mem_read(tid, arg, &info, sizeof info) < 0) { respond(id, 0, -EFAULT); return; }
		memset(&info, 0, sizeof info); /* no more nodes */
		respond(id, 0, mem_write(tid, arg, &info, sizeof info) < 0 ? -EFAULT : 0);
		return;
	}
	case BINDER_GET_NODE_INFO_FOR_REF: {
		struct binder_node_info_for_ref info;
		if (mem_read(tid, arg, &info, sizeof info) < 0) { respond(id, 0, -EFAULT); return; }
		struct ref *r = ref_get(p, info.handle);
		if (!r) { respond(id, 0, -EINVAL); return; }
		int strong = 0, weak = 0;
		for (struct ref *x = r->node->refs; x; x = x->node_next) {
			if (x->strong) strong++;
			weak++;
		}
		info.strong_count = (uint32_t)strong;
		info.weak_count = (uint32_t)weak;
		respond(id, 0, mem_write(tid, arg, &info, sizeof info) < 0 ? -EFAULT : 0);
		return;
	}
	case BINDER_GET_FROZEN_INFO: {
		struct binder_frozen_status_info info;
		if (mem_read(tid, arg, &info, sizeof info) < 0) { respond(id, 0, -EFAULT); return; }
		info.sync_recv = info.async_recv = 0;
		respond(id, 0, mem_write(tid, arg, &info, sizeof info) < 0 ? -EFAULT : 0);
		return;
	}
	case BINDER_FREEZE:
		respond(id, 0, -EINVAL); /* no freezer: callers fall back to stopping processes */
		return;
	case BINDER_ENABLE_ONEWAY_SPAM_DETECTION:
		respond(id, 0, 0);
		return;
	case BINDER_GET_EXTENDED_ERROR: {
		struct binder_extended_error ee = { 0 };
		respond(id, 0, mem_write(tid, arg, &ee, sizeof ee) < 0 ? -EFAULT : 0);
		return;
	}
	case BINDER_THREAD_EXIT:
		thread_release(th);
		respond(id, 0, 0);
		return;
	case BINDER_SET_IDLE_TIMEOUT:
	case BINDER_SET_IDLE_PRIORITY:
		respond(id, 0, 0);
		return;
	case BINDER_WRITE_READ:
		break;
	default:
		DBG("%d:%d unknown binder ioctl %#x", p->tgid, tid, cmd);
		respond(id, 0, -EINVAL);
		return;
	}

	struct binder_write_read bwr;
	if (mem_read(tid, arg, &bwr, sizeof bwr) < 0) { respond(id, 0, -EFAULT); return; }
	if (bwr.write_size > bwr.write_consumed) {
		size_t wsz = bwr.write_size;
		uint8_t *wb = malloc(wsz);
		if (mem_read(tid, bwr.write_buffer, wb, wsz) < 0) {
			free(wb);
			respond(id, 0, -EFAULT);
			return;
		}
		size_t consumed = bwr.write_consumed;
		int r = do_write(th, wb, wsz, &consumed);
		free(wb);
		bwr.write_consumed = consumed;
		if (r < 0) {
			bwr.read_consumed = 0;
			mem_write(tid, arg, &bwr, sizeof bwr);
			respond(id, 0, r);
			return;
		}
	}
	/* Async buffers freed in this batch may have released queued one-way work. */
	if (p->todo.head) wake_proc(p);
	if (bwr.read_size > bwr.read_consumed) {
		if (complete_read(th, id, arg, &bwr)) return;
		th->waiting = 1;
		th->wait_proc_work = th->stack == NULL && th->todo.head == NULL;
		th->notif_id = id;
		th->bwr_addr = arg;
		th->bwr = bwr;
		/* Writes are done; record them now so a restarted call does not repeat them. */
		mem_write(tid, arg, &bwr, sizeof bwr);
		return;
	}
	mem_write(tid, arg, &bwr, sizeof bwr);
	respond(id, 0, 0);
}

/* ---- guest log sink (replaces logd's /dev/socket/logdw) ---- */

static int logfd = -1;
static struct timespec start_time;

static void handle_log(void) {
	uint8_t buf[5 * 1024];
	for (;;) {
		ssize_t n = recv(logfd, buf, sizeof buf - 1, MSG_DONTWAIT);
		if (n <= 0) return;
		/* android_log_header_t: id (1), tid (2), sec (4), nsec (4); then priority, tag, message. */
		if (n < 12 || buf[0] == 2 /* events */ || buf[0] == 5 /* security (7.1 ids) */) continue;
		buf[n] = 0;
		uint16_t tid;
		memcpy(&tid, buf + 1, 2);
		int prio = buf[11];
		const char *tag = (const char *)buf + 12;
		size_t tl = strnlen(tag, (size_t)n - 12);
		const char *msg = tag + tl + 1;
		if ((uint8_t *)msg > buf + n) msg = "";
		static const char pc[] = "??VDIWEFS";
		size_t ml = strlen(msg);
		while (ml && msg[ml - 1] == '\n') ml--;
		struct timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);
		double t = (double)(now.tv_sec - start_time.tv_sec) + (now.tv_nsec - start_time.tv_nsec) / 1e9;
		fprintf(stderr, "[%8.3f] %c/%s(%u): %.*s\n", t, prio < 9 ? pc[prio] : '?', tag, tid, (int)ml, msg);
	}
}

/* The guest's /dev/kmsg (-k): a FIFO gdsup keeps open and reads, so init's kernel log lines
 * arrive whole and in order, with the guest log. */
static int kmsg_fd = -1;

static int open_kmsg_fifo(const char *path) {
	unlink(path);
	if (mkfifo(path, 0666) < 0) { LOG("%s: %s", path, strerror(errno)); return -1; }
	chmod(path, 0666);
	return open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
}

static void handle_kmsg(void) {
	static char buf[8192];
	static size_t have;
	for (;;) {
		ssize_t n = read(kmsg_fd, buf + have, sizeof buf - 1 - have);
		if (n <= 0) break;
		have += (size_t)n;
		char *start = buf, *nl;
		while ((nl = memchr(start, '\n', have - (size_t)(start - buf)))) {
			*nl = 0;
			struct timespec now;
			clock_gettime(CLOCK_MONOTONIC, &now);
			double t = (double)(now.tv_sec - start_time.tv_sec) + (now.tv_nsec - start_time.tv_nsec) / 1e9;
			const char *line = start;
			if (line[0] == '<' && line[1] && line[2] == '>') line += 3; /* "<N>" level */
			if (*line) fprintf(stderr, "[%8.3f] K %s\n", t, line);
			start = nl + 1;
		}
		have -= (size_t)(start - buf);
		memmove(buf, start, have);
		if (have == sizeof buf - 1) have = 0;
	}
}

static int open_log_socket(const char *path) {
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	if (strlen(path) >= sizeof a.sun_path) {
		LOG("log socket %s: path too long", path);
		return -1;
	}
	strcpy(a.sun_path, path);
	unlink(path);
	int s = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof a) < 0) {
		LOG("log socket %s: %s", path, strerror(errno));
		if (s >= 0) close(s);
		return -1;
	}
	chmod(path, 0666);
	return s;
}

/* /dev/qemu_pipe: ro.kernel.qemu=1 (the software-rendering configuration) starts emulator
 * clients that retry opening this device every 100 ms. A FIFO filled to capacity and held open
 * here lets them open it and then block in their first write, using no CPU. */
static int qemu_pipe_fd = -1;

static void setup_qemu_pipe(const char *path) {
	unlink(path);
	if (mkfifo(path, 0666) < 0) { LOG("%s: %s", path, strerror(errno)); return; }
	qemu_pipe_fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
	if (qemu_pipe_fd < 0) { LOG("%s: %s", path, strerror(errno)); return; }
	static const char zero[4096];
	while (write(qemu_pipe_fd, zero, sizeof zero) > 0) {}
	/* Fill the last bytes too: a pipe accepts writes of up to PIPE_BUF only whole. */
	while (write(qemu_pipe_fd, zero, 1) > 0) {}
}

/* Guest xattr writes: SELinux labels (security.*) report success without running; others
 * (installd's user.default, for one) are written. Path calls are resolved here, since a
 * continued call would bypass proot's path translation. */
static const char *guest_root;

static int under(const char *path, const char *dir) {
	size_t n = strlen(dir);
	return !strncmp(path, dir, n) && (path[n] == '/' || !path[n]);
}

static const char *bpffs_dir; /* -B: stand-in /sys/fs/bpf (gd-run.sh binds it there) */

/* Host path of a guest path: below the guest root, except /proc and /sys (host binds) and /dev
 * entries missing there (binds of the same host path). */
static void host_of_guest(const char *g, char *host, size_t len) {
	struct stat st;
	if (bpffs_dir && under(g, "/sys/fs/bpf")) { snprintf(host, len, "%s%s", bpffs_dir, g + 11); return; }
	if (under(g, "/proc") || under(g, "/sys")) { snprintf(host, len, "%s", g); return; }
	snprintf(host, len, "%s%s", guest_root, g);
	if (under(g, "/dev") && lstat(host, &st) < 0) snprintf(host, len, "%s", g);
}

/* Resolve an absolute guest path to a host path. Symlinks are followed in the guest's namespace
 * (absolute targets are guest paths, as in /data/user/0 -> /data/data), the last component only
 * when follow is set. /proc and /sys are host paths and are not resolved. */
static int resolve_guest(const char *in, int follow, char *out, size_t outlen) {
	if (under(in, "/proc") || under(in, "/sys")) { /* not resolved */
		host_of_guest(in, out, outlen);
		return 0;
	}
	char todo[8192], cur[4096] = "", host[4096 + 256], target[4096], rest[8192];
	size_t cl = 0;
	int links = 0;
	snprintf(todo, sizeof todo, "%s", in);
	const char *p = todo;
	for (;;) {
		while (*p == '/') p++;
		if (!*p) break;
		const char *e = strchr(p, '/');
		size_t n = e ? (size_t)(e - p) : strlen(p);
		int last = !e || !e[strspn(e, "/")];
		if (n == 1 && p[0] == '.') { p += n; continue; }
		if (n == 2 && p[0] == '.' && p[1] == '.') {
			char *s = strrchr(cur, '/');
			if (s) *s = 0;
			cl = strlen(cur);
			p += n;
			continue;
		}
		if (cl + 1 + n >= sizeof cur) return -ENAMETOOLONG;
		cur[cl++] = '/';
		memcpy(cur + cl, p, n);
		cl += n;
		cur[cl] = 0;
		p += n;
		if (last && !follow) break;
		host_of_guest(cur, host, sizeof host);
		ssize_t tl = readlink(host, target, sizeof target - 1);
		if (tl < 0) continue; /* not a symlink, or missing: the call itself reports that */
		if (++links > 40) return -ELOOP;
		target[tl] = 0;
		snprintf(rest, sizeof rest, "%s/%s", target, p);
		if (target[0] == '/') cl = 0;
		else cl = (size_t)(strrchr(cur, '/') - cur);
		cur[cl] = 0;
		snprintf(todo, sizeof todo, "%s", rest);
		p = todo;
	}
	host_of_guest(cl ? cur : "/", out, outlen);
	return 0;
}

/* Host path of a guest path argument. Relative paths start from the caller's working directory,
 * a host path that is mapped back into the guest when it lies below the guest root. */
static int host_path_of(pid_t tid, uint64_t addr, int follow, char *host, size_t len) {
	char path[4096], g[8192];
	if (mem_read_str(tid, addr, path, sizeof path) < 0) return -EFAULT;
	if (!guest_root) return -ENOTSUP;
	if (path[0] == '/') return resolve_guest(path, follow, host, len);
	char cwdl[64], cwd[4096];
	snprintf(cwdl, sizeof cwdl, "/proc/%d/cwd", tid);
	ssize_t n = readlink(cwdl, cwd, sizeof cwd - 1);
	if (n <= 0) return -ENOENT;
	cwd[n] = 0;
	static char root_real[4096];
	if (!root_real[0] && !realpath(guest_root, root_real)) snprintf(root_real, sizeof root_real, "%s", guest_root);
	const char *roots[2] = { guest_root, root_real };
	for (int i = 0; i < 2; i++) {
		size_t rl = strlen(roots[i]);
		if (!strncmp(cwd, roots[i], rl) && (cwd[rl] == '/' || !cwd[rl])) {
			snprintf(g, sizeof g, "%s/%s", cwd[rl] ? cwd + rl : "", path);
			return resolve_guest(g, follow, host, len);
		}
	}
	snprintf(host, len, "%s/%s", cwd, path);
	return 0;
}

/* Guest xattr reads: SELinux labels come from the image (user.gd.selinux, written at install);
 * other names are read as they are. */
static void handle_getxattr(void) {
	uint64_t id = req->id;
	pid_t tid = (pid_t)req->pid;
	__u64 *a = req->data.args;
	char name[256], host[4096 + 256];
	if (mem_read_str(tid, a[1], name, sizeof name) < 0) { respond(id, 0, -EFAULT); return; }
	int r;
	if (req->data.nr == __NR_fgetxattr) {
		char link[64];
		snprintf(link, sizeof link, "/proc/%d/fd/%d", tid, (int)a[0]);
		ssize_t n = readlink(link, host, sizeof host - 1);
		if (n <= 0 || host[0] != '/') { respond_continue(id); return; }
		host[n] = 0;
	} else if ((r = host_path_of(tid, a[0], req->data.nr != __NR_lgetxattr, host, sizeof host)) < 0) {
		respond(id, 0, r);
		return;
	}
	const char *real = !strcmp(name, "security.selinux") ? "user.gd.selinux" : name;
	size_t size = (size_t)a[3];
	if (size > 65536) size = 65536;
	char *value = malloc(size ? size : 1);
	ssize_t n = req->data.nr == __NR_lgetxattr ? lgetxattr(host, real, value, size) : getxattr(host, real, value, size);
	if (n < 0 && real != name && errno == ENODATA) {
		/* Files GuestDroid created itself: a generic label. */
		static const char def[] = "u:object_r:system_file:s0";
		n = (ssize_t)sizeof def;
		if (size) {
			if (size < sizeof def) n = -1, errno = ERANGE;
			else memcpy(value, def, sizeof def);
		}
	}
	int err = n < 0 ? -errno : 0;
	if (n > 0 && size && mem_write(tid, a[2], value, (size_t)n) < 0) err = -EFAULT;
	free(value);
	respond(id, err ? 0 : n, err);
}

/* ---- selinuxfs transaction files ----
 * libselinux writes a request to /sys/fs/selinux/create (or access) and reads the answer from the
 * same descriptor. These files are pseudo-terminal slaves; gdsup reads requests on the masters. */

enum { TXN_CREATE, TXN_ACCESS, NTXN };
static const char *txn_names[NTXN] = { "create", "access" };
static int txn_master[NTXN] = { -1, -1 };

static void setup_selinux_txn(const char *selinuxfs) {
	/* "access" stays the file prepare-rootfs.sh writes (any request reads back "allow all"),
	 * which concurrent callers can share; one pseudo-terminal would mix their answers. */
	for (int i = 0; i < NTXN; i++) {
		if (i == TXN_ACCESS) continue;
		int m = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC | O_NONBLOCK);
		if (m < 0 || grantpt(m) < 0 || unlockpt(m) < 0) { LOG("selinuxfs %s: %s", txn_names[i], strerror(errno)); continue; }
		const char *slave = ptsname(m);
		int sfd = open(slave, O_RDWR | O_NOCTTY | O_CLOEXEC);
		if (sfd >= 0) {
			struct termios t;
			tcgetattr(sfd, &t);
			cfmakeraw(&t);
			tcsetattr(sfd, TCSANOW, &t);
			/* Kept open: the line settings stay while no guest process has it open. */
		}
		char link[4096];
		snprintf(link, sizeof link, "%s/%s", selinuxfs, txn_names[i]);
		unlink(link);
		if (symlink(slave, link) < 0) LOG("%s: %s", link, strerror(errno));
		txn_master[i] = m;
	}
}

static void handle_selinux_txn(int i) {
	char req_buf[1024];
	ssize_t n = read(txn_master[i], req_buf, sizeof req_buf - 1);
	if (n <= 0) return;
	req_buf[n] = 0;
	char answer[512];
	if (i == TXN_ACCESS) {
		/* allowed decided auditallow auditdeny seqno flags: everything allowed (permissive guest). */
		snprintf(answer, sizeof answer, "ffffffff ffffffff 0 ffffffff 1 0");
	} else {
		/* "scon tcon tclass": a process context for an executable's label, foo_exec -> u:r:foo:s0
		 * (the type transitions of Android's policy follow this naming). */
		char scon[256] = "", tcon[256] = "";
		sscanf(req_buf, "%255s %255s", scon, tcon);
		char type[256] = "unlabeled";
		char *c1 = strchr(tcon, ':'), *c2 = c1 ? strchr(c1 + 1, ':') : NULL, *c3 = c2 ? strchr(c2 + 1, ':') : NULL;
		if (c2 && c3 && c3 - c2 - 1 < (long)sizeof type) {
			memcpy(type, c2 + 1, (size_t)(c3 - c2 - 1));
			type[c3 - c2 - 1] = 0;
		}
		size_t tl = strlen(type);
		if (tl > 5 && !strcmp(type + tl - 5, "_exec")) type[tl - 5] = 0;
		snprintf(answer, sizeof answer, "u:r:%s:s0", type);
		if (!strcmp(answer, scon)) snprintf(answer, sizeof answer, "u:r:%s_child:s0", type);
	}
	if (write(txn_master[i], answer, strlen(answer) + 1) < 0) { /* reader gone */ }
}

static void handle_setxattr(void) {
	uint64_t id = req->id;
	pid_t tid = (pid_t)req->pid;
	__u64 *a = req->data.args;
	char name[256];
	if (mem_read_str(tid, a[1], name, sizeof name) < 0) { respond(id, 0, -EFAULT); return; }
	if (!strncmp(name, "security.", 9)) { respond(id, 0, 0); return; }
	if (req->data.nr == __NR_fsetxattr) { respond_continue(id); return; }
	char host[4096 + 256];
	int r = host_path_of(tid, a[0], req->data.nr != __NR_lsetxattr, host, sizeof host);
	if (r < 0) { respond(id, 0, r); return; }
	size_t size = (size_t)a[3];
	if (size > 65536) { respond(id, 0, -E2BIG); return; }
	char *value = malloc(size ? size : 1);
	if (mem_read(tid, a[2], value, size) < 0) { free(value); respond(id, 0, -EFAULT); return; }
	r = req->data.nr == __NR_lsetxattr ? lsetxattr(host, name, value, size, (int)a[4])
	                                        : setxattr(host, name, value, size, (int)a[4]);
	int err = r < 0 ? -errno : 0;
	free(value);
	respond(id, 0, err);
}

/* SIGTERM: stop the guest. proot runs with --kill-on-exit, so its tracees end with it. */
static void on_sigterm(int sig) {
	(void)sig;
	if (tracer_pid > 0) kill(tracer_pid, SIGKILL);
	_exit(0);
}

/* statfs: the guest's /sys/fs/selinux (a directory of files, see prepare-rootfs.sh) must report
 * the selinuxfs magic for libselinux to treat SELinux as enabled. Other paths are resolved here
 * as for setxattr. */
static void handle_statfs(void) {
	uint64_t id = req->id;
	pid_t tid = (pid_t)req->pid;
	__u64 *a = req->data.args;
	char path[4096], host[4096 + 256];
	if (mem_read_str(tid, a[0], path, sizeof path) < 0) { respond(id, 0, -EFAULT); return; }
	struct statfs sf;
	if (!strcmp(path, "/sys/fs/selinux") || !strncmp(path, "/sys/fs/selinux/", 16)) {
		memset(&sf, 0, sizeof sf);
		sf.f_type = 0xf97cff8c; /* SELINUX_MAGIC */
		sf.f_bsize = 4096;
		sf.f_namelen = 255;
	} else {
		int r;
		if ((r = host_path_of(tid, a[0], 1, host, sizeof host)) < 0) { respond(id, 0, r); return; }
		r = statfs(host, &sf);
		if (r < 0) { respond(id, 0, -errno); return; }
	}
	respond(id, 0, mem_write(tid, a[1], &sf, sizeof sf) < 0 ? -EFAULT : 0);
}

/* timerfd_create(CLOCK_*_ALARM): the same timer on the clock without wakeup (an app cannot
 * wake the host from suspend), installed in the caller. AlarmManager's native code needs it;
 * without it, Android 7's fallback path crashes on listener alarms. */
static void handle_timerfd_create(void) {
	uint64_t id = req->id;
	__u64 *a = req->data.args;
	int clock = (int)a[0] == CLOCK_REALTIME_ALARM ? CLOCK_REALTIME : CLOCK_BOOTTIME;
	int flags = (int)a[1];
	int fd = (int)syscall(__NR_timerfd_create, clock, flags & ~TFD_CLOEXEC);
	if (fd < 0) { respond(id, 0, -errno); return; }
	struct seccomp_notif_addfd af = { .id = id, .srcfd = (uint32_t)fd, .newfd_flags = (flags & TFD_CLOEXEC) ? O_CLOEXEC : 0 };
	int nfd = ioctl(listener, SECCOMP_IOCTL_NOTIF_ADDFD, &af);
	close(fd);
	if (nfd < 0) { respond(id, 0, -errno); return; }
	respond(id, nfd, 0);
}

/* prlimit64 setting a limit: a hard limit above the current one cannot be granted to an app;
 * the limit is applied clamped to the current hard limit, or not at all, and the call succeeds (init sets
 * "rlimit rtprio 10 10" for some services and gives up starting them on failure). */
static void handle_prlimit(void) {
	uint64_t id = req->id;
	pid_t tid = (pid_t)req->pid;
	__u64 args[4], *a = req->data.args;
	if (req->data.nr == __NR_setrlimit) {
		/* setrlimit(resource, limit) as prlimit64(0, resource, limit, NULL) */
		args[0] = 0; args[1] = a[0]; args[2] = a[1]; args[3] = 0;
		a = args;
	}
	pid_t pid = a[0] ? (pid_t)a[0] : tid;
	struct rlimit64 nl, old;
	if (mem_read(tid, a[2], &nl, sizeof nl) < 0) { respond(id, 0, -EFAULT); return; }
	long r = syscall(__NR_prlimit64, pid, (int)a[1], &nl, &old);
	if (r < 0 && errno == EPERM) {
		struct rlimit64 cur;
		if (syscall(__NR_prlimit64, pid, (int)a[1], NULL, &cur) == 0) {
			if (nl.rlim_max > cur.rlim_max) nl.rlim_max = cur.rlim_max;
			if (nl.rlim_cur > nl.rlim_max) nl.rlim_cur = nl.rlim_max;
			r = syscall(__NR_prlimit64, pid, (int)a[1], &nl, &old);
		}
	}
	if (r < 0) {
		/* Not settable from here either (the host's policy may refuse setting another
		 * process's limits): report the call as done; the old values are the current ones. */
		DBG("prlimit64(%d, %d): %s; reported as done", pid, (int)a[1], strerror(errno));
		if (syscall(__NR_prlimit64, pid, (int)a[1], NULL, &old) < 0) memset(&old, 0, sizeof old);
	}
	if (a[3] && mem_write(tid, a[3], &old, sizeof old) < 0) { respond(id, 0, -EFAULT); return; }
	respond(id, 0, 0);
}

/* uname with the release of -u (Android 11 and later check it against their VINTF matrix). */
static const char *kernel_release;

static void handle_uname(void) {
	if (!kernel_release) { respond_continue(req->id); return; }
	struct utsname u;
	if (uname(&u) < 0) { respond(req->id, 0, -errno); return; }
	snprintf(u.release, sizeof u.release, "%s-guestdroid", kernel_release);
	respond(req->id, 0, mem_write((pid_t)req->pid, req->data.args[0], &u, sizeof u) < 0 ? -EFAULT : 0);
}

/* sched_setscheduler and sched_setattr: done when allowed; a real-time policy an app may not use
 * (SCHED_FIFO, SCHED_RR without CAP_SYS_NICE) is reported as set. Bluetooth, for one, gives up
 * when it fails. */
static void handle_sched(void) {
	uint64_t id = req->id;
	pid_t tid = (pid_t)req->pid;
	__u64 *a = req->data.args;
	pid_t target = a[0] ? (pid_t)a[0] : tid;
	long r;
	if (req->data.nr == __NR_sched_setscheduler) {
		struct sched_param sp;
		if (mem_read(tid, a[2], &sp, sizeof sp) < 0) { respond(id, 0, -EFAULT); return; }
		r = syscall(__NR_sched_setscheduler, target, (int)a[1], &sp);
	} else {
		uint8_t attr[128];
		uint32_t size;
		if (mem_read(tid, a[1], &size, 4) < 0) { respond(id, 0, -EFAULT); return; }
		if (size < 48 || size > sizeof attr) size = 48;
		if (mem_read(tid, a[1], attr, size) < 0) { respond(id, 0, -EFAULT); return; }
		r = syscall(__NR_sched_setattr, target, attr, (unsigned)a[2]);
	}
	if (r < 0 && errno == EPERM) r = 0;
	respond(id, 0, r < 0 ? -errno : 0);
}

/* ---- BPF maps and programs the guest's framework opens ----
 * bpfloader cannot create maps or load programs in an app, so pinned objects are missing; code
 * that opens them (BpfMap, Android 13 and later; system_server's network services, Android 14
 * and later) aborts or fails. Their stand-ins: with -B, the pins of the guest's BPF objects
 * (bpffs.c, bound at /sys/fs/bpf); without, the few fixed paths below. Each opened pin is a memfd
 * gdsup keeps (every opener gets the same one), backed by an in-memory map: lookups, updates,
 * deletions and key iteration work; programs do nothing. (With -B the memfd is a file in
 * <BPFFS_DIR>.maps.) Other bpf() calls go to the kernel. */
static const struct bpf_pin fixed_pins[] = {
	/* libmeminfo's GPU memory map (Android 13; 14 and later), which it aborts without. Android 17's
	 * image has no object defining it. */
	{ "/sys/fs/bpf/map_gpu_mem_gpu_mem_total_map", 0, 1 /* BPF_MAP_TYPE_HASH */, 8, 8, 1024, 0 },
	{ "/sys/fs/bpf/map_gpuMem_gpu_mem_total_map", 0, 1, 8, 8, 1024, 0 },
};
static struct bpf_pin *pins;
static int npins;

struct bmap {
	struct bpf_pin pin;
	int memfd;
	uint32_t vsize;  /* value size in syscalls (per-CPU maps: one rounded value per possible CPU) */
	uint32_t n;      /* entries in use (hash-like maps) */
	uint8_t *keys, *vals; /* hash-like: n entries; arrays: max_entries values */
	int array;
};
static struct bmap **bmaps;
static int nbmaps;

static int possible_cpus(void) {
	static int n;
	if (n) return n;
	n = 1;
	FILE *f = fopen("/sys/devices/system/cpu/possible", "r");
	int a, b;
	if (f) {
		if (fscanf(f, "%d-%d", &a, &b) == 2) n = b + 1;
		fclose(f);
	}
	return n;
}

static struct bmap *bmap_open(const struct bpf_pin *pin) {
	for (int i = 0; i < nbmaps; i++)
		if (!strcmp(bmaps[i]->pin.path, pin->path)) return bmaps[i];
	struct bmap *m = calloc(1, sizeof *m);
	m->pin = *pin;
	char name[32];
	snprintf(name, sizeof name, "gdbpf-%d", nbmaps);
	if (bpffs_dir) {
		/* A file next to the stand-in: Android 15 takes fcntl locks on map descriptors, which
		 * the host's SELinux policy refuses on an app's memfd. */
		char path[4096];
		snprintf(path, sizeof path, "%s.maps", bpffs_dir);
		mkdir(path, 0700);
		snprintf(path, sizeof path, "%s.maps/%s", bpffs_dir, name);
		m->memfd = open(path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	} else {
		m->memfd = (int)syscall(__NR_memfd_create, name, MFD_CLOEXEC);
	}
	if (m->memfd < 0) { free(m); return NULL; }
	uint32_t t = pin->type;
	int percpu = t == 5 || t == 6 || t == 10 || t == 21; /* PERCPU_HASH, PERCPU_ARRAY, LRU_PERCPU_HASH, PERCPU_CGROUP_STORAGE */
	m->vsize = percpu ? ((pin->value_size + 7) & ~7u) * (uint32_t)possible_cpus() : pin->value_size;
	m->array = t == 2 || t == 6; /* ARRAY, PERCPU_ARRAY */
	if (!pin->is_prog && m->array && pin->key_size == 4)
		m->vals = calloc(pin->max_entries ? pin->max_entries : 1, m->vsize ? m->vsize : 1);
	bmaps = realloc(bmaps, (size_t)(nbmaps + 1) * sizeof *bmaps);
	bmaps[nbmaps++] = m;
	return m;
}

/* The stand-in behind a guest descriptor, or NULL. */
static struct bmap *bmap_of(pid_t tid, int fd) {
	char link[64], target[128];
	snprintf(link, sizeof link, "/proc/%d/fd/%d", tid, fd);
	ssize_t n = readlink(link, target, sizeof target - 1);
	if (n <= 0) return NULL;
	target[n] = 0;
	int i;
	const char *g = strstr(target, "gdbpf-"); /* "/memfd:gdbpf-N (deleted)" or "<dir>.maps/gdbpf-N" */
	if (g && sscanf(g, "gdbpf-%d", &i) == 1 && i >= 0 && i < nbmaps) return bmaps[i];
	return NULL;
}

static long bmap_find(struct bmap *m, const uint8_t *key) {
	for (uint32_t i = 0; i < m->n; i++)
		if (!memcmp(m->keys + (size_t)i * m->pin.key_size, key, m->pin.key_size)) return i;
	return -1;
}

/* Value slot for key (arrays: by index), creating it when create is set; NULL if none. */
static uint8_t *bmap_slot(struct bmap *m, const uint8_t *key, int create, int *err) {
	*err = 0;
	if (m->array) {
		uint32_t k;
		memcpy(&k, key, 4);
		if (!m->vals || k >= m->pin.max_entries) { *err = m->vals ? -E2BIG : -ENOENT; return NULL; }
		return m->vals + (size_t)k * m->vsize;
	}
	long i = bmap_find(m, key);
	if (i >= 0) return m->vals + (size_t)i * m->vsize;
	if (!create) { *err = -ENOENT; return NULL; }
	if (m->n >= m->pin.max_entries) { *err = -E2BIG; return NULL; }
	m->keys = realloc(m->keys, (size_t)(m->n + 1) * m->pin.key_size);
	m->vals = realloc(m->vals, (size_t)(m->n + 1) * m->vsize);
	memcpy(m->keys + (size_t)m->n * m->pin.key_size, key, m->pin.key_size);
	memset(m->vals + (size_t)m->n * m->vsize, 0, m->vsize);
	return m->vals + (size_t)(m->n++) * m->vsize;
}

static void handle_bpf(void) {
	uint64_t id = req->id;
	pid_t tid = (pid_t)req->pid;
	__u64 *a = req->data.args;
	int cmd = (int)a[0];
	uint8_t attr[64] = { 0 };
	size_t size = a[2] < sizeof attr ? (size_t)a[2] : sizeof attr;
	if (!a[1] || mem_read(tid, a[1], attr, size) < 0) { respond_continue(id); return; }
	if (cmd == 7 /* BPF_OBJ_GET: pathname, bpf_fd, file_flags */) {
		uint64_t path_ptr;
		char path[256];
		memcpy(&path_ptr, attr, 8);
		if (mem_read_str(tid, path_ptr, path, sizeof path) < 0) { respond_continue(id); return; }
		const struct bpf_pin *pin = NULL;
		for (int i = 0; i < npins && !pin; i++) if (!strcmp(path, pins[i].path)) pin = &pins[i];
		for (size_t i = 0; i < sizeof fixed_pins / sizeof fixed_pins[0] && !pin; i++)
			if (!strcmp(path, fixed_pins[i].path)) pin = &fixed_pins[i];
		if (!pin) {
			if (bpffs_dir && under(path, "/sys/fs/bpf")) { LOG("bpf: no pin %s (%d)", path, tid); respond(id, 0, -ENOENT); }
			else respond_continue(id);
			return;
		}
		struct bmap *m = bmap_open(pin);
		if (!m) { respond(id, 0, -ENOMEM); return; }
		struct seccomp_notif_addfd af = { .id = id, .srcfd = (uint32_t)m->memfd, .newfd_flags = O_CLOEXEC };
		int nfd = ioctl(listener, SECCOMP_IOCTL_NOTIF_ADDFD, &af);
		if (nfd < 0) { respond(id, 0, -errno); return; }
		DBG("bpf: %s -> fd %d in %d", path, nfd, tid);
		respond(id, nfd, 0);
		return;
	}
	uint32_t map_fd;
	memcpy(&map_fd, attr, 4);
	struct bmap *m = bmap_of(tid, (int)map_fd);
	if (!m) { respond_continue(id); return; }
	uint64_t kp, vp;
	memcpy(&kp, attr + 8, 8);
	memcpy(&vp, attr + 16, 8);
	uint32_t ks = m->pin.key_size;
	uint8_t key[512], *slot;
	int err;
	if (m->pin.is_prog && cmd != 15) { respond(id, 0, cmd >= 1 && cmd <= 4 ? -EINVAL : 0); return; }
	if ((cmd >= 1 && cmd <= 4) && (ks > sizeof key || m->vsize > 65536)) { respond(id, 0, -EINVAL); return; }
	switch (cmd) {
	case 1: /* BPF_MAP_LOOKUP_ELEM: map_fd, key, value, flags */
		if (mem_read(tid, kp, key, ks) < 0) { respond(id, 0, -EFAULT); return; }
		slot = bmap_slot(m, key, 0, &err);
		if (!slot) { respond(id, 0, err); return; }
		if (mem_write(tid, vp, slot, m->vsize) < 0) { respond(id, 0, -EFAULT); return; }
		respond(id, 0, 0);
		return;
	case 2: { /* BPF_MAP_UPDATE_ELEM: flags BPF_ANY 0, BPF_NOEXIST 1, BPF_EXIST 2 */
		uint64_t flags;
		memcpy(&flags, attr + 24, 8);
		if (mem_read(tid, kp, key, ks) < 0) { respond(id, 0, -EFAULT); return; }
		int exists = m->array || bmap_find(m, key) >= 0;
		if ((flags & 3) == 1 && exists) { respond(id, 0, -EEXIST); return; }
		if ((flags & 3) == 2 && !exists) { respond(id, 0, -ENOENT); return; }
		uint8_t *val = malloc(m->vsize ? m->vsize : 1);
		if (mem_read(tid, vp, val, m->vsize) < 0) { free(val); respond(id, 0, -EFAULT); return; }
		slot = bmap_slot(m, key, 1, &err);
		if (slot) memcpy(slot, val, m->vsize);
		free(val);
		respond(id, 0, slot ? 0 : err);
		return;
	}
	case 3: { /* BPF_MAP_DELETE_ELEM */
		if (m->array) { respond(id, 0, -EINVAL); return; }
		if (mem_read(tid, kp, key, ks) < 0) { respond(id, 0, -EFAULT); return; }
		long i = bmap_find(m, key);
		if (i < 0) { respond(id, 0, -ENOENT); return; }
		m->n--;
		memmove(m->keys + (size_t)i * ks, m->keys + (size_t)(i + 1) * ks, (size_t)(m->n - (uint32_t)i) * ks);
		memmove(m->vals + (size_t)i * m->vsize, m->vals + (size_t)(i + 1) * m->vsize, (size_t)(m->n - (uint32_t)i) * m->vsize);
		respond(id, 0, 0);
		return;
	}
	case 4: { /* BPF_MAP_GET_NEXT_KEY: key (NULL or missing: first), next_key */
		long next = 0;
		if (m->array) {
			uint32_t k = 0;
			if (kp && mem_read(tid, kp, &k, 4) == 0 && k < m->pin.max_entries) next = (long)k + 1;
			if ((uint64_t)next >= m->pin.max_entries) { respond(id, 0, -ENOENT); return; }
			uint32_t nk = (uint32_t)next;
			if (mem_write(tid, vp, &nk, 4) < 0) { respond(id, 0, -EFAULT); return; }
			respond(id, 0, 0);
			return;
		}
		if (kp && mem_read(tid, kp, key, ks) == 0) {
			long i = bmap_find(m, key);
			next = i >= 0 ? i + 1 : 0;
		}
		if ((uint32_t)next >= m->n) { respond(id, 0, -ENOENT); return; }
		if (mem_write(tid, vp, m->keys + (size_t)next * ks, ks) < 0) { respond(id, 0, -EFAULT); return; }
		respond(id, 0, 0);
		return;
	}
	case 15: { /* BPF_OBJ_GET_INFO_BY_FD: bpf_fd, info_len, info */
		uint32_t info_len;
		uint64_t info_ptr;
		memcpy(&info_len, attr + 4, 4);
		memcpy(&info_ptr, attr + 8, 8);
		uint32_t info[30] = { 0 }; /* struct bpf_map_info: type, id, key_size, value_size, max_entries, map_flags, ... */
		info[0] = m->pin.type;
		for (int i = 0; i < nbmaps; i++) if (bmaps[i] == m) info[1] = (uint32_t)i + 1;
		info[2] = m->pin.key_size;
		info[3] = m->pin.value_size;
		info[4] = m->pin.max_entries;
		info[5] = m->pin.flags;
		if (info_len > sizeof info) info_len = sizeof info;
		if (mem_write(tid, info_ptr, info, info_len) < 0) { respond(id, 0, -EFAULT); return; }
		mem_write(tid, a[1] + 4, &info_len, 4);
		respond(id, 0, 0);
		return;
	}
	default: /* attach, detach, query, freeze, ...: nothing to do */
		DBG("bpf: command %d on %s (%d): nothing done", cmd, m->pin.path, tid);
		respond(id, 0, 0);
		return;
	}
}

/* -A: when a guest thread aborts, the stack words that point into executable mappings
 * (return addresses, and some noise) as library+offset: crash_dump cannot trace guest threads,
 * which proot traces. */
static int abort_trace;

static void handle_abort(void) {
	pid_t tid = (pid_t)req->pid;
	if (!abort_trace) { respond_continue(req->id); return; }
	char path[64], line[512];
	unsigned long long sp = 0;
	snprintf(path, sizeof path, "/proc/%d/syscall", tid);
	FILE *f = fopen(path, "r");
	if (f) {
		if (fgets(line, sizeof line, f)) {
			char *tok = strtok(line, " ");
			for (int i = 0; tok && i < 7; i++) tok = strtok(NULL, " ");
			if (tok) sp = strtoull(tok, NULL, 16);
		}
		fclose(f);
	}
	struct { uint64_t start, end, offset; char path[160]; } map[512];
	int nmap = 0;
	snprintf(path, sizeof path, "/proc/%d/maps", tid);
	f = fopen(path, "r");
	while (f && nmap < 512 && fgets(line, sizeof line, f)) {
		unsigned long long a, b, off;
		char perms[8], name[256] = "";
		if (sscanf(line, "%llx-%llx %7s %llx %*s %*s %255[^\n]", &a, &b, perms, &off, name) >= 4 && perms[2] == 'x') {
			map[nmap].start = a;
			map[nmap].end = b;
			map[nmap].offset = off;
			snprintf(map[nmap].path, sizeof map[nmap].path, "%s", name[0] ? name : "?");
			nmap++;
		}
	}
	if (f) fclose(f);
	static uint64_t stack[4096];
	LOG("abort in %d (sp %#llx):", tid, sp);
	size_t got = 0;
	/* Up to the end of the stack mapping: a page at a time. */
	uint64_t first = sp & ~(uint64_t)4095;
	if (sp && mem_read(tid, sp, stack, (size_t)(first + 4096 - sp)) == 0) {
		got = (size_t)(first + 4096 - sp);
		while (got + 4096 <= sizeof stack && mem_read(tid, sp + got, (uint8_t *)stack + got, 4096) == 0) got += 4096;
	}
	if (got) {
		int shown = 0;
		for (size_t i = 0; i < got / 8 && shown < 48; i++)
			for (int k = 0; k < nmap; k++)
				if (stack[i] >= map[k].start && stack[i] < map[k].end) {
					const char *base = strrchr(map[k].path, '/');
					LOG("  #%02d %s+%#llx", shown++, base ? base + 1 : map[k].path,
					    (unsigned long long)(stack[i] - map[k].start + map[k].offset));
					break;
				}
	}
	respond_continue(req->id);
}

static void on_sigusr1(int sig) {
	(void)sig;
	shot_requested = 1;
}

/* SIGUSR2: binder threads waiting for a reply, with the transaction they wait on (debugging). */
static volatile sig_atomic_t dump_requested;
static void on_sigusr2(int sig) {
	(void)sig;
	dump_requested = 1;
}

static void binder_dump(void) {
	dump_requested = 0;
	LOG("binder state:");
	for (struct proc *p = procs; p; p = p->next) {
		if (p->dead) continue;
		for (struct thread *t = p->threads; t; t = t->next) {
			if (t->tid < 0) continue;
			struct txn *x = t->stack;
			if (!x) continue;
			if (x->from == t)
				LOG("  %d/%d (domain %d) waits: txn %d code %u to %d (thread %d)%s", p->tgid, t->tid, p->ctx, x->id, x->code,
				    x->to_proc ? x->to_proc->tgid : -1, x->to_thread ? x->to_thread->tid : -1, t->waiting ? " [waiting]" : "");
			else
				LOG("  %d/%d (domain %d) handles: txn %d code %u from %d%s", p->tgid, t->tid, p->ctx, x->id, x->code, x->from_tgid,
				    t->waiting ? " [waiting]" : "");
		}
	}
}

/* ---- launcher ---- */

static int install_filter(void) {
	/* Notify: xattr writes, credential calls, binder and framebuffer ioctls, capability prctls
	 * and getsockopt(SO_PEERCRED). proot's fake root (-0) handles chown and file ownership; it
	 * never sees the credential calls, so it treats every guest process as root. */
#define LD_NR BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr))
#define LD_ARG(n) BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[n]))
#define RET(x) BPF_STMT(BPF_RET | BPF_K, (x))
#define JEQ(v, t, f) BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (v), (t), (f))
#define RANGE(lo, hi) BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, (lo), 0, 2), \
		BPF_JUMP(BPF_JMP | BPF_JGT | BPF_K, (hi), 1, 0), RET(SECCOMP_RET_USER_NOTIF)
	struct sock_filter f[] = {
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, arch)),
		JEQ(AUDIT_ARCH_AARCH64, 1, 0),
		RET(SECCOMP_RET_ALLOW),
		LD_NR,
		RANGE(__NR_setxattr, __NR_fgetxattr), /* xattr writes and reads */
		JEQ(__NR_statfs, 0, 1),
		RET(SECCOMP_RET_USER_NOTIF),
		/* timerfd_create with an alarm clock (needs CAP_WAKE_ALARM) */
		JEQ(__NR_timerfd_create, 0, 5),
		LD_ARG(0),
		JEQ(CLOCK_REALTIME_ALARM, 1, 0),
		JEQ(CLOCK_BOOTTIME_ALARM, 0, 1),
		RET(SECCOMP_RET_USER_NOTIF),
		LD_NR,
		/* abort() (SIGABRT by rt_tgsigqueueinfo or tgkill): its stack is logged with -A */
		JEQ(__NR_tgkill, 1, 0),
		JEQ(__NR_rt_tgsigqueueinfo, 0, 4),
		LD_ARG(2),
		JEQ(SIGABRT, 1, 0),
		RET(SECCOMP_RET_ALLOW),
		RET(SECCOMP_RET_USER_NOTIF),
		/* uname (the kernel release of -u); real-time scheduling requests; bpf */
		JEQ(__NR_bpf, 3, 0),
		JEQ(__NR_uname, 2, 0),
		JEQ(__NR_sched_setscheduler, 1, 0),
		JEQ(__NR_sched_setattr, 0, 1),
		RET(SECCOMP_RET_USER_NOTIF),
		/* setrlimit, and prlimit64 that sets a limit (raising a hard limit needs CAP_SYS_RESOURCE) */
		JEQ(__NR_setrlimit, 2, 0),
		JEQ(__NR_prlimit64, 0, 3),
		LD_ARG(2),
		JEQ(0, 1, 0),
		RET(SECCOMP_RET_USER_NOTIF),
		LD_NR,
		/* mmap with a hint in the ART boot image range and no fixed flag: traced, so proot
		 * makes the hint exact (patch 0106, PROOT_MMAP_HINT_EXACT) */
		JEQ(__NR_mmap, 0, 9),
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[0]) + 4),
		JEQ(0, 0, 7),
		LD_ARG(0),
		BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, 0x60000000, 0, 5),
		BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, 0x80000000, 4, 0),
		LD_ARG(3),
		BPF_STMT(BPF_ALU | BPF_AND | BPF_K, 0x100010), /* MAP_FIXED_NOREPLACE | MAP_FIXED */
		JEQ(0, 0, 1),
		RET(SECCOMP_RET_TRACE),
		LD_NR,
		RANGE(__NR_setregid, __NR_setfsgid),
		RANGE(__NR_getgroups, __NR_setgroups),
		RANGE(__NR_getuid, __NR_getegid),
		RANGE(__NR_capget, __NR_capset),
		JEQ(__NR_ioctl, 0, 10),
		LD_ARG(1),
		BPF_STMT(BPF_ALU | BPF_AND | BPF_K, 0xff00),
		JEQ('I' << 8, 6, 0), /* ION (Codec2 on Android 9 to 11) */
		JEQ('U' << 8, 5, 0), /* usbfs (host USB devices) */
		JEQ('b' << 8, 4, 0), /* binder */
		JEQ('F' << 8, 3, 0), /* framebuffer */
		JEQ('E' << 8, 2, 0), /* evdev */
		JEQ('g' << 8, 1, 0), /* credential calls forwarded by proot */
		RET(SECCOMP_RET_ALLOW),
		RET(SECCOMP_RET_USER_NOTIF),
		JEQ(__NR_prctl, 0, 7),
		LD_ARG(0),
		JEQ(PR_SET_KEEPCAPS, 4, 0),
		JEQ(PR_CAPBSET_DROP, 3, 0),
		JEQ(PR_SET_SECUREBITS, 2, 0),
		JEQ(PR_CAP_AMBIENT, 1, 0),
		RET(SECCOMP_RET_ALLOW),
		RET(SECCOMP_RET_USER_NOTIF),
		JEQ(__NR_getsockopt, 0, 6),
		LD_ARG(1),
		JEQ(SOL_SOCKET, 0, 2),
		LD_ARG(2),
		JEQ(SO_PEERCRED, 1, 0),
		RET(SECCOMP_RET_ALLOW),
		RET(SECCOMP_RET_USER_NOTIF),
		/* Netlink (closed to apps): socket() is emulated with a Unix socket at a descriptor in
		 * [NL_FD_MIN, NL_FD_MAX), and calls on descriptors in that range are notified. */
		JEQ(__NR_socket, 0, 5),
		LD_ARG(0),
		JEQ(AF_NETLINK, 2, 0),
		JEQ(15 /* AF_KEY */, 1, 0),
		RET(SECCOMP_RET_ALLOW),
		RET(SECCOMP_RET_USER_NOTIF),
		JEQ(__NR_bind, 8, 0),
		JEQ(__NR_connect, 7, 0),
		JEQ(__NR_getsockname, 6, 0),
		JEQ(__NR_setsockopt, 5, 0),
		JEQ(__NR_sendto, 4, 0),
		JEQ(__NR_sendmsg, 3, 0),
		JEQ(__NR_write, 2, 0),  /* requests written with write(2) (Android 17) */
		JEQ(__NR_writev, 1, 0),
		RET(SECCOMP_RET_ALLOW),
		LD_ARG(0),
		BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, NL_FD_MIN, 0, 2),
		BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, NL_FD_MAX, 1, 0),
		RET(SECCOMP_RET_USER_NOTIF),
		RET(SECCOMP_RET_ALLOW),
	};
	struct sock_fprog prog = { sizeof f / sizeof f[0], f };
	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) < 0) return -1;
	/* Once gdsup has received a notification, only fatal signals interrupt the waiting call:
	 * the emulated calls (capget and the like) never fail with EINTR on a device, and zygote's
	 * SIGCHLD handler does not restart calls. Linux 5.19 and later. */
	int fd = (int)syscall(__NR_seccomp, SECCOMP_SET_MODE_FILTER,
	                      SECCOMP_FILTER_FLAG_NEW_LISTENER | SECCOMP_FILTER_FLAG_WAIT_KILLABLE_RECV, &prog);
	if (fd >= 0 || errno != EINVAL) return fd;
	return (int)syscall(__NR_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_NEW_LISTENER, &prog);
}

static int send_fd(int sock, int fd) {
	char c = 0;
	struct iovec iov = { &c, 1 };
	char cbuf[CMSG_SPACE(sizeof(int))];
	struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = cbuf, .msg_controllen = sizeof cbuf };
	struct cmsghdr *cm = CMSG_FIRSTHDR(&m);
	cm->cmsg_level = SOL_SOCKET;
	cm->cmsg_type = SCM_RIGHTS;
	cm->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(cm), &fd, sizeof fd);
	return sendmsg(sock, &m, 0) < 0 ? -1 : 0;
}

static int recv_fd(int sock) {
	char c;
	struct iovec iov = { &c, 1 };
	char cbuf[CMSG_SPACE(sizeof(int))];
	struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = cbuf, .msg_controllen = sizeof cbuf };
	if (recvmsg(sock, &m, 0) <= 0) return -1;
	struct cmsghdr *cm = CMSG_FIRSTHDR(&m);
	if (!cm || cm->cmsg_type != SCM_RIGHTS) return -1;
	int fd;
	memcpy(&fd, CMSG_DATA(cm), sizeof fd);
	return fd;
}

int main(int argc, char **argv) {
	const char *logpath = NULL;
	for (int k = 0; k < NINPUT; k++) inputs[k].peer = -1;
	const char *qemu_pipe_path = NULL;
	const char *kmsg_path = NULL;
	const char *selinuxfs_path = NULL;
	const char *control_path = NULL;
	int i = 1;
	for (; i < argc; i++) {
		if (!strcmp(argv[i], "-v")) verbose = 1;
		else if (!strcmp(argv[i], "-l") && i + 1 < argc) logpath = argv[++i];
		else if (!strcmp(argv[i], "-s") && i + 1 < argc) shot_path = argv[++i];
		else if (!strcmp(argv[i], "-q") && i + 1 < argc) qemu_pipe_path = argv[++i];
		else if (!strcmp(argv[i], "-k") && i + 1 < argc) kmsg_path = argv[++i];
		else if (!strcmp(argv[i], "-S") && i + 1 < argc) selinuxfs_path = argv[++i];
		else if (!strcmp(argv[i], "-r") && i + 1 < argc) guest_root = argv[++i];
		else if (!strcmp(argv[i], "-c") && i + 1 < argc) control_path = argv[++i];
		else if (!strcmp(argv[i], "-i") && i + 1 < argc) {
			struct stat st;
			if (stat(argv[++i], &st) < 0) { LOG("%s: %s", argv[i], strerror(errno)); return 1; }
			if (ninputs < NINPUT) {
				inputs[ninputs].set = 1;
				inputs[ninputs].ph_dev = st.st_dev;
				inputs[ninputs].ph_ino = st.st_ino;
				inputs[ninputs].peer = -1;
				ninputs++;
			}
		}
		else if (!strcmp(argv[i], "-1")) fb_single = 1;
		else if (!strcmp(argv[i], "-C") && i + 1 < argc) cred_dir = argv[++i];
		else if (!strcmp(argv[i], "-u") && i + 1 < argc) kernel_release = argv[++i];
		else if (!strcmp(argv[i], "-B") && i + 1 < argc) bpffs_dir = argv[++i];
		else if (!strcmp(argv[i], "-A")) abort_trace = 1;
		else if (!strcmp(argv[i], "-d") && i + 1 < argc) {
			if (sscanf(argv[++i], "%dx%d@%d", &fb_w, &fb_h, &fb_dpi) < 2) { LOG("bad -d %s", argv[i]); return 2; }
		} else if (!strcmp(argv[i], "-f") && i + 1 < argc) {
			struct stat st;
			if (stat(argv[++i], &st) < 0) { LOG("%s: %s", argv[i], strerror(errno)); return 1; }
			fb_ph.set = 1;
			fb_ph.dev = st.st_dev;
			fb_ph.ino = st.st_ino;
		}
		else if (!strcmp(argv[i], "-b") && i + 1 < argc) {
			struct stat st;
			if (stat(argv[++i], &st) < 0) { LOG("%s: %s", argv[i], strerror(errno)); return 1; }
			if (nph < NPH) { placeholders[nph].dev = st.st_dev; placeholders[nph].ino = st.st_ino; nph++; }
		} else if (!strcmp(argv[i], "--")) { i++; break; }
		else break;
	}
	if (i >= argc || !nph) {
		fprintf(stderr, "usage: gdsup [-v] [-k KMSG_FIFO] [-S SELINUXFS_DIR] [-r GUEST_ROOT] [-c CONTROL_SOCKET] [-i INPUT_PLACEHOLDER ...] [-l LOGDW_SOCKET] [-q QEMU_PIPE_FIFO] [-f FB_PLACEHOLDER] [-1] [-C CRED_DIR] [-u KERNEL_RELEASE] [-d WxH@DPI] [-s SHOT.ppm] -b PLACEHOLDER [-b ...] -- COMMAND [ARGS...]\n");
		return 2;
	}

	clock_gettime(CLOCK_MONOTONIC, &start_time);
	if (qemu_pipe_path) setup_qemu_pipe(qemu_pipe_path);
	if (bpffs_dir && guest_root) {
		unsigned ka = 0, kb = 0, kc = 0;
		struct utsname un;
		const char *rel = kernel_release;
		if (!rel && uname(&un) == 0) rel = un.release;
		if (rel) sscanf(rel, "%u.%u.%u", &ka, &kb, &kc);
		npins = bpffs_build(guest_root, bpffs_dir, ka << 24 | kb << 16 | (kc > 255 ? 255 : kc), &pins);
		DBG("bpffs: %d pins in %s", npins, bpffs_dir);
	}

	int sp[2];
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sp) < 0) { perror("socketpair"); return 1; }
	pid_t child = fork();
	if (child < 0) { perror("fork"); return 1; }
	if (child == 0) {
		close(sp[0]);
		int l = install_filter();
		if (l < 0) { perror("gdsup: seccomp"); _exit(127); }
		if (send_fd(sp[1], l) < 0) { perror("gdsup: send listener"); _exit(127); }
		close(l);
		close(sp[1]);
		/* The guest starts like a booted device: no descriptors beyond stdio (zygote checks). */
		if (syscall(436 /* close_range */, 3, ~0U, 0) < 0)
			for (int fd = 3; fd < 4096; fd++) close(fd);
		execvp(argv[i], argv + i);
		perror("gdsup: exec");
		_exit(127);
	}
	close(sp[1]);
	tracer_pid = child;
	listener = recv_fd(sp[0]);
	close(sp[0]);
	if (listener < 0) { LOG("no listener from child"); return 1; }

	if (syscall(__NR_seccomp, SECCOMP_GET_NOTIF_SIZES, 0, &sizes) < 0) { perror("SECCOMP_GET_NOTIF_SIZES"); return 1; }
	req = calloc(1, sizes.seccomp_notif);
	resp = calloc(1, sizes.seccomp_notif_resp);

	epfd = epoll_create1(EPOLL_CLOEXEC);
	if (epfd < 0) { perror("epoll_create1"); return 1; }
	struct epoll_event ev = { .events = EPOLLIN, .data.ptr = NULL };
	epoll_ctl(epfd, EPOLL_CTL_ADD, listener, &ev);
	int cpidfd = (int)syscall(__NR_pidfd_open, child, 0);
	static int child_tag;
	if (cpidfd >= 0) {
		struct epoll_event cev = { .events = EPOLLIN, .data.ptr = &child_tag };
		epoll_ctl(epfd, EPOLL_CTL_ADD, cpidfd, &cev);
	}
	signal(SIGPIPE, SIG_IGN);
	signal(SIGUSR1, on_sigusr1);
	signal(SIGUSR2, on_sigusr2);
	signal(SIGTERM, on_sigterm);
	static int log_tag, ctl_tag, kmsg_tag, txn_tags[NTXN];
	if (selinuxfs_path) {
		setup_selinux_txn(selinuxfs_path);
		for (int k = 0; k < NTXN; k++) {
			if (txn_master[k] < 0) continue;
			struct epoll_event tev = { .events = EPOLLIN, .data.ptr = &txn_tags[k] };
			epoll_ctl(epfd, EPOLL_CTL_ADD, txn_master[k], &tev);
		}
	}
	if (kmsg_path && (kmsg_fd = open_kmsg_fifo(kmsg_path)) >= 0) {
		struct epoll_event kev = { .events = EPOLLIN, .data.ptr = &kmsg_tag };
		epoll_ctl(epfd, EPOLL_CTL_ADD, kmsg_fd, &kev);
	}
	if (control_path) {
		struct sockaddr_un a = { .sun_family = AF_UNIX };
		if (strlen(control_path) < sizeof a.sun_path) {
			strcpy(a.sun_path, control_path);
			unlink(control_path);
			ctl_listen = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
			if (ctl_listen < 0 || bind(ctl_listen, (struct sockaddr *)&a, sizeof a) < 0 || listen(ctl_listen, 4) < 0) {
				LOG("control socket %s: %s", control_path, strerror(errno));
			} else {
				struct epoll_event cev = { .events = EPOLLIN, .data.ptr = &ctl_tag };
				epoll_ctl(epfd, EPOLL_CTL_ADD, ctl_listen, &cev);
			}
		}
	}
	if (logpath && (logfd = open_log_socket(logpath)) >= 0) {
		struct epoll_event lev = { .events = EPOLLIN, .data.ptr = &log_tag };
		epoll_ctl(epfd, EPOLL_CTL_ADD, logfd, &lev);
	}

	for (;;) {
		struct epoll_event evs[32];
		int n = epoll_wait(epfd, evs, 32, -1);
		if (shot_requested) fb_write_shot();
		if (dump_requested) binder_dump();
		if (n < 0) {
			if (errno == EINTR) continue;
			perror("epoll_wait");
			break;
		}
		for (int k = 0; k < n; k++) {
			void *tag = evs[k].data.ptr;
			if (tag == NULL) {
				if (evs[k].events & (EPOLLHUP | EPOLLERR)) {
					LOG("all guest processes exited");
					goto out;
				}
				memset(req, 0, sizes.seccomp_notif);
				if (ioctl(listener, SECCOMP_IOCTL_NOTIF_RECV, req) < 0) {
					if (errno != ENOENT && errno != EINTR) LOG("NOTIF_RECV: %s", strerror(errno));
					continue;
				}
				if (req->data.nr == __NR_ioctl) {
					handle_ioctl();
					for (struct proc *pp = procs; pp; pp = pp->next) poll_update(pp);
				}
				else if (req->data.nr == __NR_socket || req->data.nr == __NR_bind || req->data.nr == __NR_connect ||
				         req->data.nr == __NR_getsockname || req->data.nr == __NR_setsockopt ||
				         req->data.nr == __NR_sendto || req->data.nr == __NR_sendmsg ||
				         req->data.nr == __NR_write || req->data.nr == __NR_writev)
					handle_netlink_call();
				else if (req->data.nr == __NR_statfs) handle_statfs();
				else if (req->data.nr == __NR_timerfd_create) handle_timerfd_create();
				else if (req->data.nr == __NR_prlimit64 || req->data.nr == __NR_setrlimit) handle_prlimit();
				else if (req->data.nr == __NR_uname) handle_uname();
				else if (req->data.nr == __NR_bpf) handle_bpf();
				else if (req->data.nr == __NR_tgkill || req->data.nr == __NR_rt_tgsigqueueinfo) handle_abort();
				else if (req->data.nr == __NR_sched_setscheduler || req->data.nr == __NR_sched_setattr) handle_sched();
				else if (req->data.nr >= __NR_getxattr && req->data.nr <= __NR_fgetxattr) {
					if (status_field((pid_t)req->pid, "Tgid:") == tracer_pid) respond_continue(req->id);
					else handle_getxattr();
				}
				else if (req->data.nr >= __NR_setxattr && req->data.nr <= __NR_fsetxattr) {
					/* proot stores guest file ownership in xattrs (patch 0101); the guest's
					 * own label writes report success without running. */
					if (status_field((pid_t)req->pid, "Tgid:") == tracer_pid) respond_continue(req->id);
					else handle_setxattr();
				}
				else handle_cred();
			} else if (tag == &ctl_tag) {
				int c = accept4(ctl_listen, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
				int slot = -1;
				for (int j = 0; j < MAXCLIENTS; j++) if (ctl_clients[j] < 0) { slot = j; break; }
				if (c >= 0 && slot >= 0) {
					ctl_clients[slot] = c;
					struct epoll_event cev = { .events = EPOLLIN, .data.ptr = &ctl_clients[slot] };
					epoll_ctl(epfd, EPOLL_CTL_ADD, c, &cev);
					ctl_send_fb_info(c);
				} else if (c >= 0) {
					close(c);
				}
			} else if (tag >= (void *)&ctl_clients[0] && tag < (void *)&ctl_clients[MAXCLIENTS]) {
				ctl_read((int)((int *)tag - ctl_clients));
			} else if (tag >= (void *)&txn_tags[0] && tag < (void *)&txn_tags[NTXN]) {
				handle_selinux_txn((int)((int *)tag - txn_tags));
			} else if (tag == &kmsg_tag) {
				handle_kmsg();
			} else if (tag == &log_tag) {
				handle_log();
			} else if (tag == &child_tag) {
				int status;
				waitpid(child, &status, 0);
				LOG("command exited with status %d", WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status));
				epoll_ctl(epfd, EPOLL_CTL_DEL, cpidfd, NULL);
				close(cpidfd);
				cpidfd = -1;
			} else if (evs[k].data.u64 & TAG_BINDER_HUP) {
				proc_hangup((struct proc *)(uintptr_t)(evs[k].data.u64 & ~TAG_BINDER_HUP));
			} else if (evs[k].data.u64 & TAG_CRED) {
				cred_release((struct cred *)(uintptr_t)(evs[k].data.u64 & ~TAG_CRED));
			} else {
				proc_release((struct proc *)tag);
			}
		}
	}
out:
	return 0;
}
