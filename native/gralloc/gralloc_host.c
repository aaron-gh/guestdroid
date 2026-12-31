/*
 * gralloc.gdhost.so: the gralloc 0 module (ro.hardware.gralloc=gdhost) when the guest's buffers
 * come from the phone's allocator (HostGpu.java). It serves libui directly (Android 7 to 7.1)
 * and the gralloc 2.0 allocator and mapper (Android 8 to 16; Android 17: the composer service's
 * mapper). Its allocation device asks the host app's buffer service (/dev/gdgralloc,
 * gd_hostbuf.h); registering, locking and unlocking go through the phone's mapper
 * (gd_hostmapper.h), so the vendor's buffer handle layout does not matter here. Its framebuffer
 * device (hwcomposer.gd's HWC1 device, Android 7 to 10) copies posted buffers into the emulated
 * /dev/graphics/fb0.
 */
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>

#include <fcntl.h>
#include <linux/fb.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#include <hardware/gralloc.h>
#include <hardware/fb.h>

#include "gd_hostbuf.h"
#include "gd_hostmapper.h"

/* ---- registered buffers: the guest's handle and the mapper's imported one ---- */

#define MAX_BUFFERS 1024

struct reg { buffer_handle_t h; gdm_buffer imported; };
static struct reg regs[MAX_BUFFERS];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static gdm_buffer imported_of(buffer_handle_t h) {
	pthread_mutex_lock(&lock);
	gdm_buffer b = NULL;
	for (int i = 0; i < MAX_BUFFERS; i++) if (regs[i].h == h) { b = regs[i].imported; break; }
	pthread_mutex_unlock(&lock);
	return b;
}

static int register_buffer(gralloc_module_t const *m, buffer_handle_t h) {
	const struct gdm_v5 *v5 = gdm_get();
	if (!h || !v5) return -EINVAL;
	gdm_buffer b = NULL;
	if (v5->importBuffer(h, &b) != 0 || !b) return -EINVAL;
	pthread_mutex_lock(&lock);
	int slot = -1;
	for (int i = 0; i < MAX_BUFFERS; i++) if (!regs[i].h) { slot = i; break; }
	if (slot >= 0) regs[slot] = (struct reg){ h, b };
	pthread_mutex_unlock(&lock);
	if (slot < 0) {
		v5->freeBuffer(b);
		return -ENOMEM;
	}
	return 0;
}

static int unregister_buffer(gralloc_module_t const *m, buffer_handle_t h) {
	gdm_buffer b = NULL;
	pthread_mutex_lock(&lock);
	for (int i = 0; i < MAX_BUFFERS; i++) {
		if (regs[i].h == h) {
			b = regs[i].imported;
			regs[i] = (struct reg){ 0 };
			break;
		}
	}
	pthread_mutex_unlock(&lock);
	if (b) gdm_get()->freeBuffer(b);
	return 0;
}

/* gralloc 0 usage to CPU usage of the mapper (read and write: four bits each). */
static uint64_t cpu_usage(int usage) {
	uint64_t u = (uint64_t)usage & 0xff;
	return u ? u : 0x33; /* some callers lock with only hardware bits */
}

static int lock_buffer(gralloc_module_t const *m, buffer_handle_t h, int usage, int l, int t, int w, int hh, void **vaddr) {
	gdm_buffer b = imported_of(h);
	if (!b) return -EINVAL;
	struct gdm_rect r = { l, t, l + w, t + hh };
	return gdm_get()->lock(b, cpu_usage(usage), r, -1, vaddr) == 0 ? 0 : -EINVAL;
}

static int lock_ycbcr(gralloc_module_t const *m, buffer_handle_t h, int usage, int l, int t, int w, int hh,
                      struct android_ycbcr *ycbcr) {
	gdm_buffer b = imported_of(h);
	if (!b) return -EINVAL;
	struct gdm_plane p[4];
	int n = gdm_planes(b, p, 4);
	if (n < 1) return -EINVAL;
	void *base;
	struct gdm_rect r = { l, t, l + w, t + hh };
	if (gdm_get()->lock(b, cpu_usage(usage), r, -1, &base) != 0) return -EINVAL;
	memset(ycbcr, 0, sizeof *ycbcr);
	for (int i = 0; i < n; i++) {
		uint8_t *a = (uint8_t *)base + p[i].offset;
		if (p[i].components & 1) { ycbcr->y = a; ycbcr->ystride = (size_t)p[i].stride; }
		if (p[i].components & 2) {
			ycbcr->cb = a + p[i].cb_offset_bits / 8;
			ycbcr->cstride = (size_t)p[i].stride;
			ycbcr->chroma_step = (size_t)(p[i].sample_bits / 8);
		}
		if (p[i].components & 4) {
			ycbcr->cr = a + p[i].cr_offset_bits / 8;
			ycbcr->cstride = (size_t)p[i].stride;
			ycbcr->chroma_step = (size_t)(p[i].sample_bits / 8);
		}
	}
	if (!ycbcr->y || !ycbcr->cb || !ycbcr->cr) {
		int fence = -1;
		gdm_get()->unlock(b, &fence);
		gdm_wait_fence(fence);
		return -EINVAL;
	}
	return 0;
}

