/* android.hardware.graphics.allocator-service.gd: GuestDroid's IAllocator (AIDL, version 2) for
 * Android 17 guests, whose libui allocates only through gralloc 4 or 5 and whose own allocators
 * need the emulator's GPU. Buffers are memfds (gd_buffer.h); the mapper is mapper.gd.so.
 * Written against libbinder_ndk without generated AIDL code: the parcels follow the NDK backend
 * (parcelables: a non-null marker, then their size and fields).
 *
 * With the phone's GPU driver in the guest (HostGpu.java), buffers come from the phone's allocator
 * through the host app's buffer service (/dev/gdgralloc, gd_hostbuf.h), and the mapper is the
 * phone's, named in /vendor/etc/gd-hostgpu-mapper. */

#include <dlfcn.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>

#include <android/binder_ibinder.h>
#include <android/binder_parcel.h>
#include <android/binder_status.h>
#include <android/log.h>

#include "gd_buffer.h"
#include "gd_hostbuf.h"

#define TAG "gd-allocator"
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)

static const char kDescriptor[] = "android.hardware.graphics.allocator.IAllocator";
static const char kInstance[] = "android.hardware.graphics.allocator.IAllocator/default";
static const char kHash[] = "9499fec09c544e9de5be3c87125721600f8ade66"; /* frozen version 2 */
enum { VERSION = 2 };
enum { ALLOCATE = 1, ALLOCATE2 = 2, IS_SUPPORTED = 3, GET_IMAPPER_SUFFIX = 4,
       GET_INTERFACE_HASH = 16777214, GET_INTERFACE_VERSION = 16777215 };
enum { BAD_DESCRIPTOR = 0, NO_RESOURCES = 1, UNSUPPORTED = 2 }; /* AllocationError */

struct desc {
	char name[128];
	int32_t width, height, layers, format;
	int64_t usage, reserved;
};

static bool name_alloc(void *data, int32_t length, int8_t **out) {
	struct desc *d = data;
	if (length < 0 || length > (int32_t)sizeof d->name) return false;
	*out = (int8_t *)d->name;
	return true;
}

/* BufferDescriptorInfo: name (byte[128]), width, height, layerCount, format, usage,
 * reservedSize, additionalOptions (skipped). */
static binder_status_t read_desc(const AParcel *in, struct desc *d) {
	int32_t present, size;
	memset(d, 0, sizeof *d);
	if (AParcel_readInt32(in, &present) != STATUS_OK || !present) return STATUS_BAD_VALUE;
	int32_t start = AParcel_getDataPosition(in);
	if (AParcel_readInt32(in, &size) != STATUS_OK || size < 4) return STATUS_BAD_VALUE;
	binder_status_t st = AParcel_readByteArray(in, d, name_alloc);
	if (st == STATUS_OK) st = AParcel_readInt32(in, &d->width);
	if (st == STATUS_OK) st = AParcel_readInt32(in, &d->height);
	if (st == STATUS_OK) st = AParcel_readInt32(in, &d->layers);
	if (st == STATUS_OK) st = AParcel_readInt32(in, &d->format);
	if (st == STATUS_OK) st = AParcel_readInt64(in, &d->usage);
	if (st == STATUS_OK) st = AParcel_readInt64(in, &d->reserved);
	if (st != STATUS_OK) return st;
	d->name[sizeof d->name - 1] = 0;
	return AParcel_setDataPosition(in, start + size);
}

/* Layout: stride (pixels; bytes for BLOB) and size of the pixels, or -1. */
static int layout(const struct desc *d, uint32_t *stride, size_t *size) {
	if (d->width <= 0 || d->height <= 0) return -1;
	size_t w = (size_t)d->width, h = (size_t)d->height, layers = d->layers > 0 ? (size_t)d->layers : 1, s;
	int bpp = gd_format_bpp(d->format);
	if (bpp) {
		*stride = (uint32_t)w; /* hwcomposer.gd copies rows of width * 4 bytes */
		s = w * h * (size_t)bpp;
	} else if (gd_format_yuv(d->format)) {
		size_t st = (w + 15) & ~(size_t)15;
		*stride = (uint32_t)st;
		if (d->format == 0x32315659) s = st * h + 2 * (((st / 2 + 15) & ~(size_t)15) * (h / 2)); /* YV12 */
		else if (d->format == 0x36) s = st * 2 * h * 3 / 2;                                     /* P010 */
		else s = st * h * 3 / 2;
	} else {
		return -1;
	}
	s = (s * layers + 4095) & ~(size_t)4095;
	if (s > 0x7fff0000) return -1;
	*size = s;
	return 0;
}

