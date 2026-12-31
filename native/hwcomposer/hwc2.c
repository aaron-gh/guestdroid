/*
 * HWC2 device of hwcomposer.gd, for Android 11 and later (composer 2.3 and 2.4 services need HWC2
 * functions the HWC1 adapter does not have). One display, the emulated /dev/graphics/fb0: every
 * layer is composed by SurfaceFlinger (client composition), and presentDisplay() copies the client
 * target buffer, a gralloc.default buffer (private_handle_t: an ashmem descriptor), into the
 * framebuffer and pans it so gdsup shows the frame. Vsync events come from a 60 Hz timer thread.
 * With the phone's GPU driver in the guest (HostGpu.java) the client target is a buffer from the
 * phone's allocator, read through the phone's mapper (gd_hostmapper.h).
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <linux/fb.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

#include <hardware/hwcomposer2.h>

#include "hwc2.h"
#include "gd_hostbuf.h"
#include "gd_hostmapper.h"

#define DISPLAY 0
#define CONFIG 0
#define MAX_LAYERS 256

struct layer {
	hwc2_layer_t id;
	int32_t requested;  /* composition type SurfaceFlinger asked for */
	bool changed;       /* validate() changed it to client composition */
};

/* Client targets from the phone's allocator, imported, by descriptor identity. */
struct host_mapping {
	dev_t dev;
	ino_t ino;
	gdm_buffer buffer;
};

/* Mapped client target buffers, by descriptor identity. */
struct mapping {
	dev_t dev;
	ino_t ino;
	void *map;
	size_t size;
};

struct gd_hwc2 {
	hwc2_device_t base;
	pthread_mutex_t lock;
	pthread_cond_t cond;
	hwc2_callback_data_t hotplug_data, refresh_data, vsync_data, vsync24_data;
	HWC2_PFN_HOTPLUG hotplug;
	HWC2_PFN_VSYNC vsync;
	HWC2_PFN_VSYNC_2_4 vsync24;
	int vsync_on;
	pthread_t vsync_thread;
	int64_t period_ns;
	struct layer layers[MAX_LAYERS];
	int nlayers;
	hwc2_layer_t next_layer;
	buffer_handle_t target;
	int fbfd;
	uint8_t *fb;
	size_t fb_size;
	uint32_t width, height, line_length;
	int32_t dpi_x, dpi_y;
	struct mapping maps[8];
	int nmaps;
	struct host_mapping host[8];
	int nhost;
	int present_fd;     /* connection to the host's buffer service for direct frames, or -1 */
	bool present_off;   /* the host cannot show frames directly: copy them */
};

static struct gd_hwc2 *dev_of(hwc2_device_t *d) { return (struct gd_hwc2 *)d; }

