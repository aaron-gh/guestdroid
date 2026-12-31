/*
 * libgdhost: host side of the guest system. Connects to gdsup's control socket, shows the guest
 * framebuffer in an ANativeWindow, forwards input events to the guest's evdev devices, and
 * plays the guest audio HAL's PCM stream with AAudio.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <poll.h>
#include <time.h>
#include <jni.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <aaudio/AAudio.h>
#include <stdlib.h>

/* libandroid's surface control functions (API level 29): android/surface_control.h is C++ only
 * (its rectangles are references, passed as pointers). */
typedef struct ASurfaceControl ASurfaceControl;
typedef struct ASurfaceTransaction ASurfaceTransaction;
typedef struct ASurfaceTransactionStats ASurfaceTransactionStats;
typedef void (*ASurfaceTransaction_OnComplete)(void *context, ASurfaceTransactionStats *stats);
enum { ASURFACE_TRANSACTION_VISIBILITY_SHOW = 1 };
ASurfaceControl *ASurfaceControl_createFromWindow(ANativeWindow *parent, const char *name);
void ASurfaceControl_release(ASurfaceControl *sc);
ASurfaceTransaction *ASurfaceTransaction_create(void);
void ASurfaceTransaction_delete(ASurfaceTransaction *t);
void ASurfaceTransaction_apply(ASurfaceTransaction *t);
void ASurfaceTransaction_setOnComplete(ASurfaceTransaction *t, void *context, ASurfaceTransaction_OnComplete f);
void ASurfaceTransaction_reparent(ASurfaceTransaction *t, ASurfaceControl *sc, ASurfaceControl *parent);
void ASurfaceTransaction_setVisibility(ASurfaceTransaction *t, ASurfaceControl *sc, int8_t visibility);
void ASurfaceTransaction_setBuffer(ASurfaceTransaction *t, ASurfaceControl *sc, AHardwareBuffer *b, int acquire_fence);
void ASurfaceTransaction_setGeometry(ASurfaceTransaction *t, ASurfaceControl *sc, const ARect *source,
                                     const ARect *destination, int32_t transform);
int ASurfaceTransactionStats_getPreviousReleaseFenceFd(ASurfaceTransactionStats *stats, ASurfaceControl *sc);

#define TAG "GuestDroidHost"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)

enum { CTL_FB_INFO = 1, CTL_FRAME = 2, CTL_INPUT = 10 };
struct ctl_msg { uint32_t kind, a, b, c, d; };
struct ctl_event { uint16_t type, code; int32_t value; };
struct ctl_input { uint32_t kind, device, count; struct ctl_event ev[64]; };

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static ANativeWindow *window;
static int window_configured;
static int sock = -1;
static char sock_path[108];
static int running;
static pthread_t thread;
static uint8_t *fb;
static uint32_t fb_w, fb_h, fb_stride, fb_size, fb_front;
static int32_t transform; /* ANATIVEWINDOW_TRANSFORM_*: the guest display's rotation undone */
static uint32_t crop_x, crop_y, crop_w, crop_h; /* the part of the panel shown (0 wide: all) */
/* Frames shown directly (GD_HOSTBUF_PRESENT, below), under lock. */
static ASurfaceControl *direct_sc;     /* child of the window's surface */
static int direct;                     /* frames are shown directly; draw_locked() is off */
static AHardwareBuffer *direct_buffer; /* the buffer last shown */
static void direct_off_locked(void);
static void direct_geometry(ASurfaceTransaction *t);

/* The geometry of directly shown frames, after a change of crop or rotation. */
static void direct_relayout_locked(void) {
	if (!direct || !direct_sc || !window) return;
	ASurfaceTransaction *t = ASurfaceTransaction_create();
	direct_geometry(t);
	ASurfaceTransaction_apply(t);
	ASurfaceTransaction_delete(t);
}

static void draw_locked(void) {
	if (!window || !fb || direct) return;
	uint32_t cx = crop_x, cy = crop_y, cw = crop_w, ch = crop_h;
	if (!cw || !ch || cx + cw > fb_w || cy + ch > fb_h) { cx = 0; cy = 0; cw = fb_w; ch = fb_h; }
	if (!window_configured) {
		ANativeWindow_setBuffersGeometry(window, (int32_t)cw, (int32_t)ch, WINDOW_FORMAT_RGBX_8888);
		ANativeWindow_setBuffersTransform(window, transform);
		window_configured = 1;
	}
	ANativeWindow_Buffer buf;
	if (ANativeWindow_lock(window, &buf, NULL) < 0) return;
	const uint8_t *src = fb + (size_t)fb_front * fb_stride + (size_t)cy * fb_stride + (size_t)cx * 4;
	uint32_t rows = (uint32_t)buf.height < ch ? (uint32_t)buf.height : ch;
	uint32_t cols = (uint32_t)buf.width < cw ? (uint32_t)buf.width : cw;
	for (uint32_t y = 0; y < rows; y++)
		memcpy((uint8_t *)buf.bits + (size_t)y * buf.stride * 4, src + (size_t)y * fb_stride, (size_t)cols * 4);
	ANativeWindow_unlockAndPost(window);
}

