/*
 * lgdbinder_ndk.so: libbinder_ndk functions newer than the guest's, for the phone's GPU driver in
 * an older guest (HostGpu.java names it in the driver's libraries in place of libbinder_ndk.so,
 * whose functions stay reachable: this library links it). Each calls the guest's function when
 * the guest has it.
 */
#include <dlfcn.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct AIBinder AIBinder;
typedef struct AIBinder_Class AIBinder_Class;
typedef int32_t binder_status_t;
typedef binder_status_t (*AIBinder_handleShellCommand)(AIBinder *, int, int, int, const char **, uint32_t);

static void *real(const char *name) {
	static void *lib;
	if (!lib) lib = dlopen("libbinder_ndk.so", RTLD_NOW | RTLD_NOLOAD);
	if (!lib) lib = dlopen("libbinder_ndk.so", RTLD_NOW);
	return lib ? dlsym(lib, name) : NULL;
}

AIBinder *AServiceManager_getService(const char *instance);

/* Android 12 (LIBBINDER_NDK31). */
__attribute__((visibility("default"))) bool AServiceManager_isDeclared(const char *instance) {
	bool (*f)(const char *) = real("AServiceManager_isDeclared");
	return f ? f(instance) : false; /* no VINTF query before Android 12: not declared */
}

__attribute__((visibility("default"))) AIBinder *AServiceManager_waitForService(const char *instance) {
	AIBinder *(*f)(const char *) = real("AServiceManager_waitForService");
	return f ? f(instance) : AServiceManager_getService(instance); /* waits a few seconds */
}

__attribute__((visibility("default"))) const char *AIBinder_Class_getDescriptor(const AIBinder_Class *c) {
	const char *(*f)(const AIBinder_Class *) = real("AIBinder_Class_getDescriptor");
	return f ? f(c) : ""; /* the class keeps it in UTF-16 only before Android 12 */
}

/* Android 11 (LIBBINDER_NDK30). */
__attribute__((visibility("default"))) void AIBinder_markVintfStability(AIBinder *b) {
	void (*f)(AIBinder *) = real("AIBinder_markVintfStability");
	if (f) f(b);
}

__attribute__((visibility("default"))) void AIBinder_Class_setHandleShellCommand(AIBinder_Class *c, AIBinder_handleShellCommand h) {
	void (*f)(AIBinder_Class *, AIBinder_handleShellCommand) = real("AIBinder_Class_setHandleShellCommand");
	if (f) f(c, h);
}
