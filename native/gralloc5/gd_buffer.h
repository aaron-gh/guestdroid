/* GuestDroid gralloc 5 buffers (allocator service and mapper.gd.so).
 *
 * A buffer is a memfd: the pixels, then one page of metadata that every process mapping the
 * buffer shares (format, size, usage, dataspace, ...). Its handle has the layout of
 * gralloc.default's private_handle_t (one descriptor, eight ints), so Android 10's gralloc 2.0
 * mapper (in the composer service), SwiftShader and hwcomposer.gd read it as a gralloc.default
 * buffer of `size` bytes. */
#ifndef GD_BUFFER_H
#define GD_BUFFER_H

#include <stdint.h>

#define GD_HANDLE_MAGIC 0x3141592 /* gralloc.default's private_handle_t::sMagic */
#define GD_META_MAGIC 0x354d4447  /* "GDM5" */
#define GD_META_SIZE 4096

/* native_handle_t followed by gralloc.default's fields. */
struct gd_handle {
	int version; /* sizeof(native_handle_t) */
	int numFds;  /* 1 */
	int numInts; /* 8 */
	int fd;
	int magic;
	int flags;
	int size;    /* bytes of pixels; the metadata page follows */
	int offset;
	uint64_t base __attribute__((aligned(8))); /* address of the mapping in this process */
	int pid;
};
#define GD_HANDLE_NUM_INTS ((int)((sizeof(struct gd_handle) - 3 * sizeof(int)) / sizeof(int)) - 1)

struct gd_rect { int32_t left, top, right, bottom; };

/* The metadata page. */
struct gd_meta {
	uint32_t magic;
	uint32_t reserved;
	uint64_t buffer_id;
	char name[128];
	uint32_t width, height, layer_count, stride; /* stride in pixels */
	int32_t format;
	uint32_t reserved2;
	uint64_t usage;
	uint64_t alloc_size;
	int32_t dataspace;
	int32_t blend_mode;
	int32_t has_crop;
	struct gd_rect crop;
	int32_t has_smpte2086;
	float smpte2086[10]; /* primaries r, g, b, white point (x, y each), max and min luminance */
	int32_t has_cta861_3;
	float cta861_3[2];
};

/* Bytes per pixel of the single-plane formats; 0 for the YUV ones (size by gd_format_size). */
static inline int gd_format_bpp(int32_t format) {
	switch (format) {
	case 1: case 2: case 5: case 0x2b: return 4; /* RGBA_8888, RGBX_8888, BGRA_8888, RGBA_1010102 */
	case 3: return 3;                             /* RGB_888 */
	case 4: return 2;                             /* RGB_565 */
	case 0x16: return 8;                          /* RGBA_FP16 */
	case 0x21: case 0x38: return 1;               /* BLOB, R_8 */
	default: return 0;
	}
}

static inline int gd_format_yuv(int32_t format) {
	/* YCBCR_420_888, YV12, YCRCB_420_SP (NV21), YCBCR_P010 */
	return format == 0x23 || format == 0x32315659 || format == 0x11 || format == 0x36;
}

#endif