static int recv_msg(int s, struct ctl_msg *m, int *fd) {
	char cbuf[CMSG_SPACE(sizeof(int))];
	struct iovec iov = { m, sizeof *m };
	struct msghdr h = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = cbuf, .msg_controllen = sizeof cbuf };
	ssize_t n = recvmsg(s, &h, MSG_CMSG_CLOEXEC);
	if (n <= 0) return -1;
	*fd = -1;
	struct cmsghdr *cm = CMSG_FIRSTHDR(&h);
	if (cm && cm->cmsg_type == SCM_RIGHTS) memcpy(fd, CMSG_DATA(cm), sizeof *fd);
	return 0;
}

static void *run(void *arg) {
	(void)arg;
	while (running) {
		int s = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
		struct sockaddr_un a = { .sun_family = AF_UNIX };
		strcpy(a.sun_path, sock_path);
		if (connect(s, (struct sockaddr *)&a, sizeof a) < 0) {
			close(s);
			usleep(300 * 1000);
			continue;
		}
		pthread_mutex_lock(&lock);
		sock = s;
		pthread_mutex_unlock(&lock);
		LOGI("connected to %s", sock_path);
		struct ctl_msg m;
		int fd;
		while (running && recv_msg(s, &m, &fd) == 0) {
			pthread_mutex_lock(&lock);
			if (m.kind == CTL_FB_INFO && fd >= 0) {
				if (fb) munmap(fb, fb_size);
				fb_w = m.a;
				fb_h = m.b;
				fb_stride = m.c;
				fb_size = m.d;
				fb = mmap(NULL, fb_size, PROT_READ, MAP_SHARED, fd, 0);
				if (fb == MAP_FAILED) fb = NULL;
				close(fd);
				window_configured = 0;
				LOGI("framebuffer %ux%u", fb_w, fb_h);
			} else if (m.kind == CTL_FRAME) {
				fb_front = m.a;
				draw_locked();
			}
			pthread_mutex_unlock(&lock);
		}
		pthread_mutex_lock(&lock);
		sock = -1;
		pthread_mutex_unlock(&lock);
		close(s);
	}
	return NULL;
}

JNIEXPORT void JNICALL
Java_io_github_aaron_1gh_guestdroid_Native_startDisplay(JNIEnv *env, jclass c, jstring path) {
	if (running) return;
	const char *p = (*env)->GetStringUTFChars(env, path, NULL);
	strncpy(sock_path, p, sizeof sock_path - 1);
	(*env)->ReleaseStringUTFChars(env, path, p);
	running = 1;
	pthread_create(&thread, NULL, run, NULL);
}

JNIEXPORT void JNICALL
Java_io_github_aaron_1gh_guestdroid_Native_setSurface(JNIEnv *env, jclass c, jobject surface) {
	pthread_mutex_lock(&lock);
	direct_off_locked(); /* the next frame makes a surface in the new window */
	if (window) ANativeWindow_release(window);
	window = surface ? ANativeWindow_fromSurface(env, surface) : NULL;
	window_configured = 0;
	draw_locked();
	pthread_mutex_unlock(&lock);
}

/* The part of the panel the guest's logical display occupies (wm size): shown alone. */
JNIEXPORT void JNICALL
Java_io_github_aaron_1gh_guestdroid_Native_setCrop(JNIEnv *env, jclass c, jint x, jint y, jint w, jint h) {
	pthread_mutex_lock(&lock);
	crop_x = (uint32_t)x;
	crop_y = (uint32_t)y;
	crop_w = (uint32_t)w;
	crop_h = (uint32_t)h;
	window_configured = 0;
	direct_relayout_locked();
	draw_locked();
	pthread_mutex_unlock(&lock);
}

/* The guest display's rotation (0 to 3, as Surface.ROTATION_*): the framebuffer holds the guest's
 * content rotated by it, and is shown turned back. */
JNIEXPORT void JNICALL
Java_io_github_aaron_1gh_guestdroid_Native_setRotation(JNIEnv *env, jclass c, jint rotation) {
	static const int32_t t[4] = { 0, ANATIVEWINDOW_TRANSFORM_ROTATE_270, ANATIVEWINDOW_TRANSFORM_ROTATE_180,
	                              ANATIVEWINDOW_TRANSFORM_ROTATE_90 };
	pthread_mutex_lock(&lock);
	transform = t[rotation & 3];
	window_configured = 0;
	direct_relayout_locked();
	draw_locked();
	pthread_mutex_unlock(&lock);
}

