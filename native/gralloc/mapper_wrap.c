/*
 * mapper.gdwrap.so: installed under the name of the phone's mapper (mapper.<suffix>.so; the phone's
 * own is gapper.<suffix>.so, HostGpu.java) when the guest uses the phone's GPU driver.
 *
 * The phone's driver asks the mapper about the buffers it is given (IMapper 5 getMetadata and
 * lock), and the phone's mapper knows only buffers it imported. Guests before Android 14 import
 * buffers through gralloc 0 to 4 (gralloc.gdhost.so), so the handles they pass are copies the
 * phone's mapper has not seen. This wrapper forwards every call; a handle it did not import
 * itself is imported once (by handle and DMA-BUF identity) and the imported one is used instead.
 */
#include <errno.h>
#include <pthread.h>
#include <stdalign.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <dlfcn.h>
#include <sys/stat.h>

/* The header's enums have fixed underlying types (C23), which C17 clang lacks (as in mapper.c). */
typedef int32_t AIMapper_Error;
typedef uint32_t AIMapper_Version;
#include <android/hardware/graphics/mapper/IMapper.h>

static AIMapper *real;

/* Handles imported through this wrapper (the caller's own imports): passed through. */
#define OWN_SLOTS 8192
static buffer_handle_t own[OWN_SLOTS];
static pthread_mutex_t lock_ = PTHREAD_MUTEX_INITIALIZER;

static size_t slot_of(buffer_handle_t b) { return ((uintptr_t)b >> 4) * 2654435761u % OWN_SLOTS; }

static void own_add(buffer_handle_t b) {
	for (size_t i = slot_of(b), n = 0; n < OWN_SLOTS; i = (i + 1) % OWN_SLOTS, n++)
		if (!own[i] || own[i] == (buffer_handle_t)1) { own[i] = b; return; }
}

static bool own_remove(buffer_handle_t b) {
	for (size_t i = slot_of(b), n = 0; n < OWN_SLOTS && own[i]; i = (i + 1) % OWN_SLOTS, n++)
		if (own[i] == b) { own[i] = (buffer_handle_t)1; /* tombstone */ return true; }
	return false;
}

static bool own_has(buffer_handle_t b) {
	for (size_t i = slot_of(b), n = 0; n < OWN_SLOTS && own[i]; i = (i + 1) % OWN_SLOTS, n++)
		if (own[i] == b) return true;
	return false;
}

/* Other handles, imported here: the caller's handle, its first descriptor's identity, the
 * imported handle, locks held and last use. */
#define FOREIGN 64
struct foreign { buffer_handle_t handle; dev_t dev; ino_t ino; buffer_handle_t imported; int locks; uint64_t used; };
static struct foreign foreign[FOREIGN];
static uint64_t clock_;

/* The handle to give the phone's mapper for b; NULL if it cannot be imported. Under lock_. */
static buffer_handle_t translate_locked(buffer_handle_t b) {
	if (!b || own_has(b)) return b;
	struct stat st;
	if (b->numFds < 1 || fstat(b->data[0], &st) < 0) return NULL;
	struct foreign *victim = NULL;
	for (int i = 0; i < FOREIGN; i++) {
		struct foreign *f = &foreign[i];
		if (f->handle == b) {
			if (f->dev == st.st_dev && f->ino == st.st_ino) {
				f->used = ++clock_;
				return f->imported;
			}
			/* The caller's handle was freed and its address reused: a new buffer. */
			if (f->locks == 0) {
				real->v5.freeBuffer(f->imported);
				*f = (struct foreign){ 0 };
			}
		}
		if (!f->handle) {
			if (!victim || victim->handle) victim = f;
		} else if (f->locks == 0 && (!victim || (victim->handle && f->used < victim->used))) {
			victim = f;
		}
	}
	if (!victim) return NULL;
	buffer_handle_t imported = NULL;
	if (real->v5.importBuffer(b, &imported) != AIMAPPER_ERROR_NONE || !imported) return NULL;
	if (victim->handle) real->v5.freeBuffer(victim->imported);
	*victim = (struct foreign){ b, st.st_dev, st.st_ino, imported, 0, ++clock_ };
	return imported;
}

static struct foreign *foreign_of_locked(buffer_handle_t b) {
	for (int i = 0; i < FOREIGN; i++) if (foreign[i].handle == b) return &foreign[i];
	return NULL;
}

static buffer_handle_t translate(buffer_handle_t b) {
	pthread_mutex_lock(&lock_);
	buffer_handle_t t = translate_locked(b);
	pthread_mutex_unlock(&lock_);
	return t;
}

static AIMapper_Error import_buffer(const native_handle_t *h, buffer_handle_t *out) {
	AIMapper_Error e = real->v5.importBuffer(h, out);
	if (e == AIMAPPER_ERROR_NONE) {
		pthread_mutex_lock(&lock_);
		own_add(*out);
		pthread_mutex_unlock(&lock_);
	}
	return e;
}

static AIMapper_Error free_buffer(buffer_handle_t b) {
	pthread_mutex_lock(&lock_);
	bool mine = own_remove(b);
	struct foreign *f = mine ? NULL : foreign_of_locked(b);
	buffer_handle_t imported = NULL;
	if (f) {
		imported = f->imported;
		*f = (struct foreign){ 0 };
	}
	pthread_mutex_unlock(&lock_);
	if (mine) return real->v5.freeBuffer(b);
	if (imported) real->v5.freeBuffer(imported);
	return AIMAPPER_ERROR_NONE;
}