static int64_t now_ns(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void *vsync_loop(void *arg) {
	struct gd_hwc2 *h = arg;
	int64_t next = now_ns();
	for (;;) {
		pthread_mutex_lock(&h->lock);
		while (!h->vsync_on) {
			pthread_cond_wait(&h->cond, &h->lock);
			next = now_ns();
		}
		pthread_mutex_unlock(&h->lock);
		next += h->period_ns;
		struct timespec ts = { next / 1000000000LL, next % 1000000000LL };
		clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
		if (h->vsync24) h->vsync24(h->vsync24_data, DISPLAY, next, (hwc2_vsync_period_t)h->period_ns);
		else if (h->vsync) h->vsync(h->vsync_data, DISPLAY, next);
	}
	return NULL;
}

static struct layer *find_layer(struct gd_hwc2 *h, hwc2_layer_t id) {
	for (int i = 0; i < h->nlayers; i++)
		if (h->layers[i].id == id) return &h->layers[i];
	return NULL;
}

static void close_fence(int32_t fd) {
	if (fd >= 0) close(fd);
}

static void wait_fence(int32_t fd) {
	if (fd < 0) return;
	struct pollfd p = { .fd = fd, .events = POLLIN };
	poll(&p, 1, 3000);
	close(fd);
}

/* ---- device functions ---- */

static int32_t create_virtual_display(hwc2_device_t *d, uint32_t w, uint32_t hgt, int32_t *format, hwc2_display_t *out) {
	return HWC2_ERROR_NO_RESOURCES;
}

static int32_t destroy_virtual_display(hwc2_device_t *d, hwc2_display_t display) { return HWC2_ERROR_BAD_DISPLAY; }

static void dump(hwc2_device_t *d, uint32_t *outSize, char *outBuffer) {
	static const char text[] = "GuestDroid HWC2: one display, client composition\n";
	if (!outBuffer) *outSize = sizeof text;
	else memcpy(outBuffer, text, *outSize < sizeof text ? *outSize : sizeof text);
}

static uint32_t get_max_virtual_display_count(hwc2_device_t *d) { return 0; }

static int32_t register_callback(hwc2_device_t *d, int32_t descriptor, hwc2_callback_data_t data, hwc2_function_pointer_t fn) {
	struct gd_hwc2 *h = dev_of(d);
	switch (descriptor) {
	case HWC2_CALLBACK_HOTPLUG:
		h->hotplug = (HWC2_PFN_HOTPLUG)fn;
		h->hotplug_data = data;
		if (fn) h->hotplug(data, DISPLAY, HWC2_CONNECTION_CONNECTED);
		return HWC2_ERROR_NONE;
	case HWC2_CALLBACK_REFRESH:
		h->refresh_data = data;
		return HWC2_ERROR_NONE;
	case HWC2_CALLBACK_VSYNC:
		h->vsync = (HWC2_PFN_VSYNC)fn;
		h->vsync_data = data;
		return HWC2_ERROR_NONE;
	case HWC2_CALLBACK_VSYNC_2_4:
		h->vsync24 = (HWC2_PFN_VSYNC_2_4)fn;
		h->vsync24_data = data;
		return HWC2_ERROR_NONE;
	default:
		return HWC2_ERROR_NONE; /* vsync period timing changes, seamless: never happen */
	}
}

static int32_t get_dataspace_saturation_matrix(hwc2_device_t *d, int32_t dataspace, float *m) {
	for (int i = 0; i < 16; i++) m[i] = (i % 5 == 0) ? 1.0f : 0.0f;
	return HWC2_ERROR_NONE;
}

/* ---- display functions ---- */

#define CHECK_DISPLAY(display) do { if ((display) != DISPLAY) return HWC2_ERROR_BAD_DISPLAY; } while (0)

static int32_t accept_display_changes(hwc2_device_t *d, hwc2_display_t display) {
	struct gd_hwc2 *h = dev_of(d);
	CHECK_DISPLAY(display);
	for (int i = 0; i < h->nlayers; i++) h->layers[i].changed = false;
	return HWC2_ERROR_NONE;
}

static int32_t create_layer(hwc2_device_t *d, hwc2_display_t display, hwc2_layer_t *out) {
	struct gd_hwc2 *h = dev_of(d);
	CHECK_DISPLAY(display);
	if (h->nlayers >= MAX_LAYERS) return HWC2_ERROR_NO_RESOURCES;
	struct layer *l = &h->layers[h->nlayers++];
	memset(l, 0, sizeof *l);
	l->id = ++h->next_layer;
	l->requested = HWC2_COMPOSITION_CLIENT;
	*out = l->id;
	return HWC2_ERROR_NONE;
}

static int32_t destroy_layer(hwc2_device_t *d, hwc2_display_t display, hwc2_layer_t id) {
	struct gd_hwc2 *h = dev_of(d);
	CHECK_DISPLAY(display);
	for (int i = 0; i < h->nlayers; i++) {
		if (h->layers[i].id != id) continue;
		h->layers[i] = h->layers[--h->nlayers];
		return HWC2_ERROR_NONE;
	}
	return HWC2_ERROR_BAD_LAYER;
}

static int32_t get_active_config(hwc2_device_t *d, hwc2_display_t display, hwc2_config_t *out) {
	CHECK_DISPLAY(display);
	*out = CONFIG;
	return HWC2_ERROR_NONE;
}

static int32_t get_changed_composition_types(hwc2_device_t *d, hwc2_display_t display, uint32_t *num,
                                             hwc2_layer_t *layers, int32_t *types) {
	struct gd_hwc2 *h = dev_of(d);
	CHECK_DISPLAY(display);
	uint32_t n = 0;
	for (int i = 0; i < h->nlayers; i++) {
		if (!h->layers[i].changed) continue;
		if (layers && n < *num) {
			layers[n] = h->layers[i].id;
			types[n] = HWC2_COMPOSITION_CLIENT;
		}
		n++;
	}
	if (!layers || n < *num) *num = n;
	return HWC2_ERROR_NONE;
}

static int32_t get_client_target_support(hwc2_device_t *d, hwc2_display_t display, uint32_t w, uint32_t hgt,
                                         int32_t format, int32_t dataspace) {
	struct gd_hwc2 *h = dev_of(d);
	CHECK_DISPLAY(display);
	if (w == h->width && hgt == h->height && (format == HAL_PIXEL_FORMAT_RGBA_8888 || format == HAL_PIXEL_FORMAT_RGBX_8888))
		return HWC2_ERROR_NONE;
	return HWC2_ERROR_UNSUPPORTED;
}

static int32_t get_color_modes(hwc2_device_t *d, hwc2_display_t display, uint32_t *num, int32_t *modes) {
	CHECK_DISPLAY(display);
	if (modes && *num > 0) modes[0] = HAL_COLOR_MODE_NATIVE;
	*num = 1;
	return HWC2_ERROR_NONE;
}

static int32_t get_render_intents(hwc2_device_t *d, hwc2_display_t display, int32_t mode, uint32_t *num, int32_t *intents) {
	CHECK_DISPLAY(display);
	if (mode != HAL_COLOR_MODE_NATIVE) return HWC2_ERROR_BAD_PARAMETER;
	if (intents && *num > 0) intents[0] = HAL_RENDER_INTENT_COLORIMETRIC;
	*num = 1;
	return HWC2_ERROR_NONE;
}

static int32_t get_display_attribute(hwc2_device_t *d, hwc2_display_t display, hwc2_config_t config, int32_t attribute, int32_t *out) {
	struct gd_hwc2 *h = dev_of(d);
	CHECK_DISPLAY(display);
	if (config != CONFIG) return HWC2_ERROR_BAD_CONFIG;
	switch (attribute) {
	case HWC2_ATTRIBUTE_WIDTH: *out = (int32_t)h->width; break;
	case HWC2_ATTRIBUTE_HEIGHT: *out = (int32_t)h->height; break;
	case HWC2_ATTRIBUTE_VSYNC_PERIOD: *out = (int32_t)h->period_ns; break;
	case HWC2_ATTRIBUTE_DPI_X: *out = h->dpi_x; break;
	case HWC2_ATTRIBUTE_DPI_Y: *out = h->dpi_y; break;
	case HWC2_ATTRIBUTE_CONFIG_GROUP: *out = 0; break;
	default: *out = -1; break;
	}
	return HWC2_ERROR_NONE;
}

static int32_t get_display_configs(hwc2_device_t *d, hwc2_display_t display, uint32_t *num, hwc2_config_t *configs) {
	CHECK_DISPLAY(display);
	if (configs && *num > 0) configs[0] = CONFIG;
	*num = 1;
	return HWC2_ERROR_NONE;
}

static int32_t get_display_name(hwc2_device_t *d, hwc2_display_t display, uint32_t *size, char *name) {
	static const char n[] = "GuestDroid";
	CHECK_DISPLAY(display);
	if (!name) { *size = sizeof n - 1; return HWC2_ERROR_NONE; }
	uint32_t c = *size < sizeof n - 1 ? *size : sizeof n - 1;
	memcpy(name, n, c);
	*size = c;
	return HWC2_ERROR_NONE;
}

static int32_t get_display_requests(hwc2_device_t *d, hwc2_display_t display, int32_t *requests, uint32_t *num,
                                    hwc2_layer_t *layers, int32_t *layer_requests) {
	CHECK_DISPLAY(display);
	*requests = 0;
	*num = 0;
	return HWC2_ERROR_NONE;
}

static int32_t get_display_type(hwc2_device_t *d, hwc2_display_t display, int32_t *type) {
	CHECK_DISPLAY(display);
	*type = HWC2_DISPLAY_TYPE_PHYSICAL;
	return HWC2_ERROR_NONE;
}

static int32_t get_display_identification_data(hwc2_device_t *d, hwc2_display_t display, uint8_t *port, uint32_t *size, uint8_t *data) {
	return HWC2_ERROR_UNSUPPORTED;
}

static int32_t get_doze_support(hwc2_device_t *d, hwc2_display_t display, int32_t *support) {
	CHECK_DISPLAY(display);
	*support = 0;
	return HWC2_ERROR_NONE;
}

static int32_t get_hdr_capabilities(hwc2_device_t *d, hwc2_display_t display, uint32_t *num, int32_t *types,
                                    float *max_lum, float *max_avg_lum, float *min_lum) {
	CHECK_DISPLAY(display);
	*num = 0;
	return HWC2_ERROR_NONE;
}

static int32_t get_release_fences(hwc2_device_t *d, hwc2_display_t display, uint32_t *num, hwc2_layer_t *layers, int32_t *fences) {
	CHECK_DISPLAY(display);
	*num = 0;
	return HWC2_ERROR_NONE;
}

/* The mapping of a client target, a gralloc.default buffer: one descriptor, then magic, flags,
 * size, offset; rows of width * 4 bytes. */
static uint8_t *map_buffer(struct gd_hwc2 *h, buffer_handle_t b, size_t *offset) {
	if (!b || b->numFds < 1 || b->numInts < 4) return NULL;
	int fd = b->data[0];
	size_t size = (size_t)b->data[b->numFds + 2];
	*offset = (size_t)b->data[b->numFds + 3];
	if (*offset + (size_t)h->width * 4 * h->height > size) return NULL;
	struct stat st;
	if (fstat(fd, &st) < 0) return NULL;
	for (int i = 0; i < h->nmaps; i++)
		if (h->maps[i].dev == st.st_dev && h->maps[i].ino == st.st_ino && h->maps[i].size == size) return h->maps[i].map;
	void *m = mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0);
	if (m == MAP_FAILED) return NULL;
	if (h->nmaps == (int)(sizeof h->maps / sizeof h->maps[0])) {
		munmap(h->maps[0].map, h->maps[0].size);
		memmove(&h->maps[0], &h->maps[1], sizeof h->maps[0] * (size_t)(h->nmaps - 1));
		h->nmaps--;
	}
	h->maps[h->nmaps++] = (struct mapping){ st.st_dev, st.st_ino, m, size };
	return m;
}