JNIEXPORT jintArray JNICALL
Java_io_github_aaron_1gh_guestdroid_Native_displaySize(JNIEnv *env, jclass c) {
	jint v[2];
	pthread_mutex_lock(&lock);
	v[0] = (jint)fb_w;
	v[1] = (jint)fb_h;
	pthread_mutex_unlock(&lock);
	jintArray r = (*env)->NewIntArray(env, 2);
	(*env)->SetIntArrayRegion(env, r, 0, 2, v);
	return r;
}

/* events: (type, code, value) triples. */
JNIEXPORT void JNICALL
Java_io_github_aaron_1gh_guestdroid_Native_sendInput(JNIEnv *env, jclass c, jint device, jintArray events) {
	jsize n = (*env)->GetArrayLength(env, events) / 3;
	if (n <= 0 || n > 64) return;
	jint *e = (*env)->GetIntArrayElements(env, events, NULL);
	struct ctl_input in;
	memset(&in, 0, sizeof in);
	in.kind = CTL_INPUT;
	in.device = (uint32_t)device;
	in.count = (uint32_t)n;
	for (jsize i = 0; i < n; i++) {
		in.ev[i].type = (uint16_t)e[i * 3];
		in.ev[i].code = (uint16_t)e[i * 3 + 1];
		in.ev[i].value = e[i * 3 + 2];
	}
	(*env)->ReleaseIntArrayElements(env, events, e, JNI_ABORT);
	pthread_mutex_lock(&lock);
	if (sock >= 0) send(sock, &in, offsetof(struct ctl_input, ev) + (size_t)n * sizeof in.ev[0], MSG_NOSIGNAL);
	pthread_mutex_unlock(&lock);
}

/* ---- host USB devices for the guest (gdsup: CTL_USB_ADD with the usbfs descriptor, CTL_USB_REMOVE) ---- */

struct ctl_usb { uint32_t kind; char path[252]; };

static int usb_send(uint32_t kind, JNIEnv *env, jstring path, int fd) {
	struct ctl_usb m;
	memset(&m, 0, sizeof m);
	m.kind = kind;
	const char *p = (*env)->GetStringUTFChars(env, path, NULL);
	strncpy(m.path, p, sizeof m.path - 1);
	(*env)->ReleaseStringUTFChars(env, path, p);
	struct iovec iov = { &m, sizeof m };
	char cbuf[CMSG_SPACE(sizeof(int))];
	struct msghdr h = { .msg_iov = &iov, .msg_iovlen = 1 };
	if (fd >= 0) {
		memset(cbuf, 0, sizeof cbuf);
		h.msg_control = cbuf;
		h.msg_controllen = sizeof cbuf;
		struct cmsghdr *c = CMSG_FIRSTHDR(&h);
		c->cmsg_level = SOL_SOCKET;
		c->cmsg_type = SCM_RIGHTS;
		c->cmsg_len = CMSG_LEN(sizeof(int));
		memcpy(CMSG_DATA(c), &fd, sizeof fd);
	}
	pthread_mutex_lock(&lock);
	int r = sock >= 0 ? (int)sendmsg(sock, &h, MSG_NOSIGNAL) : -1;
	pthread_mutex_unlock(&lock);
	return r < 0 ? -1 : 0;
}

JNIEXPORT jboolean JNICALL
Java_io_github_aaron_1gh_guestdroid_Native_usbAttach(JNIEnv *env, jclass c, jstring path, jint fd) {
	return usb_send(20 /* CTL_USB_ADD */, env, path, fd) == 0;
}

JNIEXPORT void JNICALL
Java_io_github_aaron_1gh_guestdroid_Native_usbDetach(JNIEnv *env, jclass c, jstring path) {
	usb_send(21 /* CTL_USB_REMOVE */, env, path, -1);
}

/* ---- audio: the guest HAL connects, sends a header, then PCM ---- */

struct gd_audio_header { uint32_t magic, rate, channels, bits; };

static char audio_path[108];

/* Opens a host stream. A session ID keeps AAudio off the MMAP path: a shared MMAP stream that
 * underruns (the guest quiet) has its read position run ahead of the write position, and later
 * writes land behind it, unheard or garbled. */