#define T(b) buffer_handle_t t = translate(b); if (!t) return AIMAPPER_ERROR_BAD_BUFFER

static AIMapper_Error get_transport_size(buffer_handle_t b, uint32_t *fds, uint32_t *ints) {
	T(b);
	return real->v5.getTransportSize(t, fds, ints);
}

static AIMapper_Error lock_buffer(buffer_handle_t b, uint64_t usage, ARect region, int fence, void **out) {
	pthread_mutex_lock(&lock_);
	buffer_handle_t t = translate_locked(b);
	struct foreign *f = t && t != b ? foreign_of_locked(b) : NULL;
	if (f) f->locks++;
	pthread_mutex_unlock(&lock_);
	if (!t) return AIMAPPER_ERROR_BAD_BUFFER;
	AIMapper_Error e = real->v5.lock(t, usage, region, fence, out);
	if (e != AIMAPPER_ERROR_NONE && f) {
		pthread_mutex_lock(&lock_);
		if (f->handle == b && f->locks > 0) f->locks--;
		pthread_mutex_unlock(&lock_);
	}
	return e;
}

static AIMapper_Error unlock_buffer(buffer_handle_t b, int *fence) {
	pthread_mutex_lock(&lock_);
	buffer_handle_t t = translate_locked(b);
	struct foreign *f = t && t != b ? foreign_of_locked(b) : NULL;
	if (f && f->locks > 0) f->locks--;
	pthread_mutex_unlock(&lock_);
	if (!t) return AIMAPPER_ERROR_BAD_BUFFER;
	return real->v5.unlock(t, fence);
}

static AIMapper_Error flush_locked(buffer_handle_t b) { T(b); return real->v5.flushLockedBuffer(t); }
static AIMapper_Error reread_locked(buffer_handle_t b) { T(b); return real->v5.rereadLockedBuffer(t); }

static int32_t get_metadata(buffer_handle_t b, AIMapper_MetadataType type, void *dest, size_t size) {
	buffer_handle_t t = translate(b);
	if (!t) return -AIMAPPER_ERROR_BAD_BUFFER;
	return real->v5.getMetadata(t, type, dest, size);
}

static int32_t get_standard_metadata(buffer_handle_t b, int64_t type, void *dest, size_t size) {
	buffer_handle_t t = translate(b);
	if (!t) return -AIMAPPER_ERROR_BAD_BUFFER;
	return real->v5.getStandardMetadata(t, type, dest, size);
}

static AIMapper_Error set_metadata(buffer_handle_t b, AIMapper_MetadataType type, const void *data, size_t size) {
	T(b);
	return real->v5.setMetadata(t, type, data, size);
}

static AIMapper_Error set_standard_metadata(buffer_handle_t b, int64_t type, const void *data, size_t size) {
	T(b);
	return real->v5.setStandardMetadata(t, type, data, size);
}

static AIMapper_Error list_supported(const AIMapper_MetadataTypeDescription **out, size_t *n) {
	return real->v5.listSupportedMetadataTypes(out, n);
}

static AIMapper_Error dump_buffer(buffer_handle_t b, AIMapper_DumpBufferCallback cb, void *ctx) {
	T(b);
	return real->v5.dumpBuffer(t, cb, ctx);
}

static AIMapper_Error dump_all(AIMapper_BeginDumpBufferCallback begin, AIMapper_DumpBufferCallback cb, void *ctx) {
	return real->v5.dumpAllBuffers(begin, cb, ctx);
}

static AIMapper_Error get_reserved(buffer_handle_t b, void **region, uint64_t *size) {
	T(b);
	return real->v5.getReservedRegion(t, region, size);
}

static AIMapper wrapper = {
	.version = AIMAPPER_VERSION_5,
	.v5 = {
		.importBuffer = import_buffer,
		.freeBuffer = free_buffer,
		.getTransportSize = get_transport_size,
		.lock = lock_buffer,
		.unlock = unlock_buffer,
		.flushLockedBuffer = flush_locked,
		.rereadLockedBuffer = reread_locked,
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

/* The phone's mapper: /vendor/lib64/hw/gapper.<suffix>.so, the suffix in /vendor/etc/gd-hostgpu-mapper. */
static void load_real(void) {
	char name[64] = "", path[128];
	FILE *f = fopen("/vendor/etc/gd-hostgpu-mapper", "re");
	if (!f) return;
	if (!fgets(name, sizeof name, f)) name[0] = 0;
	fclose(f);
	name[strcspn(name, "\n")] = 0;
	snprintf(path, sizeof path, "/vendor/lib64/hw/gapper.%s.so", name);
	void *lib = name[0] ? dlopen(path, RTLD_NOW) : NULL;
	AIMapper_Error (*load)(AIMapper **) = lib ? (AIMapper_Error (*)(AIMapper **))dlsym(lib, "AIMapper_loadIMapper") : NULL;
	AIMapper *m = NULL;
	if (load && load(&m) == AIMAPPER_ERROR_NONE && m && m->version >= AIMAPPER_VERSION_5) real = m;
}

__attribute__((visibility("default"))) AIMapper_Error AIMapper_loadIMapper(AIMapper **out) {
	static pthread_once_t once = PTHREAD_ONCE_INIT;
	pthread_once(&once, load_real);
	if (!real) return AIMAPPER_ERROR_UNSUPPORTED;
	*out = &wrapper;
	return AIMAPPER_ERROR_NONE;
}

/* The stable C HAL version symbol of mapper implementations. */
__attribute__((visibility("default"))) uint32_t ANDROID_HAL_STABLEC_VERSION = AIMAPPER_VERSION_5;
