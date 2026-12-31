/*
 * lgdc.so: libc functions newer than the guest's (Android 11: the unwinder, which libc exports
 * from Android 11, and pthread_cond_clockwait), for the phone's GPU driver in an older guest
 * (HostGpu.java names it in the driver's libraries in place of libc.so, which it links). The
 * unwinder is LLVM's libunwind, its symbols renamed gdu_* (build-guest.sh); these forward to it.
 */
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <time.h>
#include <unwind.h>

#define EXPORT __attribute__((visibility("default")))

_Unwind_Reason_Code gdu_Unwind_RaiseException(struct _Unwind_Exception *e);
void gdu_Unwind_Resume(struct _Unwind_Exception *e);
void gdu_Unwind_DeleteException(struct _Unwind_Exception *e);
uintptr_t gdu_Unwind_GetIP(struct _Unwind_Context *c);
void gdu_Unwind_SetIP(struct _Unwind_Context *c, uintptr_t v);
void gdu_Unwind_SetGR(struct _Unwind_Context *c, int i, uintptr_t v);
void *gdu_Unwind_GetLanguageSpecificData(struct _Unwind_Context *c);
uintptr_t gdu_Unwind_GetRegionStart(struct _Unwind_Context *c);

EXPORT _Unwind_Reason_Code _Unwind_RaiseException(struct _Unwind_Exception *e) { return gdu_Unwind_RaiseException(e); }
EXPORT void _Unwind_Resume(struct _Unwind_Exception *e) { gdu_Unwind_Resume(e); }
EXPORT void _Unwind_DeleteException(struct _Unwind_Exception *e) { gdu_Unwind_DeleteException(e); }
EXPORT uintptr_t _Unwind_GetIP(struct _Unwind_Context *c) { return gdu_Unwind_GetIP(c); }
EXPORT void _Unwind_SetIP(struct _Unwind_Context *c, uintptr_t v) { gdu_Unwind_SetIP(c, v); }
EXPORT void _Unwind_SetGR(struct _Unwind_Context *c, int i, uintptr_t v) { gdu_Unwind_SetGR(c, i, v); }
EXPORT void *_Unwind_GetLanguageSpecificData(struct _Unwind_Context *c) { return gdu_Unwind_GetLanguageSpecificData(c); }
EXPORT uintptr_t _Unwind_GetRegionStart(struct _Unwind_Context *c) { return gdu_Unwind_GetRegionStart(c); }

/* Android 11: a wait on a condition variable against a chosen clock. */
EXPORT int pthread_cond_clockwait(pthread_cond_t *c, pthread_mutex_t *m, clockid_t clock, const struct timespec *at) {
	if (clock == CLOCK_REALTIME) return pthread_cond_timedwait(c, m, at);
	if (clock != CLOCK_MONOTONIC) return EINVAL;
	/* As a CLOCK_REALTIME deadline (bionic's condition variables use that clock by default). */
	struct timespec now_m, now_r, d;
	clock_gettime(CLOCK_MONOTONIC, &now_m);
	clock_gettime(CLOCK_REALTIME, &now_r);
	int64_t left = ((int64_t)at->tv_sec - now_m.tv_sec) * 1000000000LL + (at->tv_nsec - now_m.tv_nsec);
	if (left < 0) left = 0;
	int64_t n = (int64_t)now_r.tv_nsec + left % 1000000000LL;
	d.tv_sec = now_r.tv_sec + (time_t)(left / 1000000000LL) + (time_t)(n / 1000000000LL);
	d.tv_nsec = (long)(n % 1000000000LL);
	return pthread_cond_timedwait(c, m, &d);
}