static AAudioStream *open_stream(aaudio_direction_t dir, struct gd_audio_header h) {
	AAudioStreamBuilder *b;
	if (AAudio_createStreamBuilder(&b) != AAUDIO_OK) return NULL;
	AAudioStreamBuilder_setDirection(b, dir);
	AAudioStreamBuilder_setSampleRate(b, (int32_t)h.rate);
	AAudioStreamBuilder_setChannelCount(b, (int32_t)h.channels);
	AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
	AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
	AAudioStreamBuilder_setSessionId(b, AAUDIO_SESSION_ID_ALLOCATE);
	if (dir == AAUDIO_DIRECTION_OUTPUT) AAudioStreamBuilder_setUsage(b, AAUDIO_USAGE_MEDIA);
	AAudioStream *st = NULL;
	aaudio_result_t r = AAudioStreamBuilder_openStream(b, &st);
	AAudioStreamBuilder_delete(b);
	if (r != AAUDIO_OK) {
		LOGI("AAudio open (%s): %s", dir == AAUDIO_DIRECTION_OUTPUT ? "output" : "input",
				AAudio_convertResultToText(r));
		return NULL;
	}
	if ((r = AAudioStream_requestStart(st)) != AAUDIO_OK) {
		LOGI("AAudio start: %s", AAudio_convertResultToText(r));
		AAudioStream_close(st);
		return NULL;
	}
	return st;
}

static void close_stream(AAudioStream *st) {
	if (!st) return;
	AAudioStream_requestStop(st);
	AAudioStream_close(st);
}

static int64_t now_ns(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void play_client(int c, struct gd_audio_header h) {
	AAudioStream *st = open_stream(AAUDIO_DIRECTION_OUTPUT, h);
	if (!st) return;
	LOGI("guest audio: %u Hz, %u channels", h.rate, h.channels);
	size_t frame = h.channels * 2;
	uint8_t buf[960 * 4];
	size_t have = 0;
	/* While the guest is quiet, the stream is kept fed with silence (one burst ahead at most), so
	 * the host's output path (speaker amplifier, Bluetooth) stays open and the start of the next
	 * sound is not lost; after a minute of quiet it is left to idle. */
	/* Testing: with a file audio-dump.pcm beside the audio socket, the PCM received is appended to it. */
	char dump_path[128];
	snprintf(dump_path, sizeof dump_path, "%.*s/audio-dump.pcm",
			(int)(strrchr(audio_path, '/') ? strrchr(audio_path, '/') - audio_path : 0), audio_path);
	int dump = open(dump_path, O_WRONLY | O_APPEND | O_CLOEXEC);
	static const uint8_t silence[8192];
	int32_t sframes = (int32_t)(sizeof silence / frame);
	int64_t quiet_since = 0, failed_at = 0;
	for (;;) {
		struct pollfd pfd = { c, POLLIN, 0 };
		int pr = poll(&pfd, 1, 10);
		if (pr < 0 && errno == EINTR) continue;
		if (!st && now_ns() - failed_at > 1000000000LL) {
			/* Reopened after an error (output device change, audio server restart). */
			if (!(st = open_stream(AAUDIO_DIRECTION_OUTPUT, h))) failed_at = now_ns();
			else LOGI("guest audio stream reopened");
		}
		if (pr == 0) {
			int64_t now = now_ns();
			if (!quiet_since) quiet_since = now;
			if (st && now - quiet_since < 60000000000LL) {
				int32_t burst = AAudioStream_getFramesPerBurst(st);
				if (burst <= 0 || burst > sframes) burst = sframes;
				int64_t queued = AAudioStream_getFramesWritten(st) - AAudioStream_getFramesRead(st);
				if (queued < burst) AAudioStream_write(st, silence, burst, 0);
			}
			continue;
		}
		quiet_since = 0;
		ssize_t n = recv(c, buf + have, sizeof buf - have, 0);
		if (n <= 0) break;
		if (dump >= 0 && write(dump, buf + have, (size_t)n) < 0) { close(dump); dump = -1; }
		have += (size_t)n;
		size_t frames = have / frame;
		if (!frames) continue;
		size_t done = 0;
		while (st && done < frames) {
			aaudio_result_t w = AAudioStream_write(st, buf + done * frame, (int32_t)(frames - done), 1000000000LL);
			if (w < 0) {
				LOGI("guest audio write: %s", AAudio_convertResultToText(w));
				close_stream(st);
				st = NULL;
				failed_at = now_ns();
				break;
			}
			if (w == 0) break; /* timed out: dropped */
			done += (size_t)w;
		}
		size_t used = frames * frame;
		memmove(buf, buf + used, have - used);
		have -= used;
	}
	close_stream(st);
	if (dump >= 0) close(dump);
	LOGI("guest audio stream closed");
}

/* Capture ('GDI1'): records with AAudio (RECORD_AUDIO) and sends the PCM until the guest
 * closes the connection (its stream in standby). */
static void capture_client(int c, struct gd_audio_header h) {
	AAudioStream *st = open_stream(AAUDIO_DIRECTION_INPUT, h);
	if (!st) return;
	LOGI("guest capture: %u Hz, %u channels", h.rate, h.channels);
	size_t frame = h.channels * 2;
	uint8_t buf[960 * 4];
	for (;;) {
		aaudio_result_t n = AAudioStream_read(st, buf, (int32_t)(sizeof buf / frame), 1000000000LL);
		if (n < 0) break;
		if (n == 0) continue;
		if (send(c, buf, (size_t)n * frame, MSG_NOSIGNAL) < 0) break;
	}
	close_stream(st);
	LOGI("guest capture closed");
}

static void *audio_client(void *arg) {
	int c = (int)(intptr_t)arg;
	struct gd_audio_header h;
	if (recv(c, &h, sizeof h, MSG_WAITALL) == sizeof h && h.bits == 16 && h.channels >= 1 && h.channels <= 2) {
		if (h.magic == 0x31414447) play_client(c, h);           /* 'GDA1' */
		else if (h.magic == 0x31494447) capture_client(c, h);   /* 'GDI1' */
	}
	close(c);
	return NULL;
}

static void *audio_server(void *arg) {
	(void)arg;
	int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	strcpy(a.sun_path, audio_path);
	unlink(audio_path);
	if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof a) < 0 || listen(s, 4) < 0) {
		LOGI("audio socket %s: %s", audio_path, strerror(errno));
		return NULL;
	}
	for (;;) {
		int c = accept4(s, NULL, NULL, SOCK_CLOEXEC);
		if (c < 0) {
			if (errno == EINTR) continue;
			break;
		}
		int rcv = 960 * 4 * 2;
		setsockopt(c, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof rcv);
		pthread_t t;
		if (pthread_create(&t, NULL, audio_client, (void *)(intptr_t)c) == 0) pthread_detach(t);
		else close(c);
	}
	return NULL;
}