static atomic_uint_fast64_t next_id;

/* One buffer: a memfd with the pixels and the metadata page. Returns its descriptor. */
static int allocate_one(const struct desc *d, uint32_t stride, size_t size) {
	int fd = (int)syscall(__NR_memfd_create, "gralloc-gd", MFD_CLOEXEC);
	if (fd < 0) return -1;
	if (ftruncate(fd, (off_t)(size + GD_META_SIZE)) < 0) { close(fd); return -1; }
	struct gd_meta *m = mmap(NULL, GD_META_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)size);
	if (m == MAP_FAILED) { close(fd); return -1; }
	memset(m, 0, sizeof *m);
	m->magic = GD_META_MAGIC;
	m->buffer_id = ((uint64_t)getpid() << 32) | (atomic_fetch_add(&next_id, 1) + 1);
	memcpy(m->name, d->name, sizeof m->name);
	m->width = (uint32_t)d->width;
	m->height = (uint32_t)d->height;
	m->layer_count = d->layers > 0 ? (uint32_t)d->layers : 1;
	m->stride = stride;
	m->format = d->format;
	m->usage = (uint64_t)d->usage;
	m->alloc_size = size;
	munmap(m, GD_META_SIZE);
	return fd;
}

static void write_size(AParcel *out, int32_t start) {
	int32_t end = AParcel_getDataPosition(out);
	AParcel_setDataPosition(out, start);
	AParcel_writeInt32(out, end - start);
	AParcel_setDataPosition(out, end);
}

static binder_status_t write_error(AParcel *out, int32_t error) {
	AStatus *st = AStatus_fromServiceSpecificError(error);
	binder_status_t r = AParcel_writeStatusHeader(out, st);
	AStatus_delete(st);
	return r;
}

static binder_status_t write_ok(AParcel *out) {
	AStatus *st = AStatus_newOk();
	binder_status_t r = AParcel_writeStatusHeader(out, st);
	AStatus_delete(st);
	return r;
}

/* ---- buffers from the host (gd_hostbuf.h) ---- */

static int host_fd = -1;           /* connection to the host's buffer service, or -1 */
static char host_mapper[32];       /* the phone's mapper suffix */
static pthread_mutex_t host_lock = PTHREAD_MUTEX_INITIALIZER;

struct host_buffer {
	struct gd_hostbuf_reply r;
	int fds[GD_HOSTBUF_MAX_FDS];
	int ints[GD_HOSTBUF_MAX_INTS];
};

static bool host_open(void) {
	FILE *f = fopen("/vendor/etc/gd-hostgpu-mapper", "re");
	if (!f) return false;
	bool ok = fgets(host_mapper, sizeof host_mapper, f) != NULL;
	fclose(f);
	host_mapper[strcspn(host_mapper, "\n")] = 0;
	if (!ok || !host_mapper[0]) return false;
	int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	struct sockaddr_un a = { .sun_family = AF_UNIX, .sun_path = "/dev/gdgralloc" };
	if (s < 0 || connect(s, (struct sockaddr *)&a, sizeof a) < 0) {
		LOGE("/dev/gdgralloc: %s", strerror(errno));
		if (s >= 0) close(s);
		return false;
	}
	host_fd = s;
	return true;
}

/* One reply: the header with its descriptors, then the ints. */
static int host_recv(struct host_buffer *b) {
	char ctl[CMSG_SPACE(GD_HOSTBUF_MAX_FDS * sizeof(int))];
	struct iovec iov = { &b->r, sizeof b->r };
	struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = ctl, .msg_controllen = sizeof ctl };
	if (recvmsg(host_fd, &m, MSG_WAITALL | MSG_CMSG_CLOEXEC) != sizeof b->r) return -1;
	int nfds = 0;
	for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c)) {
		if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
		nfds = (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
		if (nfds > GD_HOSTBUF_MAX_FDS) nfds = GD_HOSTBUF_MAX_FDS;
		memcpy(b->fds, CMSG_DATA(c), (size_t)nfds * sizeof(int));
	}
	if (b->r.num_fds != (uint32_t)nfds || b->r.num_ints > GD_HOSTBUF_MAX_INTS) {
		for (int i = 0; i < nfds; i++) close(b->fds[i]);
		return -1;
	}
	if (b->r.num_ints &&
	    recv(host_fd, b->ints, b->r.num_ints * sizeof(int), MSG_WAITALL) != (ssize_t)(b->r.num_ints * sizeof(int))) {
		for (int i = 0; i < nfds; i++) close(b->fds[i]);
		return -1;
	}
	return 0;
}

