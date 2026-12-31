/* The phone's mapper (IMapper 5 stable C interface) in the guest, for buffers from the phone's
 * allocator (HostGpu.java): its name is in /vendor/etc/gd-hostgpu-mapper. Used by
 * gralloc.gdhost.so and hwcomposer.gd, which so do not depend on a vendor's buffer handle layout.
 *
 * The interface is mirrored here up to getStandardMetadata (android/hardware/graphics/mapper/
 * IMapper.h needs C23), and so is its metadata encoding (IMapperMetadataTypes.h: a header of
 * the type name, as an int64 length and its characters, and the type value; then little-endian
 * values). Include in one source file per library. */
#ifndef GD_HOSTMAPPER_H
#define GD_HOSTMAPPER_H

#include <dlfcn.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <cutils/native_handle.h>

typedef const native_handle_t *gdm_buffer;
struct gdm_rect { int32_t left, top, right, bottom; }; /* ARect */

struct gdm_v5 {
	int32_t (*importBuffer)(const native_handle_t *handle, gdm_buffer *out);
	int32_t (*freeBuffer)(gdm_buffer b);
	int32_t (*getTransportSize)(gdm_buffer b, uint32_t *fds, uint32_t *ints);
	int32_t (*lock)(gdm_buffer b, uint64_t usage, struct gdm_rect region, int fence, void **out);
	int32_t (*unlock)(gdm_buffer b, int *release_fence);
	int32_t (*flushLockedBuffer)(gdm_buffer b);
	int32_t (*rereadLockedBuffer)(gdm_buffer b);
	void *getMetadata;
	int32_t (*getStandardMetadata)(gdm_buffer b, int64_t type, void *dest, size_t size);
};
struct gdm_mapper { uint32_t version; struct gdm_v5 v5; };

enum { GDM_PLANE_LAYOUTS = 15, GDM_STRIDE = 23 };

static const struct gdm_v5 *gdm_v5;
static pthread_once_t gdm_once = PTHREAD_ONCE_INIT;

static void gdm_load(void) {
	char name[64] = "", path[128];
	FILE *f = fopen("/vendor/etc/gd-hostgpu-mapper", "re");
	if (!f) return;
	if (!fgets(name, sizeof name, f)) name[0] = 0;
	fclose(f);
	name[strcspn(name, "\n")] = 0;
	if (!name[0]) return;
	snprintf(path, sizeof path, "/vendor/lib64/hw/mapper.%s.so", name);
	void *lib = dlopen(path, RTLD_NOW);
	int32_t (*load)(struct gdm_mapper **) = lib ? (int32_t (*)(struct gdm_mapper **))dlsym(lib, "AIMapper_loadIMapper") : NULL;
	struct gdm_mapper *m = NULL;
	if (load && load(&m) == 0 && m && m->version >= 5) gdm_v5 = &m->v5;
}

/* The phone's mapper; NULL when the guest's buffers are its own. */
static inline const struct gdm_v5 *gdm_get(void) {
	pthread_once(&gdm_once, gdm_load);
	return gdm_v5;
}

static inline void gdm_wait_fence(int fd) {
	if (fd < 0) return;
	struct pollfd p = { .fd = fd, .events = POLLIN };
	while (poll(&p, 1, 3000) < 0 && errno == EINTR) {
	}
	close(fd);
}

/* A metadata value after its header; NULL if absent. */
static inline const uint8_t *gdm_value(const uint8_t *d, int32_t n, size_t *left) {
	if (n < 8) return NULL;
	int64_t len;
	memcpy(&len, d, 8);
	if (len < 0 || len > n - 16) return NULL;
	*left = (size_t)(n - 16 - len);
	return d + 16 + len;
}

/* STRIDE (pixels), or 0. */
static inline int32_t gdm_stride(gdm_buffer b) {
	uint8_t d[256];
	int32_t n = gdm_get()->getStandardMetadata(b, GDM_STRIDE, d, sizeof d);
	size_t left;
	const uint8_t *v = n > 0 && n <= (int32_t)sizeof d ? gdm_value(d, n, &left) : NULL;
	int32_t s = 0;
	if (v && left >= 4) memcpy(&s, v, 4);
	return s;
}

/* One plane of PLANE_LAYOUTS. */
struct gdm_plane {
	int64_t components; /* bits of the component types present (Y 1, CB 2, CR 4, R 1<<10, ...) */
	int64_t cb_offset_bits, cr_offset_bits; /* within a sample, for the CB and CR components */
	int64_t offset, sample_bits, stride, width, height, total, hsub, vsub;
};

/* PLANE_LAYOUTS: the number of planes (at most max), or -1. */
static inline int gdm_planes(gdm_buffer b, struct gdm_plane *out, int max) {
	uint8_t d[4096];
	int32_t n = gdm_get()->getStandardMetadata(b, GDM_PLANE_LAYOUTS, d, sizeof d);
	size_t left;
	const uint8_t *p = n > 0 && n <= (int32_t)sizeof d ? gdm_value(d, n, &left) : NULL;
	if (!p) return -1;
	const uint8_t *end = p + left;
#define GDM_GET(v) do { if (end - p < 8) return -1; memcpy(&(v), p, 8); p += 8; } while (0)
	int64_t planes, comps, len, type, off, size;
	GDM_GET(planes);
	if (planes < 0 || planes > max) return -1;
	for (int i = 0; i < planes; i++) {
		struct gdm_plane *pl = &out[i];
		memset(pl, 0, sizeof *pl);
		GDM_GET(comps);
		for (int64_t c = 0; c < comps; c++) {
			GDM_GET(len); /* ExtendableType: name, value */
			if (len < 0 || end - p < len) return -1;
			p += len;
			GDM_GET(type);
			GDM_GET(off);
			GDM_GET(size);
			pl->components |= type;
			if (type == 2) pl->cb_offset_bits = off;
			if (type == 4) pl->cr_offset_bits = off;
		}
		GDM_GET(pl->offset);
		GDM_GET(pl->sample_bits);
		GDM_GET(pl->stride);
		GDM_GET(pl->width);
		GDM_GET(pl->height);
		GDM_GET(pl->total);
		GDM_GET(pl->hsub);
		GDM_GET(pl->vsub);
	}
#undef GDM_GET
	return (int)planes;
}

#endif