JNIEXPORT void JNICALL
Java_io_github_aaron_1gh_guestdroid_Native_startAudio(JNIEnv *env, jclass c, jstring path) {
	static int started;
	if (started) return;
	started = 1;
	const char *p = (*env)->GetStringUTFChars(env, path, NULL);
	strncpy(audio_path, p, sizeof audio_path - 1);
	(*env)->ReleaseStringUTFChars(env, path, p);
	pthread_t t;
	pthread_create(&t, NULL, audio_server, NULL);
	pthread_detach(t);
}

/* ---- graphics buffers for the guest (gd_hostbuf.h) ---- */

#include <dlfcn.h>
#include <sys/stat.h>
#include <android/hardware_buffer.h>
#include "gd_hostbuf.h"

static char gralloc_path[108];

/* Gralloc usage the guest's hwcomposer reads with the CPU (it copies the client target). */
#define USAGE_COMPOSER_CLIENT_TARGET (1ULL << 12)
#define USAGE_VENDOR (0xf0000000ULL | 0xffff000000000000ULL)

typedef struct { int version, num_fds, num_ints; int data[]; } host_native_handle;
static const host_native_handle *(*get_native_handle)(const AHardwareBuffer *);

static int send_reply(int c, const struct gd_hostbuf_reply *r, const int *fds, const int *ints) {
	struct iovec iov[2] = { { (void *)r, sizeof *r }, { (void *)ints, r->num_ints * sizeof(int) } };
	char ctl[CMSG_SPACE(GD_HOSTBUF_MAX_FDS * sizeof(int))];
	struct msghdr m = { .msg_iov = iov, .msg_iovlen = r->num_ints ? 2 : 1 };
	if (r->num_fds) {
		m.msg_control = ctl;
		m.msg_controllen = CMSG_SPACE(r->num_fds * sizeof(int));
		struct cmsghdr *cm = CMSG_FIRSTHDR(&m);
		cm->cmsg_level = SOL_SOCKET;
		cm->cmsg_type = SCM_RIGHTS;
		cm->cmsg_len = CMSG_LEN(r->num_fds * sizeof(int));
		memcpy(CMSG_DATA(cm), fds, r->num_fds * sizeof(int));
	}
	return sendmsg(c, &m, MSG_NOSIGNAL) < 0 ? -1 : 0;
}

static AHardwareBuffer_Desc hostbuf_desc(const struct gd_hostbuf_req *q) {
	AHardwareBuffer_Desc d = { .width = q->width, .height = q->height, .layers = q->layers ? q->layers : 1,
	                           .format = q->format, .usage = q->usage };
	/* The client target is read by the guest's hwcomposer: linear, CPU-readable memory (the
	 * phone's allocator compresses GPU-only buffers). */
	if (d.usage & USAGE_COMPOSER_CLIENT_TARGET) d.usage |= AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN;
	/* IMPLEMENTATION_DEFINED (older guests' camera, video and surface textures) is not an
	 * AHardwareBuffer format: the allocator's usual choice for the usage. */
	if (d.format == 0x22) {
		uint64_t media = AHARDWAREBUFFER_USAGE_VIDEO_ENCODE | (1ULL << 17) /* CAMERA_OUTPUT */ |
		                 (1ULL << 18) /* CAMERA_INPUT */ | (1ULL << 22) /* VIDEO_DECODER */;
		d.format = (d.usage & media) ? AHARDWAREBUFFER_FORMAT_Y8Cb8Cr8_420 : AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
	}
	return d;
}

