/* android.hardware.vibrator-service.gd: the AIDL vibrator HAL (Android 11 and later) in place of
 * the emulator's example service. It reports no effects, primitives or amplitude control, so the
 * framework plays everything as on/off steps, which go to the host (gdvib). Serves
 * IVibrator/default and, where the image declares it (Android 16 and later), IVibratorManager/default.
 * Written against libbinder_ndk without generated AIDL code. */

#include <dlfcn.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <android/binder_ibinder.h>
#include <android/binder_parcel.h>
#include <android/binder_status.h>
#include <android/log.h>

#include "gdvib.h"

#define TAG "gd-vibrator"
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)

enum { GET_INTERFACE_HASH = 16777214, GET_INTERFACE_VERSION = 16777215 };
/* IVibrator (version 1 order) */
enum { V_GET_CAPABILITIES = 1, V_OFF = 2, V_ON = 3, V_GET_SUPPORTED_EFFECTS = 5, V_GET_COMPOSITION_DELAY_MAX = 8,
       V_GET_COMPOSITION_SIZE_MAX = 9, V_GET_SUPPORTED_PRIMITIVES = 10, V_GET_SUPPORTED_ALWAYS_ON = 13 };
/* IVibratorManager */
enum { M_GET_CAPABILITIES = 1, M_GET_VIBRATOR_IDS = 2, M_GET_VIBRATOR = 3 };

static AIBinder *vibrator;

static binder_status_t ok(AParcel *out) {
	AStatus *st = AStatus_newOk();
	binder_status_t r = AParcel_writeStatusHeader(out, st);
	AStatus_delete(st);
	return r;
}

static binder_status_t unsupported(AParcel *out) {
	AStatus *st = AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION);
	binder_status_t r = AParcel_writeStatusHeader(out, st);
	AStatus_delete(st);
	return r;
}

static binder_status_t common(transaction_code_t code, AParcel *out, bool *handled) {
	*handled = true;
	if (code == GET_INTERFACE_VERSION) {
		ok(out);
		return AParcel_writeInt32(out, 1);
	}
	if (code == GET_INTERFACE_HASH) {
		ok(out);
		return AParcel_writeString(out, "notfrozen", 9);
	}
	*handled = false;
	return STATUS_OK;
}

static binder_status_t vibrator_transact(AIBinder *b, transaction_code_t code, const AParcel *in, AParcel *out) {
	(void)b;
	bool handled;
	binder_status_t r = common(code, out, &handled);
	if (handled) return r;
	switch (code) {
	case V_GET_CAPABILITIES:
	case V_GET_COMPOSITION_DELAY_MAX:
	case V_GET_COMPOSITION_SIZE_MAX:
		ok(out);
		return AParcel_writeInt32(out, 0);
	case V_OFF:
		gdvib_send(0);
		return ok(out);
	case V_ON: {
		int32_t ms = 0;
		AParcel_readInt32(in, &ms);
		gdvib_send(ms > 0 ? (unsigned int)ms : 1);
		return ok(out);
	}
	case V_GET_SUPPORTED_EFFECTS:
	case V_GET_SUPPORTED_PRIMITIVES:
	case V_GET_SUPPORTED_ALWAYS_ON:
		ok(out);
		return AParcel_writeInt32(out, 0); /* empty array */
	default:
		return unsupported(out);
	}
}

static binder_status_t manager_transact(AIBinder *b, transaction_code_t code, const AParcel *in, AParcel *out) {
	(void)b;
	bool handled;
	binder_status_t r = common(code, out, &handled);
	if (handled) return r;
	switch (code) {
	case M_GET_CAPABILITIES:
		ok(out);
		return AParcel_writeInt32(out, 0);
	case M_GET_VIBRATOR_IDS: {
		ok(out);
		int32_t id = 0;
		return AParcel_writeInt32Array(out, &id, 1);
	}
	case M_GET_VIBRATOR: {
		int32_t id = -1;
		AParcel_readInt32(in, &id);
		if (id != 0) return unsupported(out);
		ok(out);
		return AParcel_writeStrongBinder(out, vibrator);
	}
	default:
		return unsupported(out);
	}
}

static void *on_create(void *args) { return args; }
static void on_destroy(void *data) { (void)data; }

int main(void) {
	void *lib = dlopen("libbinder_ndk.so", RTLD_NOW);
	binder_exception_t (*add_service)(AIBinder *, const char *) = lib ? dlsym(lib, "AServiceManager_addService") : NULL;
	bool (*is_declared)(const char *) = lib ? dlsym(lib, "AServiceManager_isDeclared") : NULL;
	void (*mark_vintf)(AIBinder *) = lib ? dlsym(lib, "AIBinder_markVintfStability") : NULL;
	bool (*set_threads)(uint32_t) = lib ? dlsym(lib, "ABinderProcess_setThreadPoolMaxThreadCount") : NULL;
	void (*start_pool)(void) = lib ? dlsym(lib, "ABinderProcess_startThreadPool") : NULL;
	void (*join_pool)(void) = lib ? dlsym(lib, "ABinderProcess_joinThreadPool") : NULL;
	if (!add_service || !mark_vintf || !set_threads || !start_pool || !join_pool) {
		LOGE("libbinder_ndk: %s", dlerror());
		return 1;
	}
	AIBinder_Class *vc = AIBinder_Class_define("android.hardware.vibrator.IVibrator", on_create, on_destroy, vibrator_transact);
	vibrator = AIBinder_new(vc, NULL);
	mark_vintf(vibrator);
	set_threads(2);
	const char *vname = "android.hardware.vibrator.IVibrator/default";
	if (add_service(vibrator, vname) != EX_NONE) {
		LOGE("registering %s failed", vname);
		return 1;
	}
	LOGI("registered %s", vname);
	const char *mname = "android.hardware.vibrator.IVibratorManager/default";
	if (is_declared && is_declared(mname)) {
		AIBinder_Class *mc = AIBinder_Class_define("android.hardware.vibrator.IVibratorManager", on_create, on_destroy, manager_transact);
		AIBinder *manager = AIBinder_new(mc, NULL);
		mark_vintf(manager);
		if (add_service(manager, mname) != EX_NONE) LOGE("registering %s failed", mname);
		else LOGI("registered %s", mname);
	}
	start_pool();
	join_pool();
	return 0;
}