/* A client target from the phone's allocator, imported with the phone's mapper (by descriptor
 * identity: SurfaceFlinger cycles through a few). */
static gdm_buffer host_buffer(struct gd_hwc2 *h, buffer_handle_t b) {
	struct stat st;
	if (!b || b->numFds < 1 || fstat(b->data[0], &st) < 0) return NULL;
	for (int i = 0; i < h->nhost; i++)
		if (h->host[i].dev == st.st_dev && h->host[i].ino == st.st_ino) return h->host[i].buffer;
	gdm_buffer imported = NULL;
	if (gdm_get()->importBuffer(b, &imported) != 0 || !imported) return NULL;
	if (h->nhost == (int)(sizeof h->host / sizeof h->host[0])) {
		gdm_get()->freeBuffer(h->host[0].buffer);
		memmove(&h->host[0], &h->host[1], sizeof h->host[0] * (size_t)(h->nhost - 1));
		h->nhost--;
	}
	h->host[h->nhost++] = (struct host_mapping){ st.st_dev, st.st_ino, imported };
	return imported;
}

/* Has the host show a client target from its allocator directly (GD_HOSTBUF_PRESENT): 0 and the
 * release fence of the frame shown before (or -1) in *fence, or -1 (copy the frame instead). */
static int host_present(struct gd_hwc2 *h, buffer_handle_t b, int32_t *fence) {
	if (h->present_off || b->numFds < 1 || b->numFds > GD_HOSTBUF_MAX_FDS || b->numInts > GD_HOSTBUF_MAX_INTS) return -1;
	if (h->present_fd < 0) {
		int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
		struct sockaddr_un a = { .sun_family = AF_UNIX, .sun_path = "/dev/gdgralloc" };
		if (s < 0 || connect(s, (struct sockaddr *)&a, sizeof a) < 0) {
			if (s >= 0) close(s);
			h->present_off = true;
			return -1;
		}
		h->present_fd = s;
	}
	struct gd_hostbuf_req q = { .magic = GD_HOSTBUF_MAGIC, .op = GD_HOSTBUF_PRESENT,
	                            .num_fds = (uint32_t)b->numFds, .num_ints = (uint32_t)b->numInts };
	struct iovec iov[2] = { { &q, sizeof q }, { (void *)(b->data + b->numFds), (size_t)b->numInts * sizeof(int) } };
	char ctl[CMSG_SPACE(GD_HOSTBUF_MAX_FDS * sizeof(int))];
	struct msghdr m = { .msg_iov = iov, .msg_iovlen = 2, .msg_control = ctl,
	                    .msg_controllen = CMSG_SPACE((size_t)b->numFds * sizeof(int)) };
	struct cmsghdr *cm = CMSG_FIRSTHDR(&m);
	cm->cmsg_level = SOL_SOCKET;
	cm->cmsg_type = SCM_RIGHTS;
	cm->cmsg_len = CMSG_LEN((size_t)b->numFds * sizeof(int));
	memcpy(CMSG_DATA(cm), b->data, (size_t)b->numFds * sizeof(int));
	struct gd_hostbuf_reply r;
	char rctl[CMSG_SPACE(sizeof(int))];
	struct iovec riov = { &r, sizeof r };
	struct msghdr rm = { .msg_iov = &riov, .msg_iovlen = 1, .msg_control = rctl, .msg_controllen = sizeof rctl };
	if (sendmsg(h->present_fd, &m, MSG_NOSIGNAL) < 0 || recvmsg(h->present_fd, &rm, MSG_WAITALL | MSG_CMSG_CLOEXEC) != sizeof r) {
		close(h->present_fd);
		h->present_fd = -1;
		return -1;
	}
	int f = -1;
	for (struct cmsghdr *c = CMSG_FIRSTHDR(&rm); c; c = CMSG_NXTHDR(&rm, c))
		if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) memcpy(&f, CMSG_DATA(c), sizeof f);
	if (r.status != 0) {
		if (f >= 0) close(f);
		return -1;
	}
	*fence = f;
	return 0;
}