/* ---- the guest's frames shown directly (GD_HOSTBUF_PRESENT): hwcomposer.gd sends its client
 * targets, which the host allocated; they are shown in a child surface of the guest view, with
 * the guest display's crop and rotation, instead of being copied through the framebuffer. ---- */

/* Client targets the host allocated, by DMA-BUF identity: the description their handles lack. */
struct target { dev_t dev; ino_t ino; AHardwareBuffer_Desc desc; AHardwareBuffer *shown; };
#define MAX_TARGETS 16
static struct target targets[MAX_TARGETS];
static int next_target;
static int (*create_from_handle)(const AHardwareBuffer_Desc *, const void *, int32_t, AHardwareBuffer **);

static void record_target(const host_native_handle *h, const AHardwareBuffer_Desc *d) {
	struct stat st;
	if (h->num_fds < 1 || fstat(h->data[0], &st) < 0) return;
	pthread_mutex_lock(&lock);
	struct target *t = &targets[next_target];
	next_target = (next_target + 1) % MAX_TARGETS;
	if (t->shown && t->shown != direct_buffer) AHardwareBuffer_release(t->shown);
	*t = (struct target){ st.st_dev, st.st_ino, *d, NULL };
	pthread_mutex_unlock(&lock);
}

/* The window's geometry for a buffer of the guest display: the crop shown, the whole window. */
static void direct_geometry(ASurfaceTransaction *t) {
	uint32_t cx = crop_x, cy = crop_y, cw = crop_w, ch = crop_h;
	if (!cw || !ch || cx + cw > fb_w || cy + ch > fb_h) { cx = 0; cy = 0; cw = fb_w; ch = fb_h; }
	ARect src = { (int32_t)cx, (int32_t)cy, (int32_t)(cx + cw), (int32_t)(cy + ch) };
	ARect dst = { 0, 0, ANativeWindow_getWidth(window), ANativeWindow_getHeight(window) };
	ASurfaceTransaction_setGeometry(t, direct_sc, &src, &dst, transform);
}

struct completion {
	pthread_mutex_t m;
	pthread_cond_t c;
	int done, fence;
};

static void on_complete(void *ctx, ASurfaceTransactionStats *stats) {
	struct completion *c = ctx;
	pthread_mutex_lock(&c->m);
	c->fence = direct_sc ? ASurfaceTransactionStats_getPreviousReleaseFenceFd(stats, direct_sc) : -1;
	c->done = 1;
	pthread_cond_signal(&c->c);
	pthread_mutex_unlock(&c->m);
}

/* Shows a client target; its release fence for the buffer shown before (or -1) in *fence. */
static int present(const int *fds, int nfds, const int *ints, int nints, int *fence) {
	*fence = -1;
	struct stat st;
	if (!create_from_handle || nfds < 1 || fstat(fds[0], &st) < 0) return -ENOENT;
	pthread_mutex_lock(&lock);
	struct target *tg = NULL;
	for (int i = 0; i < MAX_TARGETS; i++)
		if (targets[i].dev == st.st_dev && targets[i].ino == st.st_ino && targets[i].desc.width) tg = &targets[i];
	if (!tg || !window || !fb_w) {
		pthread_mutex_unlock(&lock);
		return -ENOENT;
	}
	if (!tg->shown) {
		host_native_handle *h = malloc(sizeof *h + (size_t)(nfds + nints) * sizeof(int));
		h->version = 3 * (int)sizeof(int);
		h->num_fds = nfds;
		h->num_ints = nints;
		memcpy(h->data, fds, (size_t)nfds * sizeof(int));
		memcpy(h->data + nfds, ints, (size_t)nints * sizeof(int));
		/* AHARDWAREBUFFER_CREATE_FROM_HANDLE_METHOD_CLONE (3): its own descriptors */
		if (create_from_handle(&tg->desc, h, 3, &tg->shown) != 0) tg->shown = NULL;
		free(h);
	}
	if (!tg->shown) {
		pthread_mutex_unlock(&lock);
		return -ENOENT;
	}
	if (!direct_sc) direct_sc = ASurfaceControl_createFromWindow(window, "GuestDroid guest display");
	if (!direct_sc) {
		pthread_mutex_unlock(&lock);
		return -ENOENT;
	}
	struct completion c = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, -1 };
	ASurfaceTransaction *t = ASurfaceTransaction_create();
	ASurfaceTransaction_setBuffer(t, direct_sc, tg->shown, -1);
	direct_geometry(t);
	ASurfaceTransaction_setVisibility(t, direct_sc, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
	ASurfaceTransaction_setOnComplete(t, &c, on_complete);
	ASurfaceTransaction_apply(t);
	ASurfaceTransaction_delete(t);
	direct = 1;
	direct_buffer = tg->shown;
	pthread_mutex_unlock(&lock);
	/* Until the host's compositor has taken the frame (the previous buffer is then released). */
	struct timespec until;
	clock_gettime(CLOCK_REALTIME, &until);
	until.tv_nsec += 100 * 1000000L;
	if (until.tv_nsec >= 1000000000L) { until.tv_sec++; until.tv_nsec -= 1000000000L; }
	pthread_mutex_lock(&c.m);
	while (!c.done && pthread_cond_timedwait(&c.c, &c.m, &until) == 0) {
	}
	int timed_out = !c.done;
	*fence = c.fence;
	pthread_mutex_unlock(&c.m);
	if (timed_out) {
		/* The callback still refers to c: wait for it without a limit (it comes with the next frame
		 * the host composes at the latest). */
		pthread_mutex_lock(&c.m);
		while (!c.done) pthread_cond_wait(&c.c, &c.m);
		*fence = c.fence;
		pthread_mutex_unlock(&c.m);
	}
	return 0;
}

