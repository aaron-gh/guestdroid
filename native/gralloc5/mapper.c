/* mapper.gd.so: GuestDroid's IMapper 5 (stable C interface) for the buffers of its allocator
 * service (gd_buffer.h). Android 17's libui maps buffers only through gralloc 4 or 5. */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdalign.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/* IMapper.h names its enum types without "enum" (C++); in C they are these. */
typedef int32_t AIMapper_Error;
typedef uint32_t AIMapper_Version;
#include <android/hardware/graphics/mapper/IMapper.h>

#include "gd_buffer.h"

static const char kStandard[] = "android.hardware.graphics.common.StandardMetadataType";
static const char kComponent[] = "android.hardware.graphics.common.PlaneLayoutComponentType";
static const char kCompression[] = "android.hardware.graphics.common.Compression";
static const char kInterlaced[] = "android.hardware.graphics.common.Interlaced";
static const char kChromaSiting[] = "android.hardware.graphics.common.ChromaSiting";

/* Imported buffers: the handle given out (a copy with its own descriptor) and its mapping. */
struct imported {
	struct imported *next;
	struct gd_handle *h;
	uint8_t *map;
	size_t map_size;
};
static struct imported *imports;
static pthread_mutex_t lock_ = PTHREAD_MUTEX_INITIALIZER;

static struct gd_handle *valid(const native_handle_t *nh) {
	const struct gd_handle *h = (const struct gd_handle *)nh;
	if (!h || h->version != (int)sizeof(native_handle_t) || h->numFds != 1 || h->numInts != GD_HANDLE_NUM_INTS ||
	    h->magic != GD_HANDLE_MAGIC)
		return NULL;
	return (struct gd_handle *)h;
}

static struct imported *find(buffer_handle_t b) {
	for (struct imported *i = imports; i; i = i->next)
		if ((const native_handle_t *)i->h == b) return i;
	return NULL;
}

static struct gd_meta *meta_of(buffer_handle_t b) {
	pthread_mutex_lock(&lock_);
	struct imported *i = find(b);
	pthread_mutex_unlock(&lock_);
	if (!i) return NULL;
	struct gd_meta *m = (struct gd_meta *)(i->map + i->h->size);
	return m->magic == GD_META_MAGIC ? m : NULL;
}

static AIMapper_Error import_buffer(const native_handle_t *handle, buffer_handle_t *out) {
	const struct gd_handle *src = valid(handle);
	if (!src) return AIMAPPER_ERROR_BAD_BUFFER;
	struct gd_handle *h = malloc(sizeof *h);
	struct imported *i = calloc(1, sizeof *i);
	if (!h || !i) { free(h); free(i); return AIMAPPER_ERROR_NO_RESOURCES; }
	*h = *src;
	h->fd = fcntl(src->fd, F_DUPFD_CLOEXEC, 0);
	if (h->fd < 0) { free(h); free(i); return AIMAPPER_ERROR_NO_RESOURCES; }
	i->map_size = (size_t)h->size + GD_META_SIZE;
	i->map = mmap(NULL, i->map_size, PROT_READ | PROT_WRITE, MAP_SHARED, h->fd, 0);
	if (i->map == MAP_FAILED) { close(h->fd); free(h); free(i); return AIMAPPER_ERROR_NO_RESOURCES; }
	h->base = (uint64_t)(uintptr_t)i->map;
	h->pid = getpid();
	i->h = h;
	pthread_mutex_lock(&lock_);
	i->next = imports;
	imports = i;
	pthread_mutex_unlock(&lock_);
	*out = (buffer_handle_t)h;
	return AIMAPPER_ERROR_NONE;
}