static void copy_rows(struct gd_hwc2 *h, const uint8_t *src, size_t pitch) {
	size_t row = (size_t)h->width * 4;
	for (uint32_t y = 0; y < h->height; y++)
		memcpy(h->fb + (size_t)y * h->line_length, src + (size_t)y * pitch, row);
}

static int32_t present_display(hwc2_device_t *d, hwc2_display_t display, int32_t *fence) {
	struct gd_hwc2 *h = dev_of(d);
	CHECK_DISPLAY(display);
	*fence = -1;
	if (!h->fb || !h->target) return HWC2_ERROR_NONE;
	if (gdm_get() && host_present(h, h->target, fence) == 0) return HWC2_ERROR_NONE;
	gdm_buffer hb = gdm_get() ? host_buffer(h, h->target) : NULL;
	if (hb) {
		void *src = NULL;
		int32_t stride = gdm_stride(hb);
		struct gdm_rect all = { 0, 0, (int32_t)h->width, (int32_t)h->height };
		if (stride >= (int32_t)h->width && gdm_get()->lock(hb, 0x3 /* CPU_READ_OFTEN */, all, -1, &src) == 0) {
			copy_rows(h, src, (size_t)stride * 4);
			int release = -1;
			gdm_get()->unlock(hb, &release);
			gdm_wait_fence(release);
		}
	} else {
		size_t off = 0;
		uint8_t *src = map_buffer(h, h->target, &off);
		if (src) copy_rows(h, src + off, (size_t)h->width * 4);
	}
	struct fb_var_screeninfo v;
	if (ioctl(h->fbfd, FBIOGET_VSCREENINFO, &v) == 0) ioctl(h->fbfd, FBIOPAN_DISPLAY, &v);
	return HWC2_ERROR_NONE;
}

static int32_t set_active_config(hwc2_device_t *d, hwc2_display_t display, hwc2_config_t config) {
	CHECK_DISPLAY(display);
	return config == CONFIG ? HWC2_ERROR_NONE : HWC2_ERROR_BAD_CONFIG;
}

static int32_t set_client_target(hwc2_device_t *d, hwc2_display_t display, buffer_handle_t target, int32_t fence,
                                 int32_t dataspace, hwc_region_t damage) {
	struct gd_hwc2 *h = dev_of(d);
	CHECK_DISPLAY(display);
	wait_fence(fence);
	h->target = target;
	return HWC2_ERROR_NONE;
}

static int32_t set_color_mode(hwc2_device_t *d, hwc2_display_t display, int32_t mode) {
	CHECK_DISPLAY(display);
	return mode == HAL_COLOR_MODE_NATIVE ? HWC2_ERROR_NONE : HWC2_ERROR_UNSUPPORTED;
}

