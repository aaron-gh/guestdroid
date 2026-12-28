#ifndef GD_HWC2_H
#define GD_HWC2_H
struct hw_module_t;
struct hw_device_t;
/* Opens the HWC2 device (Android 11 and later guests). 0, or a negative errno. */
int gd_hwc2_open(const struct hw_module_t *module, struct hw_device_t **device);
#endif