static AIMapper_Error free_buffer(buffer_handle_t b) {
	pthread_mutex_lock(&lock_);
	struct imported **pp = &imports;
	while (*pp && (const native_handle_t *)(*pp)->h != b) pp = &(*pp)->next;
	struct imported *i = *pp;
	if (i) *pp = i->next;
	pthread_mutex_unlock(&lock_);
	if (!i) return AIMAPPER_ERROR_BAD_BUFFER;
	munmap(i->map, i->map_size);
	close(i->h->fd);
	free(i->h);
	free(i);
	return AIMAPPER_ERROR_NONE;
}

static AIMapper_Error get_transport_size(buffer_handle_t b, uint32_t *fds, uint32_t *ints) {
	if (!valid(b)) return AIMAPPER_ERROR_BAD_BUFFER;
	*fds = 1;
	*ints = GD_HANDLE_NUM_INTS;
	return AIMAPPER_ERROR_NONE;
}

static void wait_fence(int fence) {
	if (fence < 0) return;
	struct pollfd p = { .fd = fence, .events = POLLIN };
	while (poll(&p, 1, 3000) < 0 && errno == EINTR) { }
	close(fence);
}

static AIMapper_Error lock_buffer(buffer_handle_t b, uint64_t usage, ARect region, int fence, void **out) {
	pthread_mutex_lock(&lock_);
	struct imported *i = find(b);
	pthread_mutex_unlock(&lock_);
	if (!i) { if (fence >= 0) close(fence); return AIMAPPER_ERROR_BAD_BUFFER; }
	wait_fence(fence);
	*out = i->map + i->h->offset;
	return AIMAPPER_ERROR_NONE;
}

static AIMapper_Error unlock_buffer(buffer_handle_t b, int *release) {
	*release = -1;
	pthread_mutex_lock(&lock_);
	struct imported *i = find(b);
	pthread_mutex_unlock(&lock_);
	return i ? AIMAPPER_ERROR_NONE : AIMAPPER_ERROR_BAD_BUFFER;
}

static AIMapper_Error no_op(buffer_handle_t b) {
	return meta_of(b) ? AIMAPPER_ERROR_NONE : AIMAPPER_ERROR_BAD_BUFFER;
}

/* ---- metadata encoding (IMapperMetadataTypes.h: little-endian values after a header of the
 * type name, as an int64 length and its characters, and the type value as an int64) ---- */

struct writer { uint8_t *dest; size_t left; int32_t size; };

static void put(struct writer *w, const void *v, size_t n) {
	w->size += (int32_t)n;
	if (n > w->left) { w->left = 0; return; }
	memcpy(w->dest, v, n);
	w->dest += n;
	w->left -= n;
}
static void put64(struct writer *w, int64_t v) { put(w, &v, 8); }
static void put32(struct writer *w, int32_t v) { put(w, &v, 4); }
static void put_str(struct writer *w, const char *s) {
	size_t n = strlen(s);
	put64(w, (int64_t)n);
	put(w, s, n);
}
static void put_header(struct writer *w, int64_t type) {
	put_str(w, kStandard);
	put64(w, type);
}
static void put_ext(struct writer *w, const char *name, int64_t value) {
	put_str(w, name);
	put64(w, value);
}

/* One plane component: type, offset and size in bits. */
static void put_component(struct writer *w, int64_t type, int64_t offset, int64_t size) {
	put_ext(w, kComponent, type);
	put64(w, offset);
	put64(w, size);
}

enum { C_Y = 1, C_CB = 2, C_CR = 4, C_R = 1 << 10, C_G = 1 << 11, C_B = 1 << 12, C_RAW = 1 << 20, C_A = 1 << 30 };

static void put_plane(struct writer *w, int64_t offset, int64_t sample_bits, int64_t stride, int64_t width, int64_t height,
                      int64_t total, int64_t hsub, int64_t vsub) {
	put64(w, offset);
	put64(w, sample_bits);
	put64(w, stride);
	put64(w, width);
	put64(w, height);
	put64(w, total);
	put64(w, hsub);
	put64(w, vsub);
}

