/* vibrator.gd: the legacy vibrator module (Android 7 to 10: system_server, or the HIDL
 * passthrough implementation, loads it; ro.hardware=gd selects it). Vibration goes to the host. */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <hardware/hardware.h>

#include "gdvib.h"

#define VIBRATOR_HARDWARE_MODULE_ID "vibrator"

struct vibrator_device {
	struct hw_device_t common;
	int (*vibrator_on)(struct vibrator_device *vibradev, unsigned int timeout_ms);
	int (*vibrator_off)(struct vibrator_device *vibradev);
};

static int vib_on(struct vibrator_device *d, unsigned int ms) { (void)d; gdvib_send(ms ? ms : 1); return 0; }
static int vib_off(struct vibrator_device *d) { (void)d; gdvib_send(0); return 0; }
static int vib_close(struct hw_device_t *d) { free(d); return 0; }

static int vib_open(const struct hw_module_t *module, const char *id, struct hw_device_t **device) {
	(void)id;
	struct vibrator_device *d = calloc(1, sizeof *d);
	if (!d) return -ENOMEM;
	d->common.tag = HARDWARE_DEVICE_TAG;
	d->common.version = HARDWARE_DEVICE_API_VERSION(1, 0);
	d->common.module = (struct hw_module_t *)module;
	d->common.close = vib_close;
	d->vibrator_on = vib_on;
	d->vibrator_off = vib_off;
	*device = &d->common;
	return 0;
}

static struct hw_module_methods_t methods = { .open = vib_open };

__attribute__((visibility("default"))) struct hw_module_t HAL_MODULE_INFO_SYM = {
	.tag = HARDWARE_MODULE_TAG,
	.module_api_version = HARDWARE_MODULE_API_VERSION(1, 0),
	.hal_api_version = HARDWARE_HAL_API_VERSION,
	.id = VIBRATOR_HARDWARE_MODULE_ID,
	.name = "GuestDroid vibrator",
	.author = "GuestDroid",
	.methods = &methods,
};
