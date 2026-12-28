/*
 * Minimal binder service for gdstub: registers NAME with the service manager and answers every
 * transaction with an AIDL reply of "no exception" followed by a fixed int32 (the result of
 * boolean and int methods, ignored by void methods; an empty string or array otherwise).
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <linux/android/binder.h>

#include "binder_stub.h"
#include "gdlog.h"

#define MAP_SIZE (128 * 1024)
#define PING_TRANSACTION 0x5f504e47      /* '_PNG' */
#define INTERFACE_TRANSACTION 0x5f4e5446 /* '_NTF' */
#define ADD_SERVICE_TRANSACTION 3

void put32(struct parcel *p, uint32_t v) {
	if (p->len + 4 > sizeof p->data) return;
	memcpy(p->data + p->len, &v, 4);
	p->len += 4;
}

void put64(struct parcel *p, uint64_t v) {
	put32(p, (uint32_t)v);
	put32(p, (uint32_t)(v >> 32));
}

/* String16, as Parcel::writeString16 (Latin-1 input). */
void put_string16(struct parcel *p, const char *s) {
	size_t n = strlen(s);
	if (p->len + 4 + (n + 1) * 2 + 3 > sizeof p->data) return;
	put32(p, (uint32_t)n);
	for (size_t i = 0; i <= n; i++) {
		uint16_t c = (uint8_t)s[i];
		memcpy(p->data + p->len, &c, 2);
		p->len += 2;
	}
	p->len = (p->len + 3) & ~(size_t)3;
}

static void put_binder(struct parcel *p, uintptr_t ptr) {
	struct flat_binder_object o = { 0 };
	o.hdr.type = BINDER_TYPE_BINDER;
	o.flags = 0x7f | FLAT_BINDER_FLAG_ACCEPTS_FDS;
	o.binder = ptr;
	o.cookie = ptr;
	p->offs[p->noffs++] = p->len;
	memcpy(p->data + p->len, &o, sizeof o);
	p->len += sizeof o;
}

/* A binder object of this process in a reply: an interface a method returns (svc need not be
 * registered), with the stability level a system process's libbinder writes after it. */
void put_service(struct parcel *p, const struct stub_service *svc) {
	int api = api_level();
	put_binder(p, (uintptr_t)svc);
	if (api == 31 || api == 32) put32(p, 0x0c000001);
	else if (api >= 30) put32(p, 0x0c);
}

const struct binder_transaction_data *binder_stub_txn;
static int stub_fd = -1;

static int write_read(int fd, void *w, size_t wlen, void *r, size_t rlen, size_t *got) {
	struct binder_write_read bwr = {
		.write_size = wlen, .write_buffer = (uintptr_t)w,
		.read_size = rlen, .read_buffer = (uintptr_t)r,
	};
	int ret;
	do ret = ioctl(fd, BINDER_WRITE_READ, &bwr); while (ret < 0 && errno == EINTR);
	if (got) *got = bwr.read_consumed;
	return ret;
}

struct cmd_txn {
	uint32_t cmd;
	struct binder_transaction_data tr;
} __attribute__((packed));

static void send_reply(int fd, uint64_t buffer, const struct parcel *p) {
	struct {
		uint32_t free_cmd;
		binder_uintptr_t buffer;
		uint32_t reply_cmd;
		struct binder_transaction_data tr;
	} __attribute__((packed)) w;
	memset(&w, 0, sizeof w);
	w.free_cmd = BC_FREE_BUFFER;
	w.buffer = buffer;
	w.reply_cmd = BC_REPLY;
	w.tr.data_size = p->len;
	w.tr.offsets_size = p->noffs * sizeof(binder_size_t);
	w.tr.data.ptr.buffer = (uintptr_t)p->data;
	w.tr.data.ptr.offsets = (uintptr_t)p->offs;
	write_read(fd, &w, sizeof w, NULL, 0, NULL);
}


/* The guest's API level, from /system/build.prop (25 if unknown). */
int api_level(void) {
	FILE *f = fopen("/system/build.prop", "re");
	int api = 25;
	char line[256];
	while (f && fgets(line, sizeof line, f))
		if (!strncmp(line, "ro.build.version.sdk=", 21)) { api = atoi(line + 21); break; }
	if (f) fclose(f);
	return api;
}

void put_token(struct parcel *p, const char *iface) {
	int api = api_level();
	put32(p, 0);
	if (api >= 29) put32(p, 0xffffffff);
	if (api >= 30) put32(p, 0x53595354);
	put_string16(p, iface);
}

