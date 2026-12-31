/*
 * lgdlog.so: liblog functions newer than the guest's (Android 11's logger interface), for the
 * phone's GPU driver in an older guest (HostGpu.java names it in the driver's libraries in place
 * of liblog.so, which it links). Each calls the guest's function when the guest has it.
 */
#include <dlfcn.h>
#include <stdint.h>
#include <stdlib.h>

/* Declared here: android/log.h declares the same functions with its own types. */
enum { ANDROID_LOG_DEFAULT = 1 };

struct gd_log_message {
	size_t struct_size;
	int32_t buffer_id;
	int32_t priority;
	const char *tag;
	const char *file;
	uint32_t line;
	const char *message;
};
typedef void (*gd_logger)(const struct gd_log_message *);
typedef void (*gd_aborter)(const char *);

int __android_log_buf_write(int bufID, int prio, const char *tag, const char *text);

static void *real(const char *name) {
	static void *lib;
	if (!lib) lib = dlopen("liblog.so", RTLD_NOW);
	return lib ? dlsym(lib, name) : NULL;
}

#define EXPORT __attribute__((visibility("default")))

static gd_logger logger;
static gd_aborter aborter;
static int32_t minimum = ANDROID_LOG_DEFAULT;
static const char *default_tag;

EXPORT void __android_log_logd_logger(const struct gd_log_message *m) {
	void (*f)(const struct gd_log_message *) = real("__android_log_logd_logger");
	if (f) { f(m); return; }
	__android_log_buf_write(m->buffer_id < 0 ? 0 : m->buffer_id, m->priority,
	                        m->tag ? m->tag : default_tag ? default_tag : "", m->message ? m->message : "");
}

EXPORT void __android_log_write_log_message(struct gd_log_message *m) {
	void (*f)(struct gd_log_message *) = real("__android_log_write_log_message");
	if (f) { f(m); return; }
	if (m->priority < minimum && minimum != ANDROID_LOG_DEFAULT) return;
	(logger ? logger : __android_log_logd_logger)(m);
}

EXPORT void __android_log_set_logger(gd_logger l) {
	void (*f)(gd_logger) = real("__android_log_set_logger");
	if (f) f(l);
	else logger = l;
}

EXPORT void __android_log_set_aborter(gd_aborter a) {
	void (*f)(gd_aborter) = real("__android_log_set_aborter");
	if (f) f(a);
	else aborter = a;
}

EXPORT void __android_log_call_aborter(const char *msg) {
	void (*f)(const char *) = real("__android_log_call_aborter");
	if (f) { f(msg); return; }
	if (aborter) aborter(msg);
	abort();
}

EXPORT int32_t __android_log_set_minimum_priority(int32_t p) {
	int32_t (*f)(int32_t) = real("__android_log_set_minimum_priority");
	if (f) return f(p);
	int32_t old = minimum;
	minimum = p;
	return old;
}

EXPORT int32_t __android_log_get_minimum_priority(void) {
	int32_t (*f)(void) = real("__android_log_get_minimum_priority");
	return f ? f() : minimum;
}

EXPORT void __android_log_set_default_tag(const char *tag) {
	void (*f)(const char *) = real("__android_log_set_default_tag");
	if (f) f(tag);
	else default_tag = tag;
}