static int unlock_buffer(gralloc_module_t const *m, buffer_handle_t h) {
	gdm_buffer b = imported_of(h);
	if (!b) return -EINVAL;
	int fence = -1;
	int r = gdm_get()->unlock(b, &fence);
	gdm_wait_fence(fence);
	return r == 0 ? 0 : -EINVAL;
}

/* ---- allocation: the host's buffer service ---- */

/* libcutils' native_handle_create and _delete (not in the NDK): one malloc'ed block. */
static native_handle_t *handle_create(int fds, int ints) {
	native_handle_t *h = malloc(sizeof(native_handle_t) + (size_t)(fds + ints) * sizeof(int));
	if (h) {
		h->version = (int)sizeof(native_handle_t);
		h->numFds = fds;
		h->numInts = ints;
	}
	return h;
}

static int host_fd = -1;
static pthread_mutex_t host_lock = PTHREAD_MUTEX_INITIALIZER;

static int host_connect(void) {
	if (host_fd >= 0) return 0;
	int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	struct sockaddr_un a = { .sun_family = AF_UNIX, .sun_path = "/dev/gdgralloc" };
	if (s < 0 || connect(s, (struct sockaddr *)&a, sizeof a) < 0) {
		if (s >= 0) close(s);
		return -errno;
	}
	host_fd = s;
	return 0;
}

static int host_alloc(int w, int h, int format, int usage, native_handle_t **out, int *stride) {
	struct gd_hostbuf_req q = { .magic = GD_HOSTBUF_MAGIC, .op = GD_HOSTBUF_ALLOCATE, .width = (uint32_t)w,
	                            .height = (uint32_t)h, .layers = 1, .format = (uint32_t)format,
	                            .usage = (uint64_t)(uint32_t)usage, .count = 1 };
	struct gd_hostbuf_reply r;
	int fds[GD_HOSTBUF_MAX_FDS], ints[GD_HOSTBUF_MAX_INTS], nfds = 0;
	char ctl[CMSG_SPACE(GD_HOSTBUF_MAX_FDS * sizeof(int))];
	struct iovec iov = { &r, sizeof r };
	struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = ctl, .msg_controllen = sizeof ctl };
	pthread_mutex_lock(&host_lock);
	int err = host_connect();
	if (!err && send(host_fd, &q, sizeof q, MSG_NOSIGNAL) != sizeof q) err = -EPIPE;
	if (!err && recvmsg(host_fd, &msg, MSG_WAITALL | MSG_CMSG_CLOEXEC) != sizeof r) err = -EPIPE;
	if (!err) {
		for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
			if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
			nfds = (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
			if (nfds > GD_HOSTBUF_MAX_FDS) nfds = GD_HOSTBUF_MAX_FDS;
			memcpy(fds, CMSG_DATA(c), (size_t)nfds * sizeof(int));
		}
		if (r.num_fds != (uint32_t)nfds || r.num_ints > GD_HOSTBUF_MAX_INTS) err = -EPROTO;
		else if (r.num_ints && recv(host_fd, ints, r.num_ints * sizeof(int), MSG_WAITALL) != (ssize_t)(r.num_ints * sizeof(int)))
			err = -EPIPE;
		else if (r.status) err = r.status < 0 ? r.status : -ENOMEM;
	}
	if (err == -EPIPE || err == -EPROTO) {
		close(host_fd);
		host_fd = -1;
	}
	pthread_mutex_unlock(&host_lock);
	if (err) {
		for (int i = 0; i < nfds; i++) close(fds[i]);
		return err;
	}
	native_handle_t *nh = handle_create(nfds, (int)r.num_ints);
	if (!nh) {
		for (int i = 0; i < nfds; i++) close(fds[i]);
		return -ENOMEM;
	}
	memcpy(nh->data, fds, (size_t)nfds * sizeof(int));
	memcpy(nh->data + nfds, ints, r.num_ints * sizeof(int));
	*out = nh;
	*stride = (int)r.stride;
	return 0;
}

static int dev_alloc(alloc_device_t *dev, int w, int h, int format, int usage, buffer_handle_t *handle, int *stride) {
	native_handle_t *nh = NULL;
	int err = host_alloc(w, h, format, usage, &nh, stride);
	if (err) return err;
	*handle = nh;
	return 0;
}

static int dev_free(alloc_device_t *dev, buffer_handle_t handle) {
	native_handle_t *nh = (native_handle_t *)handle;
	for (int i = 0; i < nh->numFds; i++) close(nh->data[i]);
	free(nh);
	return 0;
}

static int dev_close(struct hw_device_t *d) {
	free(d);
	return 0;
}

/* ---- framebuffer device: the emulated /dev/graphics/fb0 ---- */

struct fb_dev {
	framebuffer_device_t base;
	int fd;
	uint8_t *map;
	size_t line_length;
};