static int put_plane_layouts(struct writer *w, const struct gd_meta *m, const struct gd_handle *h) {
	int64_t W = m->width, H = m->height, S = m->stride;
	switch (m->format) {
	case 1: case 2: case 5: { /* RGBA_8888, RGBX_8888, BGRA_8888 */
		int bgra = m->format == 5;
		put64(w, 1);
		put64(w, 4);
		put_component(w, bgra ? C_B : C_R, 0, 8);
		put_component(w, C_G, 8, 8);
		put_component(w, bgra ? C_R : C_B, 16, 8);
		put_component(w, C_A, 24, 8);
		put_plane(w, 0, 32, S * 4, W, H, h->size, 1, 1);
		return 0;
	}
	case 3: /* RGB_888 */
		put64(w, 1);
		put64(w, 3);
		put_component(w, C_R, 0, 8);
		put_component(w, C_G, 8, 8);
		put_component(w, C_B, 16, 8);
		put_plane(w, 0, 24, S * 3, W, H, h->size, 1, 1);
		return 0;
	case 4: /* RGB_565 */
		put64(w, 1);
		put64(w, 3);
		put_component(w, C_B, 0, 5);
		put_component(w, C_G, 5, 6);
		put_component(w, C_R, 11, 5);
		put_plane(w, 0, 16, S * 2, W, H, h->size, 1, 1);
		return 0;
	case 0x16: /* RGBA_FP16 */
		put64(w, 1);
		put64(w, 4);
		put_component(w, C_R, 0, 16);
		put_component(w, C_G, 16, 16);
		put_component(w, C_B, 32, 16);
		put_component(w, C_A, 48, 16);
		put_plane(w, 0, 64, S * 8, W, H, h->size, 1, 1);
		return 0;
	case 0x2b: /* RGBA_1010102 */
		put64(w, 1);
		put64(w, 4);
		put_component(w, C_R, 0, 10);
		put_component(w, C_G, 10, 10);
		put_component(w, C_B, 20, 10);
		put_component(w, C_A, 30, 2);
		put_plane(w, 0, 32, S * 4, W, H, h->size, 1, 1);
		return 0;
	case 0x21: case 0x38: /* BLOB, R_8 */
		put64(w, 1);
		put64(w, 1);
		put_component(w, m->format == 0x38 ? C_R : C_RAW, 0, 8);
		put_plane(w, 0, 8, S, W, H, h->size, 1, 1);
		return 0;
	case 0x23: case 0x11: { /* YCBCR_420_888 and YCRCB_420_SP: Y plane, then interleaved V/U */
		int64_t y = S * H;
		put64(w, 2);
		put64(w, 1);
		put_component(w, C_Y, 0, 8);
		put_plane(w, 0, 8, S, W, H, y, 1, 1);
		put64(w, 2);
		put_component(w, C_CR, 0, 8);
		put_component(w, C_CB, 8, 8);
		put_plane(w, y, 16, S, W / 2, H / 2, y / 2, 2, 2);
		return 0;
	}
	case 0x32315659: { /* YV12: Y, then V and U planes of half the stride */
		int64_t y = S * H, cs = ((S / 2) + 15) & ~15, c = cs * (H / 2);
		put64(w, 3);
		put64(w, 1);
		put_component(w, C_Y, 0, 8);
		put_plane(w, 0, 8, S, W, H, y, 1, 1);
		put64(w, 1);
		put_component(w, C_CR, 0, 8);
		put_plane(w, y, 8, cs, W / 2, H / 2, c, 2, 2);
		put64(w, 1);
		put_component(w, C_CB, 0, 8);
		put_plane(w, y + c, 8, cs, W / 2, H / 2, c, 2, 2);
		return 0;
	}
	case 0x36: { /* YCBCR_P010: 16-bit Y, then interleaved U/V */
		int64_t y = S * 2 * H;
		put64(w, 2);
		put64(w, 1);
		put_component(w, C_Y, 6, 10);
		put_plane(w, 0, 16, S * 2, W, H, y, 1, 1);
		put64(w, 2);
		put_component(w, C_CB, 6, 10);
		put_component(w, C_CR, 22, 10);
		put_plane(w, y, 32, S * 2, W / 2, H / 2, y / 2, 2, 2);
		return 0;
	}
	default:
		return -1;
	}
}

