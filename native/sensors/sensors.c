/*
 * sensors.gd: sensors HAL module with no sensors. The image's sensors.ranchu reads the emulator's
 * qemud channel, which does not exist in the guest. poll() blocks: there are never events.
 */
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <hardware/hardware.h>

/* hardware/sensors.h, the parts used here. */
#define SENSORS_DEVICE_API_VERSION_1_3 HARDWARE_DEVICE_API_VERSION_2(1, 3, HARDWARE_HAL_API_VERSION)

typedef struct sensors_module_t {
	struct hw_module_t common;
	int (*get_sensors_list)(struct sensors_module_t *module, void const **list);
	int (*set_operation_mode)(unsigned int mode);
} sensors_module_t;

typedef struct sensors_poll_device_1 {
	struct hw_device_t common;
	int (*activate)(struct sensors_poll_device_1 *dev, int handle, int enabled);
	int (*setDelay)(struct sensors_poll_device_1 *dev, int handle, int64_t period_ns);
	int (*poll)(struct sensors_poll_device_1 *dev, void *data, int count);
	int (*batch)(struct sensors_poll_device_1 *dev, int handle, int flags, int64_t period_ns, int64_t latency_ns);
	int (*flush)(struct sensors_poll_device_1 *dev, int handle);
	int (*inject_sensor_data)(struct sensors_poll_device_1 *dev, const void *data);
	int (*register_direct_channel)(struct sensors_poll_device_1 *dev, const void *mem, int channel_handle);
	int (*config_direct_report)(struct sensors_poll_device_1 *dev, int sensor_handle, int channel_handle, const void *config);
	void (*reserved_procs[5])(void);
} sensors_poll_device_1_t;

static int get_sensors_list(sensors_module_t *m, void const **list) {
	*list = NULL;
	return 0;
}

static int set_operation_mode(unsigned int mode) { return mode == 0 ? 0 : -EINVAL; }

static int dev_activate(sensors_poll_device_1_t *d, int handle, int enabled) { return -EINVAL; }
static int dev_set_delay(sensors_poll_device_1_t *d, int handle, int64_t ns) { return -EINVAL; }
static int dev_batch(sensors_poll_device_1_t *d, int handle, int flags, int64_t ns, int64_t lat) { return -EINVAL; }
static int dev_flush(sensors_poll_device_1_t *d, int handle) { return -EINVAL; }
static int dev_inject(sensors_poll_device_1_t *d, const void *data) { return -EINVAL; }

static int dev_poll(sensors_poll_device_1_t *d, void *data, int count) {
	for (;;) pause();
	return 0;
}

static int dev_close(hw_device_t *d) {
	free(d);
	return 0;
}

static int sensors_open(const hw_module_t *module, const char *name, hw_device_t **device) {
	sensors_poll_device_1_t *d = calloc(1, sizeof *d);
	if (!d) return -ENOMEM;
	d->common.tag = HARDWARE_DEVICE_TAG;
	d->common.version = SENSORS_DEVICE_API_VERSION_1_3;
	d->common.module = (hw_module_t *)module;
	d->common.close = dev_close;
	d->activate = dev_activate;
	d->setDelay = dev_set_delay;
	d->poll = dev_poll;
	d->batch = dev_batch;
	d->flush = dev_flush;
	d->inject_sensor_data = dev_inject;
	*device = &d->common;
	return 0;
}

static struct hw_module_methods_t sensors_methods = { .open = sensors_open };

__attribute__((visibility("default")))
sensors_module_t HAL_MODULE_INFO_SYM = {
	.common = {
		.tag = HARDWARE_MODULE_TAG,
		.module_api_version = HARDWARE_MODULE_API_VERSION(1, 0),
		.hal_api_version = HARDWARE_HAL_API_VERSION,
		.id = "sensors",
		.name = "GuestDroid sensors",
		.author = "GuestDroid",
		.methods = &sensors_methods,
	},
	.get_sensors_list = get_sensors_list,
	.set_operation_mode = set_operation_mode,
};