static int fb_post(struct framebuffer_device_t *d, buffer_handle_t h) {
	struct fb_dev *f = (struct fb_dev *)d;
	gdm_buffer b = imported_of(h);
	if (!b) return -EINVAL;
	int32_t stride = gdm_stride(b);
	struct gdm_rect all = { 0, 0, (int32_t)d->width, (int32_t)d->height };
	void *src = NULL;
	if (stride < (int32_t)d->width || gdm_get()->lock(b, 0x3 /* CPU_READ_OFTEN */, all, -1, &src) != 0) return -EINVAL;
	for (uint32_t y = 0; y < d->height; y++)
		memcpy(f->map + y * f->line_length, (uint8_t *)src + (size_t)y * (size_t)stride * 4, (size_t)d->width * 4);
	int release = -1;
	gdm_get()->unlock(b, &release);
	gdm_wait_fence(release);
	return 0;
}

static int fb_swap_interval(struct framebuffer_device_t *d, int interval) { return 0; }

static int fb_close(struct hw_device_t *d) {
	struct fb_dev *f = (struct fb_dev *)d;
	munmap(f->map, f->line_length * f->base.height);
	close(f->fd);
	free(f);
	return 0;
}

static int open_fb(const struct hw_module_t *module, struct hw_device_t **device) {
	int fd = open("/dev/graphics/fb0", O_RDWR | O_CLOEXEC);
	struct fb_var_screeninfo v;
	struct fb_fix_screeninfo x;
	if (fd < 0) return -errno;
	if (ioctl(fd, FBIOGET_VSCREENINFO, &v) < 0 || ioctl(fd, FBIOGET_FSCREENINFO, &x) < 0 || v.bits_per_pixel != 32) {
		close(fd);
		return -EINVAL;
	}
	void *map = mmap(NULL, (size_t)x.line_length * v.yres, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	struct fb_dev *f = calloc(1, sizeof *f);
	if (map == MAP_FAILED || !f) {
		if (map != MAP_FAILED) munmap(map, (size_t)x.line_length * v.yres);
		free(f);
		close(fd);
		return -ENOMEM;
	}
	f->fd = fd;
	f->map = map;
	f->line_length = x.line_length;
	framebuffer_device_t *d = &f->base;
	d->common.tag = HARDWARE_DEVICE_TAG;
	d->common.version = 0;
	d->common.module = (struct hw_module_t *)module;
	d->common.close = fb_close;
	/* The fields are const for users; set them once here. */
	*(uint32_t *)&d->width = v.xres;
	*(uint32_t *)&d->height = v.yres;
	*(int *)&d->stride = (int)(x.line_length / 4);
	*(int *)&d->format = v.red.offset == 0 ? HAL_PIXEL_FORMAT_RGBA_8888 : HAL_PIXEL_FORMAT_BGRA_8888;
	*(float *)&d->xdpi = v.width > 0 ? v.xres * 25.4f / (float)v.width : 160.0f;
	*(float *)&d->ydpi = v.height > 0 ? v.yres * 25.4f / (float)v.height : 160.0f;
	*(float *)&d->fps = 60.0f;
	*(int *)&d->minSwapInterval = 1;
	*(int *)&d->maxSwapInterval = 1;
	*(int *)&d->numFramebuffers = 1;
	d->setSwapInterval = fb_swap_interval;
	d->post = fb_post;
	*device = &d->common;
	return 0;
}

static int open_device(const struct hw_module_t *module, const char *name, struct hw_device_t **device) {
	if (strcmp(name, GRALLOC_HARDWARE_FB0) == 0) return open_fb(module, device);
	if (strcmp(name, GRALLOC_HARDWARE_GPU0) != 0) return -EINVAL;
	alloc_device_t *d = calloc(1, sizeof *d);
	if (!d) return -ENOMEM;
	d->common.tag = HARDWARE_DEVICE_TAG;
	d->common.version = 0;
	d->common.module = (struct hw_module_t *)module;
	d->common.close = dev_close;
	d->alloc = dev_alloc;
	d->free = dev_free;
	*device = &d->common;
	return 0;
}

static struct hw_module_methods_t methods = { .open = open_device };

__attribute__((visibility("default")))
struct gralloc_module_t HAL_MODULE_INFO_SYM = {
	.common = {
		.tag = HARDWARE_MODULE_TAG,
		.module_api_version = GRALLOC_MODULE_API_VERSION_0_2, /* gralloc 0 with lock_ycbcr */
		.hal_api_version = HARDWARE_HAL_API_VERSION,
		.id = GRALLOC_HARDWARE_MODULE_ID,
		.name = "GuestDroid gralloc for host buffers",
		.author = "GuestDroid",
		.methods = &methods,
	},
	.registerBuffer = register_buffer,
	.unregisterBuffer = unregister_buffer,
	.lock = lock_buffer,
	.unlock = unlock_buffer,
	.lock_ycbcr = lock_ycbcr,
};