static int32_t get_standard_metadata(buffer_handle_t b, int64_t type, void *dest, size_t size) {
	struct gd_meta *m = meta_of(b);
	const struct gd_handle *h = (const struct gd_handle *)b;
	if (!m) return -AIMAPPER_ERROR_BAD_BUFFER;
	struct writer w = { dest, dest ? size : 0, 0 };
	switch (type) {
	case 1: put_header(&w, type); put64(&w, (int64_t)m->buffer_id); break;          /* BUFFER_ID */
	case 2: put_header(&w, type); put_str(&w, m->name); break;                      /* NAME */
	case 3: put_header(&w, type); put64(&w, m->width); break;                       /* WIDTH */
	case 4: put_header(&w, type); put64(&w, m->height); break;                      /* HEIGHT */
	case 5: put_header(&w, type); put64(&w, m->layer_count); break;                 /* LAYER_COUNT */
	case 6: put_header(&w, type); put32(&w, m->format); break;                      /* PIXEL_FORMAT_REQUESTED */
	case 7: put_header(&w, type); put32(&w, 0); break;                              /* PIXEL_FORMAT_FOURCC */
	case 8: put_header(&w, type); put64(&w, 0); break;                              /* PIXEL_FORMAT_MODIFIER */
	case 9: put_header(&w, type); put64(&w, (int64_t)m->usage); break;              /* USAGE */
	case 10: put_header(&w, type); put64(&w, (int64_t)m->alloc_size); break;        /* ALLOCATION_SIZE */
	case 11: put_header(&w, type); put64(&w, 0); break;                             /* PROTECTED_CONTENT */
	case 12: put_header(&w, type); put_ext(&w, kCompression, 0); break;             /* COMPRESSION: NONE */
	case 13: put_header(&w, type); put_ext(&w, kInterlaced, 0); break;              /* INTERLACED: NONE */
	case 14: put_header(&w, type); put_ext(&w, kChromaSiting, gd_format_yuv(m->format) ? 1 : 0); break;
	case 15:                                                                        /* PLANE_LAYOUTS */
		put_header(&w, type);
		if (put_plane_layouts(&w, m, h) < 0) return -AIMAPPER_ERROR_UNSUPPORTED;
		break;
	case 16: {                                                                      /* CROP */
		struct gd_rect r = m->has_crop ? m->crop : (struct gd_rect){ 0, 0, (int32_t)m->width, (int32_t)m->height };
		put_header(&w, type);
		put64(&w, 1);
		put32(&w, r.left);
		put32(&w, r.top);
		put32(&w, r.right);
		put32(&w, r.bottom);
		break;
	}
	case 17: put_header(&w, type); put32(&w, m->dataspace); break;                  /* DATASPACE */
	case 18: put_header(&w, type); put32(&w, m->blend_mode); break;                 /* BLEND_MODE */
	case 19:                                                                        /* SMPTE2086 */
		if (!m->has_smpte2086) return 0;
		put_header(&w, type);
		put(&w, m->smpte2086, sizeof m->smpte2086);
		break;
	case 20:                                                                        /* CTA861_3 */
		if (!m->has_cta861_3) return 0;
		put_header(&w, type);
		put(&w, m->cta861_3, sizeof m->cta861_3);
		break;
	case 21: case 22: return 0;                                                     /* SMPTE2094_10, _40: none */
	case 23: put_header(&w, type); put32(&w, (int32_t)m->stride); break;            /* STRIDE */
	default: return -AIMAPPER_ERROR_UNSUPPORTED;
	}
	return w.size;
}