static int32_t set_color_mode_with_render_intent(hwc2_device_t *d, hwc2_display_t display, int32_t mode, int32_t intent) {
	CHECK_DISPLAY(display);
	return mode == HAL_COLOR_MODE_NATIVE && intent == HAL_RENDER_INTENT_COLORIMETRIC ? HWC2_ERROR_NONE : HWC2_ERROR_UNSUPPORTED;
}

static int32_t set_color_transform(hwc2_device_t *d, hwc2_display_t display, const float *matrix, int32_t hint) {
	CHECK_DISPLAY(display);
	return HWC2_ERROR_NONE; /* client composition applies it */
}

static int32_t get_per_frame_metadata_keys(hwc2_device_t *d, hwc2_display_t display, uint32_t *num, int32_t *keys) {
	CHECK_DISPLAY(display);
	*num = 0;
	return HWC2_ERROR_NONE;
}

static int32_t set_output_buffer(hwc2_device_t *d, hwc2_display_t display, buffer_handle_t b, int32_t fence) {
	close_fence(fence);
	return HWC2_ERROR_UNSUPPORTED;
}

static int32_t set_power_mode(hwc2_device_t *d, hwc2_display_t display, int32_t mode) {
	CHECK_DISPLAY(display);
	return HWC2_ERROR_NONE;
}

static int32_t get_readback_buffer_attributes(hwc2_device_t *d, hwc2_display_t display, int32_t *format, int32_t *dataspace) {
	return HWC2_ERROR_UNSUPPORTED;
}

static int32_t get_readback_buffer_fence(hwc2_device_t *d, hwc2_display_t display, int32_t *fence) {
	return HWC2_ERROR_UNSUPPORTED;
}

static int32_t set_readback_buffer(hwc2_device_t *d, hwc2_display_t display, buffer_handle_t b, int32_t fence) {
	close_fence(fence);
	return HWC2_ERROR_UNSUPPORTED;
}

static int32_t set_vsync_enabled(hwc2_device_t *d, hwc2_display_t display, int32_t enabled) {
	struct gd_hwc2 *h = dev_of(d);
	CHECK_DISPLAY(display);
	pthread_mutex_lock(&h->lock);
	h->vsync_on = enabled == HWC2_VSYNC_ENABLE;
	pthread_cond_signal(&h->cond);
	pthread_mutex_unlock(&h->lock);
	return HWC2_ERROR_NONE;
}

static int32_t validate_display(hwc2_device_t *d, hwc2_display_t display, uint32_t *num_types, uint32_t *num_requests) {
	struct gd_hwc2 *h = dev_of(d);
	CHECK_DISPLAY(display);
	uint32_t n = 0;
	for (int i = 0; i < h->nlayers; i++) {
		h->layers[i].changed = h->layers[i].requested != HWC2_COMPOSITION_CLIENT;
		if (h->layers[i].changed) n++;
	}
	*num_types = n;
	*num_requests = 0;
	return n ? HWC2_ERROR_HAS_CHANGES : HWC2_ERROR_NONE;
}

static int32_t get_display_capabilities(hwc2_device_t *d, hwc2_display_t display, uint32_t *num, uint32_t *caps) {
	CHECK_DISPLAY(display);
	*num = 0;
	return HWC2_ERROR_NONE;
}

static int32_t get_display_brightness_support(hwc2_device_t *d, hwc2_display_t display, bool *support) {
	CHECK_DISPLAY(display);
	*support = false;
	return HWC2_ERROR_NONE;
}

static int32_t set_display_brightness(hwc2_device_t *d, hwc2_display_t display, float brightness) {
	return HWC2_ERROR_UNSUPPORTED;
}

static int32_t get_displayed_content_sampling_attributes(hwc2_device_t *d, hwc2_display_t display, int32_t *format,
                                                         int32_t *dataspace, uint8_t *mask) {
	return HWC2_ERROR_UNSUPPORTED;
}

static int32_t set_displayed_content_sampling_enabled(hwc2_device_t *d, hwc2_display_t display, int32_t enabled,
                                                      uint8_t mask, uint64_t max_frames) {
	return HWC2_ERROR_UNSUPPORTED;
}

static int32_t get_displayed_content_sample(hwc2_device_t *d, hwc2_display_t display, uint64_t max_frames, uint64_t ts,
                                            uint64_t *count, int32_t sizes[4], uint64_t *samples[4]) {
	return HWC2_ERROR_UNSUPPORTED;
}

static int32_t get_display_connection_type(hwc2_device_t *d, hwc2_display_t display, uint32_t *type) {
	CHECK_DISPLAY(display);
	*type = HWC2_DISPLAY_CONNECTION_TYPE_INTERNAL;
	return HWC2_ERROR_NONE;
}

static int32_t get_display_vsync_period(hwc2_device_t *d, hwc2_display_t display, hwc2_vsync_period_t *period) {
	CHECK_DISPLAY(display);
	*period = (hwc2_vsync_period_t)dev_of(d)->period_ns;
	return HWC2_ERROR_NONE;
}

static int32_t set_active_config_with_constraints(hwc2_device_t *d, hwc2_display_t display, hwc2_config_t config,
                                                  hwc_vsync_period_change_constraints_t *constraints,
                                                  hwc_vsync_period_change_timeline_t *timeline) {
	CHECK_DISPLAY(display);
	if (config != CONFIG) return HWC2_ERROR_BAD_CONFIG;
	timeline->newVsyncAppliedTimeNanos = now_ns();
	timeline->refreshRequired = false;
	timeline->refreshTimeNanos = 0;
	return HWC2_ERROR_NONE;
}

