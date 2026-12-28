/*
 * hwcomposer.gd: minimal HWC 1.1 module for the guest (Android 8 to 10, through the composer
 * HAL's HWC1 adapter); Android 11 and later get the HWC2 device of hwc2.c. SurfaceFlinger composes every layer with GL into the framebuffer target;
 * set() posts that buffer through gralloc's framebuffer device (the emulated /dev/graphics/fb0).
 * Vsync events come from a 60 Hz timer thread.
 */
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <sys/ioctl.h>
#include <pthread.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <hardware/gralloc.h>
#include <hardware/fb.h>
#include <hardware/hardware.h>
#include <hardware/hwcomposer.h>
#include <sys/system_properties.h>

#include "hwc2.h"

struct gd_hwc {
	hwc_composer_device_1_t base;
	const hwc_procs_t *procs;
	framebuffer_device_t *fb;
	int fbfd;               /* single-buffer framebuffer: pan after each copy to show the frame */
	pthread_t vsync_thread;
	pthread_mutex_t lock;
	pthread_cond_t cond;
	int vsync_on;
	int64_t period_ns;
};

static int64_t now_ns(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void *vsync_loop(void *arg) {
	struct gd_hwc *h = arg;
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
		if (h->procs && h->procs->vsync) h->procs->vsync(h->procs, HWC_DISPLAY_PRIMARY, next);
	}
	return NULL;
}

static int hwc_prepare(hwc_composer_device_1_t *dev, size_t n, hwc_display_contents_1_t **displays) {
	if (n < 1 || !displays[0]) return 0;
	hwc_display_contents_1_t *d = displays[0];
	for (size_t i = 0; i < d->numHwLayers; i++) {
		hwc_layer_1_t *l = &d->hwLayers[i];
		if (l->compositionType != HWC_FRAMEBUFFER_TARGET) l->compositionType = HWC_FRAMEBUFFER;
	}
	return 0;
}

static int hwc_set(hwc_composer_device_1_t *dev, size_t n, hwc_display_contents_1_t **displays) {
	struct gd_hwc *h = (struct gd_hwc *)dev;
	if (n < 1 || !displays[0]) return 0;
	hwc_display_contents_1_t *d = displays[0];
	for (size_t i = 0; i < d->numHwLayers; i++) {
		hwc_layer_1_t *l = &d->hwLayers[i];
		if (l->acquireFenceFd >= 0) {
			close(l->acquireFenceFd);
			l->acquireFenceFd = -1;
		}
		l->releaseFenceFd = -1;
		if (l->compositionType == HWC_FRAMEBUFFER_TARGET && l->handle && h->fb && h->fb->post(h->fb, l->handle) == 0 && h->fbfd >= 0) {
			struct fb_var_screeninfo v;
			if (ioctl(h->fbfd, FBIOGET_VSCREENINFO, &v) == 0) ioctl(h->fbfd, FBIOPAN_DISPLAY, &v);
		}
	}
	if (d->outbufAcquireFenceFd >= 0) {
		close(d->outbufAcquireFenceFd);
		d->outbufAcquireFenceFd = -1;
	}
	d->retireFenceFd = -1;
	return 0;
}

static int hwc_event_control(hwc_composer_device_1_t *dev, int disp, int event, int enabled) {
	struct gd_hwc *h = (struct gd_hwc *)dev;
	if (disp != HWC_DISPLAY_PRIMARY || event != HWC_EVENT_VSYNC) return -EINVAL;
	pthread_mutex_lock(&h->lock);
	h->vsync_on = enabled != 0;
	pthread_cond_signal(&h->cond);
	pthread_mutex_unlock(&h->lock);
	return 0;
}

static int hwc_blank(hwc_composer_device_1_t *dev, int disp, int blank) { return 0; }

static int hwc_query(hwc_composer_device_1_t *dev, int what, int *value) {
	struct gd_hwc *h = (struct gd_hwc *)dev;
	switch (what) {
	case HWC_BACKGROUND_LAYER_SUPPORTED: *value = 0; return 0;
	case HWC_VSYNC_PERIOD: *value = (int)h->period_ns; return 0;
	case HWC_DISPLAY_TYPES_SUPPORTED: *value = HWC_DISPLAY_PRIMARY_BIT; return 0;
	default: return -EINVAL;
	}
}

static void hwc_register_procs(hwc_composer_device_1_t *dev, hwc_procs_t const *procs) {
	((struct gd_hwc *)dev)->procs = procs;
}

static void hwc_dump(hwc_composer_device_1_t *dev, char *buff, int len) {
	if (len > 0) buff[0] = 0;
}