static int32_t get_metadata(buffer_handle_t b, AIMapper_MetadataType type, void *dest, size_t size) {
	if (!type.name || strcmp(type.name, kStandard)) return -AIMAPPER_ERROR_UNSUPPORTED;
	return get_standard_metadata(b, type.value, dest, size);
}

/* The value after the header of an encoded standard metadata value, or NULL. */
static const uint8_t *value_of(int64_t type, const void *data, size_t size, size_t *left) {
	const uint8_t *p = data;
	int64_t n, t;
	if (size < 8) return NULL;
	memcpy(&n, p, 8);
	if (n != (int64_t)strlen(kStandard) || size < 16 + (size_t)n || memcmp(p + 8, kStandard, (size_t)n)) return NULL;
	memcpy(&t, p + 8 + n, 8);
	if (t != type) return NULL;
	*left = size - 16 - (size_t)n;
	return p + 16 + n;
}

static AIMapper_Error set_standard_metadata(buffer_handle_t b, int64_t type, const void *data, size_t size) {
	struct gd_meta *m = meta_of(b);
	if (!m) return AIMAPPER_ERROR_BAD_BUFFER;
	size_t left = 0;
	const uint8_t *v = size ? value_of(type, data, size, &left) : NULL;
	switch (type) {
	case 17: /* DATASPACE */
		if (!v || left < 4) return AIMAPPER_ERROR_BAD_VALUE;
		memcpy(&m->dataspace, v, 4);
		return AIMAPPER_ERROR_NONE;
	case 18: /* BLEND_MODE */
		if (!v || left < 4) return AIMAPPER_ERROR_BAD_VALUE;
		memcpy(&m->blend_mode, v, 4);
		return AIMAPPER_ERROR_NONE;
	case 16: { /* CROP: count, then rectangles */
		int64_t n;
		if (!v || left < 8 + 16) return AIMAPPER_ERROR_BAD_VALUE;
		memcpy(&n, v, 8);
		if (n < 1) return AIMAPPER_ERROR_BAD_VALUE;
		memcpy(&m->crop, v + 8, 16);
		m->has_crop = 1;
		return AIMAPPER_ERROR_NONE;
	}
	case 19: /* SMPTE2086 (none: no value) */
		if (!size) { m->has_smpte2086 = 0; return AIMAPPER_ERROR_NONE; }
		if (!v || left < sizeof m->smpte2086) return AIMAPPER_ERROR_BAD_VALUE;
		memcpy(m->smpte2086, v, sizeof m->smpte2086);
		m->has_smpte2086 = 1;
		return AIMAPPER_ERROR_NONE;
	case 20: /* CTA861_3 */
		if (!size) { m->has_cta861_3 = 0; return AIMAPPER_ERROR_NONE; }
		if (!v || left < sizeof m->cta861_3) return AIMAPPER_ERROR_BAD_VALUE;
		memcpy(m->cta861_3, v, sizeof m->cta861_3);
		m->has_cta861_3 = 1;
		return AIMAPPER_ERROR_NONE;
	case 21: case 22: /* SMPTE2094: not kept */
		return size ? AIMAPPER_ERROR_UNSUPPORTED : AIMAPPER_ERROR_NONE;
	default:
		return AIMAPPER_ERROR_UNSUPPORTED;
	}
}

static AIMapper_Error set_metadata(buffer_handle_t b, AIMapper_MetadataType type, const void *data, size_t size) {
	if (!type.name || strcmp(type.name, kStandard)) return AIMAPPER_ERROR_UNSUPPORTED;
	return set_standard_metadata(b, type.value, data, size);
}