static int32_t set_auto_low_latency_mode(hwc2_device_t *d, hwc2_display_t display, bool on) {
	return HWC2_ERROR_UNSUPPORTED;
}

static int32_t get_supported_content_types(hwc2_device_t *d, hwc2_display_t display, uint32_t *num, uint32_t *types) {
	CHECK_DISPLAY(display);
	*num = 0;
	return HWC2_ERROR_NONE;
}

static int32_t set_content_type(hwc2_device_t *d, hwc2_display_t display, int32_t type) {
	CHECK_DISPLAY(display);
	return type == HWC2_CONTENT_TYPE_NONE ? HWC2_ERROR_NONE : HWC2_ERROR_UNSUPPORTED;
}

/* ---- layer functions: client composition only, so most settings need no keeping ---- */

#define CHECK_LAYER(h, display, id) do { CHECK_DISPLAY(display); if (!find_layer(h, id)) return HWC2_ERROR_BAD_LAYER; } while (0)

static int32_t set_cursor_position(hwc2_device_t *d, hwc2_display_t display, hwc2_layer_t l, int32_t x, int32_t y) {
	CHECK_LAYER(dev_of(d), display, l);
	return HWC2_ERROR_NONE;
}

static int32_t set_layer_buffer(hwc2_device_t *d, hwc2_display_t display, hwc2_layer_t l, buffer_handle_t b, int32_t fence) {
	close_fence(fence);
	CHECK_LAYER(dev_of(d), display, l);
	return HWC2_ERROR_NONE;
}

static int32_t set_layer_region(hwc2_device_t *d, hwc2_display_t display, hwc2_layer_t l, hwc_region_t r) {
	CHECK_LAYER(dev_of(d), display, l);
	return HWC2_ERROR_NONE;
}

static int32_t set_layer_per_frame_metadata(hwc2_device_t *d, hwc2_display_t display, hwc2_layer_t l, uint32_t n,
                                            const int32_t *keys, const float *metadata) {
	CHECK_LAYER(dev_of(d), display, l);
	return HWC2_ERROR_NONE;
}

static int32_t set_layer_per_frame_metadata_blobs(hwc2_device_t *d, hwc2_display_t display, hwc2_layer_t l, uint32_t n,
                                                  const int32_t *keys, const uint32_t *sizes, const uint8_t *metadata) {
	CHECK_LAYER(dev_of(d), display, l);
	return HWC2_ERROR_NONE;
}

static int32_t set_layer_int(hwc2_device_t *d, hwc2_display_t display, hwc2_layer_t l, int32_t value) {
	CHECK_LAYER(dev_of(d), display, l);
	return HWC2_ERROR_NONE;
}

static int32_t set_layer_color(hwc2_device_t *d, hwc2_display_t display, hwc2_layer_t l, hwc_color_t c) {
	CHECK_LAYER(dev_of(d), display, l);
	return HWC2_ERROR_NONE;
}

static int32_t set_layer_float_color(hwc2_device_t *d, hwc2_display_t display, hwc2_layer_t l, hwc_float_color_t c) {
	CHECK_LAYER(dev_of(d), display, l);
	return HWC2_ERROR_NONE;
}

static int32_t set_layer_composition_type(hwc2_device_t *d, hwc2_display_t display, hwc2_layer_t id, int32_t type) {
	struct gd_hwc2 *h = dev_of(d);
	CHECK_DISPLAY(display);
	struct layer *l = find_layer(h, id);
	if (!l) return HWC2_ERROR_BAD_LAYER;
	l->requested = type;
	return HWC2_ERROR_NONE;
}

static int32_t set_layer_display_frame(hwc2_device_t *d, hwc2_display_t display, hwc2_layer_t l, hwc_rect_t f) {
	CHECK_LAYER(dev_of(d), display, l);
	return HWC2_ERROR_NONE;
}

static int32_t set_layer_plane_alpha(hwc2_device_t *d, hwc2_display_t display, hwc2_layer_t l, float a) {
	CHECK_LAYER(dev_of(d), display, l);
	return HWC2_ERROR_NONE;
}

static int32_t set_layer_sideband_stream(hwc2_device_t *d, hwc2_display_t display, hwc2_layer_t l, const native_handle_t *s) {
	return HWC2_ERROR_UNSUPPORTED;
}

static int32_t set_layer_source_crop(hwc2_device_t *d, hwc2_display_t display, hwc2_layer_t l, hwc_frect_t c) {
	CHECK_LAYER(dev_of(d), display, l);
	return HWC2_ERROR_NONE;
}

static int32_t set_layer_z_order(hwc2_device_t *d, hwc2_display_t display, hwc2_layer_t l, uint32_t z) {
	CHECK_LAYER(dev_of(d), display, l);
	return HWC2_ERROR_NONE;
}

static int32_t set_layer_color_transform(hwc2_device_t *d, hwc2_display_t display, hwc2_layer_t l, const float *m) {
	CHECK_LAYER(dev_of(d), display, l);
	return HWC2_ERROR_NONE;
}

static int32_t set_layer_generic_metadata(hwc2_device_t *d, hwc2_display_t display, hwc2_layer_t l, uint32_t key_len,
                                          const char *key, bool mandatory, uint32_t value_len, const uint8_t *value) {
	return HWC2_ERROR_UNSUPPORTED;
}