void binder_stub_acquire(uint32_t handle) {
	struct { uint32_t c1, h1, c2, h2; } __attribute__((packed)) w = { BC_INCREFS, handle, BC_ACQUIRE, handle };
	write_read(stub_fd, &w, sizeof w, NULL, 0, NULL);
}

void binder_stub_oneway(uint32_t handle, uint32_t code, const struct parcel *p) {
	struct cmd_txn t;
	memset(&t, 0, sizeof t);
	t.cmd = BC_TRANSACTION;
	t.tr.target.handle = handle;
	t.tr.code = code;
	t.tr.flags = TF_ONE_WAY;
	t.tr.data_size = p->len;
	t.tr.offsets_size = p->noffs * sizeof(binder_size_t);
	t.tr.data.ptr.buffer = (uintptr_t)p->data;
	t.tr.data.ptr.offsets = (uintptr_t)p->offs;
	write_read(stub_fd, &t, sizeof t, NULL, 0, NULL);
}

/* addService(name, binder, allowIsolated=false, dumpPriority=0) on handle 0, retried until the
 * service manager runs and accepts it. */
static int add_service(int fd, const struct stub_service *s) {
	const char *name = s->name;
	uint8_t rbuf[4096];
	struct parcel p = { .len = 0 };
	/* Interface token: strict mode policy; work source (Android 10 and later); header
	 * 'SYST' (Android 11 and later); interface name. */
	int api = api_level();
	put32(&p, 0);
	if (api >= 29) put32(&p, 0xffffffff);
	if (api >= 30) put32(&p, 0x53595354);
	put_string16(&p, "android.os.IServiceManager");
	put_string16(&p, name);
	put_binder(&p, (uintptr_t)s);
	/* Binder stability (Android 11 and later), SYSTEM: the level alone, except in Android 12's
	 * wire format (version 1 in the low byte, the level in the high one). */
	if (api == 31 || api == 32) put32(&p, 0x0c000001);
	else if (api >= 30) put32(&p, 0x0c);
	put32(&p, 0); /* allowIsolated */
	if (api >= 28) put32(&p, 8); /* dumpPriority: DUMP_FLAG_PRIORITY_DEFAULT */
	struct cmd_txn t;
	memset(&t, 0, sizeof t);
	t.cmd = BC_TRANSACTION;
	t.tr.target.handle = 0;
	/* Android 16 added getService2 and checkService2 before addService. */
	t.tr.code = api >= 36 ? ADD_SERVICE_TRANSACTION + 2 : ADD_SERVICE_TRANSACTION;
	t.tr.data_size = p.len;
	t.tr.offsets_size = p.noffs * sizeof(binder_size_t);
	t.tr.data.ptr.buffer = (uintptr_t)p.data;
	t.tr.data.ptr.offsets = (uintptr_t)p.offs;
	/* Retry until the service manager has become the context manager and accepts it. */
	for (int attempt = 0;; attempt++) {
		uint32_t result = 0, why = 0;
		write_read(fd, &t, sizeof t, NULL, 0, NULL);
		while (!result) {
			size_t got = 0;
			if (write_read(fd, NULL, 0, rbuf, sizeof rbuf, &got) < 0) return -1;
			for (size_t pos = 0; pos + 4 <= got;) {
				uint32_t cmd;
				memcpy(&cmd, rbuf + pos, 4);
				pos += 4;
				if (cmd == BR_REPLY) {
					struct binder_transaction_data tr;
					memcpy(&tr, rbuf + pos, sizeof tr);
					int32_t status = 0;
					if (tr.data_size >= 4) memcpy(&status, (void *)(uintptr_t)tr.data.ptr.buffer, 4);
					struct { uint32_t c; binder_uintptr_t b; } __attribute__((packed)) f = { BC_FREE_BUFFER, tr.data.ptr.buffer };
					write_read(fd, &f, sizeof f, NULL, 0, NULL);
					result = status == 0 ? 1 : 2;
					why = (uint32_t)status;
				} else if (cmd == BR_DEAD_REPLY || cmd == BR_FAILED_REPLY) {
					result = 2;
					why = cmd;
				} else if (cmd == BR_INCREFS || cmd == BR_ACQUIRE) {
					struct { uint32_t c; struct binder_ptr_cookie pc; } __attribute__((packed)) d;
					d.c = cmd == BR_INCREFS ? BC_INCREFS_DONE : BC_ACQUIRE_DONE;
					memcpy(&d.pc, rbuf + pos, sizeof d.pc);
					write_read(fd, &d, sizeof d, NULL, 0, NULL);
				}
				pos += _IOC_SIZE(cmd);
			}
		}
		if (result == 1) break;
		if (attempt % 30 == 0) gdlog(GDLOG_WARN, prog_tag, "addService(%s) refused (%#x); retrying", name, why);
		sleep(1);
	}
	gdlog(GDLOG_INFO, prog_tag, "binder service %s registered", name);
	return 0;
}