#define DESC(v, get, set) { { kStandard, v }, NULL, get, set, { 0 } }
static const AIMapper_MetadataTypeDescription descriptions[] = {
	DESC(1, true, false), DESC(2, true, false), DESC(3, true, false), DESC(4, true, false),
	DESC(5, true, false), DESC(6, true, false), DESC(7, true, false), DESC(8, true, false),
	DESC(9, true, false), DESC(10, true, false), DESC(11, true, false), DESC(12, true, false),
	DESC(13, true, false), DESC(14, true, false), DESC(15, true, false), DESC(16, true, true),
	DESC(17, true, true), DESC(18, true, true), DESC(19, true, true), DESC(20, true, true),
	DESC(21, true, true), DESC(22, true, true), DESC(23, true, false),
};

static AIMapper_Error list_supported(const AIMapper_MetadataTypeDescription **list, size_t *n) {
	*list = descriptions;
	*n = sizeof descriptions / sizeof descriptions[0];
	return AIMAPPER_ERROR_NONE;
}

static void dump_one(buffer_handle_t b, AIMapper_DumpBufferCallback cb, void *ctx) {
	static const int64_t types[] = { 1, 2, 3, 4, 5, 6, 9, 10, 17, 18, 23 };
	uint8_t buf[512];
	for (size_t k = 0; k < sizeof types / sizeof types[0]; k++) {
		int32_t n = get_standard_metadata(b, types[k], buf, sizeof buf);
		if (n > 0 && (size_t)n <= sizeof buf) cb(ctx, (AIMapper_MetadataType){ kStandard, types[k] }, buf, (size_t)n);
	}
}

static AIMapper_Error dump_buffer(buffer_handle_t b, AIMapper_DumpBufferCallback cb, void *ctx) {
	if (!meta_of(b)) return AIMAPPER_ERROR_BAD_BUFFER;
	dump_one(b, cb, ctx);
	return AIMAPPER_ERROR_NONE;
}

static AIMapper_Error dump_all(AIMapper_BeginDumpBufferCallback begin, AIMapper_DumpBufferCallback cb, void *ctx) {
	pthread_mutex_lock(&lock_);
	for (struct imported *i = imports; i; i = i->next) {
		begin(ctx);
		struct gd_meta *m = (struct gd_meta *)(i->map + i->h->size);
		if (m->magic == GD_META_MAGIC) {
			pthread_mutex_unlock(&lock_);
			dump_one((buffer_handle_t)i->h, cb, ctx);
			pthread_mutex_lock(&lock_);
		}
	}
	pthread_mutex_unlock(&lock_);
	return AIMAPPER_ERROR_NONE;
}

static AIMapper_Error get_reserved(buffer_handle_t b, void **region, uint64_t *size) {
	if (!meta_of(b)) return AIMAPPER_ERROR_BAD_BUFFER;
	*region = NULL;
	*size = 0;
	return AIMAPPER_ERROR_NONE;
}

static AIMapper mapper = {
	.version = AIMAPPER_VERSION_5,
	.v5 = {
		.importBuffer = import_buffer,
		.freeBuffer = free_buffer,
		.getTransportSize = get_transport_size,
		.lock = lock_buffer,
		.unlock = unlock_buffer,
		.flushLockedBuffer = no_op,
		.rereadLockedBuffer = no_op,
		.getMetadata = get_metadata,
		.getStandardMetadata = get_standard_metadata,
		.setMetadata = set_metadata,
		.setStandardMetadata = set_standard_metadata,
		.listSupportedMetadataTypes = list_supported,
		.dumpBuffer = dump_buffer,
		.dumpAllBuffers = dump_all,
		.getReservedRegion = get_reserved,
	},
};

__attribute__((visibility("default"))) AIMapper_Error AIMapper_loadIMapper(AIMapper **out) {
	*out = &mapper;
	return AIMAPPER_ERROR_NONE;
}

/* The stable C HAL version symbol of mapper implementations. */
__attribute__((visibility("default"))) uint32_t ANDROID_HAL_STABLEC_VERSION = AIMAPPER_VERSION_5;