static void get_layer_generic_metadata_key(hwc2_device_t *d, uint32_t index, uint32_t *key_len, char *key, bool *mandatory) {
	*key_len = 0; /* no keys */
}

/* ---- device ---- */

static void get_capabilities(hwc2_device_t *d, uint32_t *count, int32_t *caps) {
	*count = 0;
}

#define FN(f) ((hwc2_function_pointer_t)(f))

static hwc2_function_pointer_t get_function(hwc2_device_t *d, int32_t descriptor) {
	switch (descriptor) {
	case HWC2_FUNCTION_ACCEPT_DISPLAY_CHANGES: return FN(accept_display_changes);
	case HWC2_FUNCTION_CREATE_LAYER: return FN(create_layer);
	case HWC2_FUNCTION_CREATE_VIRTUAL_DISPLAY: return FN(create_virtual_display);
	case HWC2_FUNCTION_DESTROY_LAYER: return FN(destroy_layer);
	case HWC2_FUNCTION_DESTROY_VIRTUAL_DISPLAY: return FN(destroy_virtual_display);
	case HWC2_FUNCTION_DUMP: return FN(dump);
	case HWC2_FUNCTION_GET_ACTIVE_CONFIG: return FN(get_active_config);
	case HWC2_FUNCTION_GET_CHANGED_COMPOSITION_TYPES: return FN(get_changed_composition_types);
	case HWC2_FUNCTION_GET_CLIENT_TARGET_SUPPORT: return FN(get_client_target_support);
	case HWC2_FUNCTION_GET_COLOR_MODES: return FN(get_color_modes);
	case HWC2_FUNCTION_GET_DISPLAY_ATTRIBUTE: return FN(get_display_attribute);
	case HWC2_FUNCTION_GET_DISPLAY_CONFIGS: return FN(get_display_configs);
	case HWC2_FUNCTION_GET_DISPLAY_NAME: return FN(get_display_name);
	case HWC2_FUNCTION_GET_DISPLAY_REQUESTS: return FN(get_display_requests);
	case HWC2_FUNCTION_GET_DISPLAY_TYPE: return FN(get_display_type);
	case HWC2_FUNCTION_GET_DOZE_SUPPORT: return FN(get_doze_support);
	case HWC2_FUNCTION_GET_HDR_CAPABILITIES: return FN(get_hdr_capabilities);
	case HWC2_FUNCTION_GET_MAX_VIRTUAL_DISPLAY_COUNT: return FN(get_max_virtual_display_count);
	case HWC2_FUNCTION_GET_RELEASE_FENCES: return FN(get_release_fences);
	case HWC2_FUNCTION_PRESENT_DISPLAY: return FN(present_display);
	case HWC2_FUNCTION_REGISTER_CALLBACK: return FN(register_callback);
	case HWC2_FUNCTION_SET_ACTIVE_CONFIG: return FN(set_active_config);
	case HWC2_FUNCTION_SET_CLIENT_TARGET: return FN(set_client_target);
	case HWC2_FUNCTION_SET_COLOR_MODE: return FN(set_color_mode);
	case HWC2_FUNCTION_SET_COLOR_TRANSFORM: return FN(set_color_transform);
	case HWC2_FUNCTION_SET_CURSOR_POSITION: return FN(set_cursor_position);
	case HWC2_FUNCTION_SET_LAYER_BLEND_MODE: return FN(set_layer_int);
	case HWC2_FUNCTION_SET_LAYER_BUFFER: return FN(set_layer_buffer);
	case HWC2_FUNCTION_SET_LAYER_COLOR: return FN(set_layer_color);
	case HWC2_FUNCTION_SET_LAYER_COMPOSITION_TYPE: return FN(set_layer_composition_type);
	case HWC2_FUNCTION_SET_LAYER_DATASPACE: return FN(set_layer_int);
	case HWC2_FUNCTION_SET_LAYER_DISPLAY_FRAME: return FN(set_layer_display_frame);
	case HWC2_FUNCTION_SET_LAYER_PLANE_ALPHA: return FN(set_layer_plane_alpha);
	case HWC2_FUNCTION_SET_LAYER_SIDEBAND_STREAM: return FN(set_layer_sideband_stream);
	case HWC2_FUNCTION_SET_LAYER_SOURCE_CROP: return FN(set_layer_source_crop);
	case HWC2_FUNCTION_SET_LAYER_SURFACE_DAMAGE: return FN(set_layer_region);
	case HWC2_FUNCTION_SET_LAYER_TRANSFORM: return FN(set_layer_int);
	case HWC2_FUNCTION_SET_LAYER_VISIBLE_REGION: return FN(set_layer_region);
	case HWC2_FUNCTION_SET_LAYER_Z_ORDER: return FN(set_layer_z_order);
	case HWC2_FUNCTION_SET_OUTPUT_BUFFER: return FN(set_output_buffer);
	case HWC2_FUNCTION_SET_POWER_MODE: return FN(set_power_mode);
	case HWC2_FUNCTION_SET_VSYNC_ENABLED: return FN(set_vsync_enabled);
	case HWC2_FUNCTION_VALIDATE_DISPLAY: return FN(validate_display);
	case HWC2_FUNCTION_SET_LAYER_FLOAT_COLOR: return FN(set_layer_float_color);
	case HWC2_FUNCTION_SET_LAYER_PER_FRAME_METADATA: return FN(set_layer_per_frame_metadata);
	case HWC2_FUNCTION_GET_PER_FRAME_METADATA_KEYS: return FN(get_per_frame_metadata_keys);
	case HWC2_FUNCTION_SET_READBACK_BUFFER: return FN(set_readback_buffer);
	case HWC2_FUNCTION_GET_READBACK_BUFFER_ATTRIBUTES: return FN(get_readback_buffer_attributes);
	case HWC2_FUNCTION_GET_READBACK_BUFFER_FENCE: return FN(get_readback_buffer_fence);
	case HWC2_FUNCTION_GET_RENDER_INTENTS: return FN(get_render_intents);
	case HWC2_FUNCTION_SET_COLOR_MODE_WITH_RENDER_INTENT: return FN(set_color_mode_with_render_intent);
	case HWC2_FUNCTION_GET_DATASPACE_SATURATION_MATRIX: return FN(get_dataspace_saturation_matrix);
	case HWC2_FUNCTION_GET_DISPLAY_IDENTIFICATION_DATA: return FN(get_display_identification_data);
	case HWC2_FUNCTION_GET_DISPLAY_CAPABILITIES: return FN(get_display_capabilities);
	case HWC2_FUNCTION_SET_LAYER_COLOR_TRANSFORM: return FN(set_layer_color_transform);
	case HWC2_FUNCTION_GET_DISPLAYED_CONTENT_SAMPLING_ATTRIBUTES: return FN(get_displayed_content_sampling_attributes);
	case HWC2_FUNCTION_SET_DISPLAYED_CONTENT_SAMPLING_ENABLED: return FN(set_displayed_content_sampling_enabled);
	case HWC2_FUNCTION_GET_DISPLAYED_CONTENT_SAMPLE: return FN(get_displayed_content_sample);
	case HWC2_FUNCTION_SET_LAYER_PER_FRAME_METADATA_BLOBS: return FN(set_layer_per_frame_metadata_blobs);
	case HWC2_FUNCTION_GET_DISPLAY_BRIGHTNESS_SUPPORT: return FN(get_display_brightness_support);
	case HWC2_FUNCTION_SET_DISPLAY_BRIGHTNESS: return FN(set_display_brightness);
	case HWC2_FUNCTION_GET_DISPLAY_CONNECTION_TYPE: return FN(get_display_connection_type);
	case HWC2_FUNCTION_GET_DISPLAY_VSYNC_PERIOD: return FN(get_display_vsync_period);
	case HWC2_FUNCTION_SET_ACTIVE_CONFIG_WITH_CONSTRAINTS: return FN(set_active_config_with_constraints);
	case HWC2_FUNCTION_SET_AUTO_LOW_LATENCY_MODE: return FN(set_auto_low_latency_mode);
	case HWC2_FUNCTION_GET_SUPPORTED_CONTENT_TYPES: return FN(get_supported_content_types);
	case HWC2_FUNCTION_SET_CONTENT_TYPE: return FN(set_content_type);
	case HWC2_FUNCTION_SET_LAYER_GENERIC_METADATA: return FN(set_layer_generic_metadata);
	case HWC2_FUNCTION_GET_LAYER_GENERIC_METADATA_KEY: return FN(get_layer_generic_metadata_key);
	default: return NULL;
	}
}

