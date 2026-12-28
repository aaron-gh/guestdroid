/*
 * power.gd: power HAL module without effects. The image's power.ranchu writes to the emulator's
 * qemud channel, which does not exist in the guest.
 */
#include <stddef.h>
#include <sys/types.h>

#include <hardware/hardware.h>

/* hardware/power.h (module API 0.2 fields; later fields are optional and left NULL). */
typedef struct power_module {
	struct hw_module_t common;
	void (*init)(struct power_module *module);
	void (*setInteractive)(struct power_module *module, int on);
	void (*powerHint)(struct power_module *module, int hint, void *data);
	void (*setFeature)(struct power_module *module, int feature, int state);
	int (*get_platform_low_power_stats)(struct power_module *module, void *list);
	ssize_t (*get_number_of_platform_modes)(struct power_module *module);
	int (*get_voter_list)(struct power_module *module, size_t *voter);
} power_module_t;

static void power_init(power_module_t *m) {}
static void power_set_interactive(power_module_t *m, int on) {}
static void power_hint(power_module_t *m, int hint, void *data) {}

static struct hw_module_methods_t power_methods = { .open = NULL };

__attribute__((visibility("default")))
power_module_t HAL_MODULE_INFO_SYM = {
	.common = {
		.tag = HARDWARE_MODULE_TAG,
		.module_api_version = HARDWARE_MODULE_API_VERSION(0, 2),
		.hal_api_version = HARDWARE_HAL_API_VERSION,
		.id = "power",
		.name = "GuestDroid power",
		.author = "GuestDroid",
		.methods = &power_methods,
	},
	.init = power_init,
	.setInteractive = power_set_interactive,
	.powerHint = power_hint,
};