int binder_stub_serve(const struct stub_service *svc, int nsvc) {
#define FAIL(what) do { gdlog(GDLOG_ERROR, prog_tag, "%s: %s", what, strerror(errno)); return -1; } while (0)
	int fd = open("/dev/binder", O_RDWR | O_CLOEXEC);
	if (fd < 0) FAIL("open /dev/binder");
	stub_fd = fd;
	struct binder_version v;
	if (ioctl(fd, BINDER_VERSION, &v) < 0) FAIL("BINDER_VERSION");
	uint32_t maxt = 0;
	ioctl(fd, BINDER_SET_MAX_THREADS, &maxt);
	if (mmap(NULL, MAP_SIZE, PROT_READ, MAP_PRIVATE, fd, 0) == MAP_FAILED) FAIL("mmap");

	for (int k = 0; k < nsvc; k++)
		if (svc[k].name && add_service(fd, &svc[k]) < 0) FAIL("addService");
	uint8_t rbuf[4096];
	uint32_t enter = BC_ENTER_LOOPER;
	write_read(fd, &enter, sizeof enter, NULL, 0, NULL);

	for (;;) {
		size_t got = 0;
		if (write_read(fd, NULL, 0, rbuf, sizeof rbuf, &got) < 0) FAIL("BINDER_WRITE_READ");
		size_t pos = 0;
		while (pos + 4 <= got) {
			uint32_t cmd;
			memcpy(&cmd, rbuf + pos, 4);
			pos += 4;
			size_t len = _IOC_SIZE(cmd);
			uint8_t *a = rbuf + pos;
			pos += len;
			switch (cmd) {
			case BR_TRANSACTION: {
				struct binder_transaction_data tr;
				memcpy(&tr, a, sizeof tr);
				static struct parcel r;
				memset(&r, 0, sizeof r);
				const struct stub_service *t = &svc[0];
				binder_stub_txn = &tr;
				for (int k = 0; k < nsvc; k++)
					if (tr.target.ptr == (uintptr_t)&svc[k]) t = &svc[k];
				if (t->reply && tr.code != INTERFACE_TRANSACTION && tr.code != PING_TRANSACTION
				    && t->reply(tr.code, (const uint8_t *)(uintptr_t)tr.data.ptr.buffer, tr.data_size, &r)) {
					/* answered by the service */
				} else if (tr.code == INTERFACE_TRANSACTION) {
					put_string16(&r, t->interface);
				} else if (tr.code != PING_TRANSACTION) {
					put32(&r, 0); /* no exception */
					put32(&r, (uint32_t)t->value);
				}
				if (tr.flags & TF_ONE_WAY) {
					struct { uint32_t c; binder_uintptr_t b; } __attribute__((packed)) f = { BC_FREE_BUFFER, tr.data.ptr.buffer };
					write_read(fd, &f, sizeof f, NULL, 0, NULL);
				} else {
					send_reply(fd, tr.data.ptr.buffer, &r);
				}
				break;
			}
			case BR_REPLY: {
				struct binder_transaction_data tr;
				memcpy(&tr, a, sizeof tr);
				struct { uint32_t c; binder_uintptr_t b; } __attribute__((packed)) f = { BC_FREE_BUFFER, tr.data.ptr.buffer };
				write_read(fd, &f, sizeof f, NULL, 0, NULL);
				break;
			}
			case BR_INCREFS:
			case BR_ACQUIRE: {
				struct { uint32_t c; struct binder_ptr_cookie pc; } __attribute__((packed)) d;
				d.c = cmd == BR_INCREFS ? BC_INCREFS_DONE : BC_ACQUIRE_DONE;
				memcpy(&d.pc, a, sizeof d.pc);
				write_read(fd, &d, sizeof d, NULL, 0, NULL);
				break;
			}
			default:
				break;
			}
		}
	}
}