static int gd_hwc2_close(hw_device_t *d) {
	return 0; /* the composer service keeps its device for the life of the process */
}

int gd_hwc2_open(const hw_module_t *module, hw_device_t **device) {
	struct gd_hwc2 *h = calloc(1, sizeof *h);
	if (h) h->present_fd = -1;
	if (!h) return -ENOMEM;
	h->fbfd = open("/dev/graphics/fb0", O_RDWR | O_CLOEXEC);
	struct fb_var_screeninfo v;
	struct fb_fix_screeninfo f;
	if (h->fbfd < 0 || ioctl(h->fbfd, FBIOGET_VSCREENINFO, &v) < 0 || ioctl(h->fbfd, FBIOGET_FSCREENINFO, &f) < 0) {
		if (h->fbfd >= 0) close(h->fbfd);
		free(h);
		return -ENODEV;
	}
	h->width = v.xres;
	h->height = v.yres;
	h->line_length = f.line_length;
	h->fb_size = f.smem_len;
	h->fb = mmap(NULL, h->fb_size, PROT_READ | PROT_WRITE, MAP_SHARED, h->fbfd, 0);
	if (h->fb == MAP_FAILED) h->fb = NULL;
	h->dpi_x = v.width ? (int32_t)(v.xres * 25400.0 / v.width) : 160000;
	h->dpi_y = v.height ? (int32_t)(v.yres * 25400.0 / v.height) : 160000;
	h->period_ns = 1000000000LL / 60;
	pthread_mutex_init(&h->lock, NULL);
	pthread_cond_init(&h->cond, NULL);
	h->base.common.tag = HARDWARE_DEVICE_TAG;
	h->base.common.version = HWC_DEVICE_API_VERSION_2_0;
	h->base.common.module = (hw_module_t *)module;
	h->base.common.close = gd_hwc2_close;
	h->base.getCapabilities = get_capabilities;
	h->base.getFunction = get_function;
	pthread_create(&h->vsync_thread, NULL, vsync_loop, h);
	*device = &h->base.common;
	return 0;
}