static bool host_send(uint32_t op, const struct desc *d, uint32_t count) {
	struct gd_hostbuf_req q = { .magic = GD_HOSTBUF_MAGIC, .op = op, .width = (uint32_t)d->width,
	                            .height = (uint32_t)d->height, .layers = d->layers > 0 ? (uint32_t)d->layers : 1,
	                            .format = (uint32_t)d->format, .usage = (uint64_t)d->usage, .count = count };
	return send(host_fd, &q, sizeof q, MSG_NOSIGNAL) == sizeof q;
}

static bool host_supported(const struct desc *d) {
	struct host_buffer b;
	pthread_mutex_lock(&host_lock);
	bool ok = host_send(GD_HOSTBUF_SUPPORTED, d, 0) && host_recv(&b) == 0 && b.r.status == 1;
	pthread_mutex_unlock(&host_lock);
	return ok;
}

static binder_status_t host_allocate2(const struct desc *d, int32_t count, AParcel *out) {
	struct host_buffer *bufs = calloc((size_t)(count > 0 ? count : 1), sizeof *bufs);
	if (!bufs) return write_error(out, NO_RESOURCES);
	int got = 0, err = 0;
	pthread_mutex_lock(&host_lock);
	if (!host_send(GD_HOSTBUF_ALLOCATE, d, (uint32_t)count)) err = 1;
	for (; !err && got < count; got++) {
		if (host_recv(&bufs[got]) < 0) { err = 1; break; }
		if (bufs[got].r.status != 0) {
			/* The host answers each buffer; the rest still arrive. */
			err = 2;
			for (int k = got + 1; k < count; k++) {
				struct host_buffer x;
				if (host_recv(&x) < 0) break;
				for (uint32_t i = 0; i < x.r.num_fds; i++) close(x.fds[i]);
			}
			break;
		}
	}
	pthread_mutex_unlock(&host_lock);
	if (err) {
		LOGE("host buffer %dx%d format %#x usage %#llx (%s): %s", d->width, d->height, d->format,
		     (unsigned long long)d->usage, d->name, err == 1 ? "no reply" : "not allocated");
		for (int i = 0; i < got; i++)
			for (uint32_t k = 0; k < bufs[i].r.num_fds; k++) close(bufs[i].fds[k]);
		free(bufs);
		return write_error(out, err == 1 ? NO_RESOURCES : UNSUPPORTED);
	}
	write_ok(out);
	/* AllocationResult { int stride; NativeHandle[] buffers; } */
	AParcel_writeInt32(out, 1);
	int32_t start = AParcel_getDataPosition(out);
	AParcel_writeInt32(out, 0);
	AParcel_writeInt32(out, (int32_t)bufs[0].r.stride);
	AParcel_writeInt32(out, count);
	for (int i = 0; i < count; i++) {
		/* NativeHandle { ParcelFileDescriptor[] fds; int[] ints; } */
		AParcel_writeInt32(out, 1);
		int32_t hstart = AParcel_getDataPosition(out);
		AParcel_writeInt32(out, 0);
		AParcel_writeInt32(out, (int32_t)bufs[i].r.num_fds);
		for (uint32_t k = 0; k < bufs[i].r.num_fds; k++) {
			AParcel_writeParcelFileDescriptor(out, bufs[i].fds[k]); /* duplicated into the parcel */
			close(bufs[i].fds[k]);
		}
		AParcel_writeInt32Array(out, bufs[i].ints, (int32_t)bufs[i].r.num_ints);
		write_size(out, hstart);
	}
	write_size(out, start);
	free(bufs);
	return STATUS_OK;
}