/* Frames are no longer shown directly (the window changed, or the guest copies them again). */
static void direct_off_locked(void) {
	if (direct_sc) {
		ASurfaceTransaction *t = ASurfaceTransaction_create();
		ASurfaceTransaction_reparent(t, direct_sc, NULL);
		ASurfaceTransaction_apply(t);
		ASurfaceTransaction_delete(t);
		ASurfaceControl_release(direct_sc);
		direct_sc = NULL;
	}
	direct = 0;
}

/* One request with up to GD_HOSTBUF_MAX_FDS descriptors. */
static int recv_req(int c, struct gd_hostbuf_req *q, int *fds, int *nfds) {
	char ctl[CMSG_SPACE(GD_HOSTBUF_MAX_FDS * sizeof(int))];
	struct iovec iov = { q, sizeof *q };
	struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = ctl, .msg_controllen = sizeof ctl };
	*nfds = 0;
	if (recvmsg(c, &m, MSG_WAITALL | MSG_CMSG_CLOEXEC) != sizeof *q) return -1;
	for (struct cmsghdr *cm = CMSG_FIRSTHDR(&m); cm; cm = CMSG_NXTHDR(&m, cm)) {
		if (cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS) continue;
		int n = (int)((cm->cmsg_len - CMSG_LEN(0)) / sizeof(int));
		for (int i = 0; i < n; i++) {
			int fd;
			memcpy(&fd, CMSG_DATA(cm) + i * sizeof(int), sizeof fd);
			if (*nfds < GD_HOSTBUF_MAX_FDS) fds[(*nfds)++] = fd;
			else close(fd);
		}
	}
	return q->magic == GD_HOSTBUF_MAGIC ? 0 : -1;
}

static void gralloc_client(int c) {
	struct gd_hostbuf_req q;
	int qfds[GD_HOSTBUF_MAX_FDS], nq;
	while (recv_req(c, &q, qfds, &nq) == 0) {
		if (q.op == GD_HOSTBUF_PRESENT) {
			int ints[GD_HOSTBUF_MAX_INTS], fence = -1;
			int ok = q.num_ints <= GD_HOSTBUF_MAX_INTS && (int)q.num_fds == nq &&
			         recv(c, ints, q.num_ints * sizeof(int), MSG_WAITALL) == (ssize_t)(q.num_ints * sizeof(int));
			int err = ok ? present(qfds, nq, ints, (int)q.num_ints, &fence) : -EINVAL;
			for (int i = 0; i < nq; i++) close(qfds[i]);
			if (err) {
				pthread_mutex_lock(&lock);
				if (direct) direct_off_locked();
				pthread_mutex_unlock(&lock);
			}
			struct gd_hostbuf_reply r = { .status = err, .num_fds = fence >= 0 ? 1 : 0 };
			int sent = send_reply(c, &r, fence >= 0 ? &fence : NULL, NULL);
			if (fence >= 0) close(fence);
			if (!ok || sent < 0) break;
			continue;
		}
		for (int i = 0; i < nq; i++) close(qfds[i]);
		AHardwareBuffer_Desc d = hostbuf_desc(&q);
		if (q.op == GD_HOSTBUF_SUPPORTED) {
			struct gd_hostbuf_reply r = { .status = AHardwareBuffer_isSupported(&d) ? 1 : 0 };
			if (send_reply(c, &r, NULL, NULL) < 0) break;
			continue;
		}
		if (q.op != GD_HOSTBUF_ALLOCATE || q.count > 64) break;
		for (uint32_t i = 0; i < q.count; i++) {
			struct gd_hostbuf_reply r = { 0 };
			AHardwareBuffer *b = NULL;
			const host_native_handle *h = NULL;
			int err = AHardwareBuffer_allocate(&d, &b);
			if (err && (d.usage & USAGE_VENDOR)) {
				/* The phone's allocator may refuse vendor bits from an app: without them. */
				AHardwareBuffer_Desc plain = d;
				plain.usage &= ~USAGE_VENDOR;
				err = AHardwareBuffer_allocate(&plain, &b);
			}
			if (err == 0) h = get_native_handle(b);
			if (h && h->num_fds <= GD_HOSTBUF_MAX_FDS && h->num_ints <= GD_HOSTBUF_MAX_INTS) {
				AHardwareBuffer_Desc o;
				AHardwareBuffer_describe(b, &o);
				r.stride = o.stride;
				if (d.usage & USAGE_COMPOSER_CLIENT_TARGET) record_target(h, &o);
				r.num_fds = (uint32_t)h->num_fds;
				r.num_ints = (uint32_t)h->num_ints;
				if (send_reply(c, &r, h->data, h->data + h->num_fds) < 0) err = -EPIPE;
			} else {
				if (err == 0) err = -EINVAL;
				LOGI("guest buffer %ux%u format %u usage %#llx: %d", d.width, d.height, d.format,
				     (unsigned long long)d.usage, err);
				r.status = err < 0 ? err : -ENOMEM;
				send_reply(c, &r, NULL, NULL);
			}
			/* The guest holds the buffer through the descriptors it received. */
			if (b) AHardwareBuffer_release(b);
			if (err == -EPIPE) return;
		}
	}
}