static int hwc_get_display_configs(hwc_composer_device_1_t *dev, int disp, uint32_t *configs, size_t *num) {
	if (disp != HWC_DISPLAY_PRIMARY) return -EINVAL;
	if (*num > 0) configs[0] = 0;
	*num = 1;
	return 0;
}

static int hwc_get_display_attributes(hwc_composer_device_1_t *dev, int disp, uint32_t config,
                                      const uint32_t *attributes, int32_t *values) {
	struct gd_hwc *h = (struct gd_hwc *)dev;
	if (disp != HWC_DISPLAY_PRIMARY || !h->fb) return -EINVAL;
	for (int i = 0; attributes[i] != HWC_DISPLAY_NO_ATTRIBUTE; i++) {
		switch (attributes[i]) {
		case HWC_DISPLAY_VSYNC_PERIOD: values[i] = (int32_t)h->period_ns; break;
		case HWC_DISPLAY_WIDTH: values[i] = (int32_t)h->fb->width; break;
		case HWC_DISPLAY_HEIGHT: values[i] = (int32_t)h->fb->height; break;
		case HWC_DISPLAY_DPI_X: values[i] = (int32_t)(h->fb->xdpi * 1000); break;
		case HWC_DISPLAY_DPI_Y: values[i] = (int32_t)(h->fb->ydpi * 1000); break;
		default: values[i] = 0; break;
		}
	}
	return 0;
}

static int hwc_close(hw_device_t *dev) {
	return 0; /* the composer HAL keeps its device for the life of the process */
}

static int hwc_open(const hw_module_t *module, const char *name, hw_device_t **device) {
	if (strcmp(name, HWC_HARDWARE_COMPOSER) != 0) return -EINVAL;
	/* Android 11 and later: composer services that need HWC2 functions the HWC1 adapter lacks. */
	char sdk[PROP_VALUE_MAX] = "";
	__system_property_get("ro.build.version.sdk", sdk);
	if (atoi(sdk) >= 30) return gd_hwc2_open(module, (struct hw_device_t **)device);
	struct gd_hwc *h = calloc(1, sizeof *h);
	if (!h) return -ENOMEM;
	/* libhardware is the guest's; the NDK has no stub for it. */
	int (*get_module)(const char *, const hw_module_t **) = NULL;
	void *lib = dlopen("libhardware.so", RTLD_NOW);
	if (lib) get_module = (int (*)(const char *, const hw_module_t **))dlsym(lib, "hw_get_module");
	const hw_module_t *gralloc;
	if (get_module && get_module(GRALLOC_HARDWARE_MODULE_ID, &gralloc) == 0) framebuffer_open(gralloc, &h->fb);
	/* gralloc copies frames into a single-buffer framebuffer without an ioctl. */
	h->fbfd = -1;
	if (h->fb) {
		int fd = open("/dev/graphics/fb0", O_RDWR | O_CLOEXEC);
		struct fb_var_screeninfo v;
		if (fd >= 0 && ioctl(fd, FBIOGET_VSCREENINFO, &v) == 0 && v.yres_virtual < v.yres * 2) h->fbfd = fd;
		else if (fd >= 0) close(fd);
	}
	h->period_ns = 1000000000LL / 60;
	if (h->fb && h->fb->fps > 0) h->period_ns = (int64_t)(1000000000.0 / h->fb->fps);
	pthread_mutex_init(&h->lock, NULL);
	pthread_cond_init(&h->cond, NULL);
	h->base.common.tag = HARDWARE_DEVICE_TAG;
	h->base.common.version = HWC_DEVICE_API_VERSION_1_1;
	h->base.common.module = (hw_module_t *)module;
	h->base.common.close = hwc_close;
	h->base.prepare = hwc_prepare;
	h->base.set = hwc_set;
	h->base.eventControl = hwc_event_control;
	h->base.blank = hwc_blank;
	h->base.query = hwc_query;
	h->base.registerProcs = hwc_register_procs;
	h->base.dump = hwc_dump;
	h->base.getDisplayConfigs = hwc_get_display_configs;
	h->base.getDisplayAttributes = hwc_get_display_attributes;
	pthread_create(&h->vsync_thread, NULL, vsync_loop, h);
	*device = &h->base.common;
	return 0;
}

static struct hw_module_methods_t hwc_methods = { .open = hwc_open };

__attribute__((visibility("default")))
hwc_module_t HAL_MODULE_INFO_SYM = {
	.common = {
		.tag = HARDWARE_MODULE_TAG,
		.module_api_version = HWC_MODULE_API_VERSION_0_1,
		.hal_api_version = HARDWARE_HAL_API_VERSION,
		.id = HWC_HARDWARE_MODULE_ID,
		.name = "GuestDroid hwcomposer",
		.author = "GuestDroid",
		.methods = &hwc_methods,
	},
};