static binder_status_t allocate2(const AParcel *in, AParcel *out) {
	struct desc d;
	int32_t count;
	if (read_desc(in, &d) != STATUS_OK || AParcel_readInt32(in, &count) != STATUS_OK || count < 0 || count > 64)
		return write_error(out, BAD_DESCRIPTOR);
	if (host_fd >= 0) return host_allocate2(&d, count, out);
	uint32_t stride;
	size_t size;
	if (layout(&d, &stride, &size) < 0) {
		LOGE("unsupported buffer %dx%d format %#x usage %#llx (%s)", d.width, d.height, d.format,
		     (unsigned long long)d.usage, d.name);
		return write_error(out, UNSUPPORTED);
	}
	int fds[64];
	for (int i = 0; i < count; i++) {
		fds[i] = allocate_one(&d, stride, size);
		if (fds[i] < 0) {
			LOGE("allocating %zu bytes: %s", size, strerror(errno));
			while (i-- > 0) close(fds[i]);
			return write_error(out, NO_RESOURCES);
		}
	}
	write_ok(out);
	/* AllocationResult { int stride; NativeHandle[] buffers; } */
	AParcel_writeInt32(out, 1);
	int32_t start = AParcel_getDataPosition(out);
	AParcel_writeInt32(out, 0);
	AParcel_writeInt32(out, (int32_t)stride);
	AParcel_writeInt32(out, count);
	for (int i = 0; i < count; i++) {
		/* NativeHandle { ParcelFileDescriptor[] fds; int[] ints; }: the ints of a gd_handle */
		struct gd_handle h = { .version = 3 * (int)sizeof(int) /* sizeof(native_handle_t) */, .numFds = 1, .numInts = GD_HANDLE_NUM_INTS,
		                       .fd = fds[i], .magic = GD_HANDLE_MAGIC, .size = (int)size };
		AParcel_writeInt32(out, 1);
		int32_t hstart = AParcel_getDataPosition(out);
		AParcel_writeInt32(out, 0);
		AParcel_writeInt32(out, 1);
		AParcel_writeParcelFileDescriptor(out, fds[i]); /* duplicated into the parcel */
		AParcel_writeInt32Array(out, &h.magic, GD_HANDLE_NUM_INTS);
		write_size(out, hstart);
		close(fds[i]);
	}
	write_size(out, start);
	return STATUS_OK;
}

static binder_status_t on_transact(AIBinder *binder, transaction_code_t code, const AParcel *in, AParcel *out) {
	switch (code) {
	case ALLOCATE: { /* version 1, with a mapper 4 descriptor */
		AStatus *st = AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION);
		AParcel_writeStatusHeader(out, st);
		AStatus_delete(st);
		return STATUS_OK;
	}
	case ALLOCATE2:
		return allocate2(in, out);
	case IS_SUPPORTED: {
		struct desc d;
		uint32_t stride;
		size_t size;
		bool ok = read_desc(in, &d) == STATUS_OK &&
		          (host_fd >= 0 ? host_supported(&d) : layout(&d, &stride, &size) == 0);
		write_ok(out);
		return AParcel_writeBool(out, ok);
	}
	case GET_IMAPPER_SUFFIX:
		write_ok(out);
		if (host_fd >= 0) return AParcel_writeString(out, host_mapper, (int32_t)strlen(host_mapper));
		return AParcel_writeString(out, "gd", 2);
	case GET_INTERFACE_VERSION:
		write_ok(out);
		return AParcel_writeInt32(out, VERSION);
	case GET_INTERFACE_HASH:
		write_ok(out);
		return AParcel_writeString(out, kHash, (int32_t)strlen(kHash));
	default:
		return STATUS_UNKNOWN_TRANSACTION;
	}
}

static void *on_create(void *args) { return args; }
static void on_destroy(void *data) { (void)data; }

int main(void) {
	/* Platform (LL-NDK) functions of libbinder_ndk that the NDK does not declare. */
	void *lib = dlopen("libbinder_ndk.so", RTLD_NOW);
	binder_exception_t (*add_service)(AIBinder *, const char *) = lib ? dlsym(lib, "AServiceManager_addService") : NULL;
	void (*mark_vintf)(AIBinder *) = lib ? dlsym(lib, "AIBinder_markVintfStability") : NULL;
	bool (*set_threads)(uint32_t) = lib ? dlsym(lib, "ABinderProcess_setThreadPoolMaxThreadCount") : NULL;
	void (*start_pool)(void) = lib ? dlsym(lib, "ABinderProcess_startThreadPool") : NULL;
	void (*join_pool)(void) = lib ? dlsym(lib, "ABinderProcess_joinThreadPool") : NULL;
	if (!add_service || !mark_vintf || !set_threads || !start_pool || !join_pool) {
		LOGE("libbinder_ndk: %s", dlerror());
		return 1;
	}
	if (host_open()) LOGI("buffers from the host; mapper %s", host_mapper);
	AIBinder_Class *cls = AIBinder_Class_define(kDescriptor, on_create, on_destroy, on_transact);
	AIBinder *binder = AIBinder_new(cls, NULL);
	mark_vintf(binder);
	set_threads(4);
	binder_exception_t ex = add_service(binder, kInstance);
	if (ex != EX_NONE) {
		LOGE("registering %s: exception %d", kInstance, ex);
		return 1;
	}
	LOGI("registered %s", kInstance);
	start_pool();
	join_pool();
	return 0;
}