static void *gralloc_client_thread(void *arg) {
	int c = (int)(intptr_t)arg;
	gralloc_client(c);
	close(c);
	return NULL;
}

static void *gralloc_server(void *arg) {
	(void)arg;
	int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	strcpy(a.sun_path, gralloc_path);
	unlink(gralloc_path);
	if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof a) < 0 || listen(s, 8) < 0) {
		LOGI("gralloc socket %s: %s", gralloc_path, strerror(errno));
		return NULL;
	}
	for (;;) {
		int c = accept4(s, NULL, NULL, SOCK_CLOEXEC);
		if (c < 0) {
			if (errno == EINTR) continue;
			break;
		}
		pthread_t t;
		if (pthread_create(&t, NULL, gralloc_client_thread, (void *)(intptr_t)c) == 0) pthread_detach(t);
		else close(c);
	}
	return NULL;
}

/* Starts the buffer service; false when the platform has no AHardwareBuffer_getNativeHandle. */
JNIEXPORT jboolean JNICALL
Java_io_github_aaron_1gh_guestdroid_Native_startGralloc(JNIEnv *env, jclass c, jstring path) {
	static int started;
	if (started) return JNI_TRUE;
	void *nw = dlopen("libnativewindow.so", RTLD_NOW);
	get_native_handle = nw ? dlsym(nw, "AHardwareBuffer_getNativeHandle") : NULL;
	create_from_handle = nw ? dlsym(nw, "AHardwareBuffer_createFromHandle") : NULL; /* for direct frames */
	if (!get_native_handle) {
		LOGI("AHardwareBuffer_getNativeHandle: %s", dlerror());
		return JNI_FALSE;
	}
	started = 1;
	const char *p = (*env)->GetStringUTFChars(env, path, NULL);
	strncpy(gralloc_path, p, sizeof gralloc_path - 1);
	(*env)->ReleaseStringUTFChars(env, path, p);
	pthread_t t;
	pthread_create(&t, NULL, gralloc_server, NULL);
	pthread_detach(t);
	return JNI_TRUE;
}

/* ---- system image extraction (ext4.c) ---- */

#include "ext4.h"

static struct ext4_progress extract_progress;

JNIEXPORT jstring JNICALL
Java_io_github_aaron_1gh_guestdroid_Native_extractExt4(JNIEnv *env, jclass c, jstring image, jlong offset, jstring dest) {
	const char *img = (*env)->GetStringUTFChars(env, image, NULL);
	const char *dst = (*env)->GetStringUTFChars(env, dest, NULL);
	char err[256] = "";
	memset((void *)&extract_progress, 0, sizeof extract_progress);
	int r = ext4_extract(img, (uint64_t)offset, dst, &extract_progress, err, sizeof err);
	(*env)->ReleaseStringUTFChars(env, image, img);
	(*env)->ReleaseStringUTFChars(env, dest, dst);
	return r == 0 ? NULL : (*env)->NewStringUTF(env, err[0] ? err : "extraction failed");
}

JNIEXPORT jlong JNICALL
Java_io_github_aaron_1gh_guestdroid_Native_extractedBytes(JNIEnv *env, jclass c) {
	return (jlong)extract_progress.bytes;
}

JNIEXPORT void JNICALL
Java_io_github_aaron_1gh_guestdroid_Native_cancelExtract(JNIEnv *env, jclass c) {
	extract_progress.cancel = 1;
}
