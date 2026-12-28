/*
 * audio.primary.gd: guest audio HAL (Android 7.1 ABI). Playback goes as 48 kHz stereo 16-bit
 * PCM over the Unix socket /dev/gdaudio to the GuestDroid app, which plays it with AAudio (16-bit,
 * one or two channels, the sample rate AudioFlinger asks for: some versions do not retry with a
 * suggested configuration).
 * The socket's small buffer paces the writes; without a connection, writes take the time
 * their audio would take. Capture: 16-bit PCM read from a connection of its own
 * (the app records with AAudio); silence while there is none or nothing arrives in time.
 */
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>

#include <hardware/audio.h>
#include <hardware/hardware.h>

#define SOCKET_PATH "/dev/gdaudio"
#define RATE 48000 /* when AudioFlinger leaves it to the HAL */
#define PERIOD_FRAMES(rate) (((rate) / 50 + 15) & ~15u) /* 20 ms, a multiple of 16 frames (AudioMixer) */
#define LATENCY_MS 60

/* Built with Android 7.1's headers; later audio frameworks read function pointers added after
 * these structures (and check them for NULL), so zeroed space follows each. */
#define NEWER_FIELDS 1024

struct gd_stream_out {
	struct audio_stream_out stream;
	char newer[NEWER_FIELDS];
	pthread_mutex_t lock;
	uint32_t rate, channels;
	int sock;
	int standby;
	uint64_t frames;
	struct timespec next_retry;
};

/* Sent once per connection, before the PCM data. */
struct gd_audio_header {
	uint32_t magic; /* 'GDA1' */
	uint32_t rate, channels, bits;
};

static int64_t now_ns(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void out_connect(struct gd_stream_out *out) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	if (ts.tv_sec < out->next_retry.tv_sec) return;
	out->next_retry.tv_sec = ts.tv_sec + 1;
	int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (s < 0) return;
	int sndbuf = (int)(PERIOD_FRAMES(out->rate) * out->channels * 2 * 2);
	setsockopt(s, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof sndbuf);
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	strcpy(a.sun_path, SOCKET_PATH);
	struct gd_audio_header h = { 0x31414447, out->rate, out->channels, 16 };
	if (connect(s, (struct sockaddr *)&a, sizeof a) < 0 || send(s, &h, sizeof h, MSG_NOSIGNAL) != sizeof h) {
		close(s);
		return;
	}
	out->sock = s;
}

#define OUT(s) ((const struct gd_stream_out *)(s))
static uint32_t out_get_sample_rate(const struct audio_stream *s) { return OUT(s)->rate; }
static int out_set_sample_rate(struct audio_stream *s, uint32_t rate) { return rate == OUT(s)->rate ? 0 : -ENOSYS; }
static size_t out_get_buffer_size(const struct audio_stream *s) { return PERIOD_FRAMES(OUT(s)->rate) * OUT(s)->channels * 2; }
static audio_channel_mask_t out_get_channels(const struct audio_stream *s) {
	return OUT(s)->channels == 1 ? AUDIO_CHANNEL_OUT_MONO : AUDIO_CHANNEL_OUT_STEREO;
}
static audio_format_t out_get_format(const struct audio_stream *s) { return AUDIO_FORMAT_PCM_16_BIT; }
static int out_set_format(struct audio_stream *s, audio_format_t f) { return f == AUDIO_FORMAT_PCM_16_BIT ? 0 : -ENOSYS; }
static int out_dump(const struct audio_stream *s, int fd) { return 0; }
static audio_devices_t out_get_device(const struct audio_stream *s) { return AUDIO_DEVICE_OUT_SPEAKER; }
static int out_set_device(struct audio_stream *s, audio_devices_t d) { return 0; }
static int out_set_parameters(struct audio_stream *s, const char *kv) { return 0; }
static char *out_get_parameters(const struct audio_stream *s, const char *keys) { return strdup(""); }
static int out_add_audio_effect(const struct audio_stream *s, effect_handle_t e) { return 0; }
static int out_remove_audio_effect(const struct audio_stream *s, effect_handle_t e) { return 0; }
static uint32_t out_get_latency(const struct audio_stream_out *s) { return LATENCY_MS; }
static int out_set_volume(struct audio_stream_out *s, float l, float r) { return -ENOSYS; }

static int out_standby(struct audio_stream *s) {
	struct gd_stream_out *out = (struct gd_stream_out *)s;
	pthread_mutex_lock(&out->lock);
	out->standby = 1;
	pthread_mutex_unlock(&out->lock);
	return 0;
}

static ssize_t out_write(struct audio_stream_out *s, const void *buffer, size_t bytes) {
	struct gd_stream_out *out = (struct gd_stream_out *)s;
	int64_t start = now_ns();
	pthread_mutex_lock(&out->lock);
	out->standby = 0;
	if (out->sock < 0) out_connect(out);
	int sent = 0;
	if (out->sock >= 0) {
		size_t off = 0;
		while (off < bytes) {
			ssize_t n = send(out->sock, (const char *)buffer + off, bytes - off, MSG_NOSIGNAL);
			if (n <= 0) {
				if (n < 0 && errno == EINTR) continue;
				close(out->sock);
				out->sock = -1;
				break;
			}
			off += (size_t)n;
		}
		sent = off == bytes;
	}
	size_t frame = out->channels * 2;
	out->frames += bytes / frame;
	pthread_mutex_unlock(&out->lock);
	if (!sent) {
		/* Keep real-time pacing without a consumer. */
		int64_t duration = (int64_t)(bytes / frame) * 1000000000LL / out->rate;
		int64_t left = duration - (now_ns() - start);
		if (left > 0) {
			struct timespec ts = { left / 1000000000LL, left % 1000000000LL };
			nanosleep(&ts, NULL);
		}
	}
	return (ssize_t)bytes;
}

static int out_get_render_position(const struct audio_stream_out *s, uint32_t *dsp_frames) {
	struct gd_stream_out *out = (struct gd_stream_out *)s;
	*dsp_frames = (uint32_t)out->frames;
	return 0;
}

static int out_get_next_write_timestamp(const struct audio_stream_out *s, int64_t *ts) { return -ENOSYS; }

static int out_get_presentation_position(const struct audio_stream_out *s, uint64_t *frames, struct timespec *ts) {
	struct gd_stream_out *out = (struct gd_stream_out *)s;
	uint64_t latency = (uint64_t)out->rate * LATENCY_MS / 1000;
	*frames = out->frames > latency ? out->frames - latency : 0;
	clock_gettime(CLOCK_MONOTONIC, ts);
	return 0;
}

static int adev_open_output_stream(struct audio_hw_device *dev, audio_io_handle_t handle,
                                   audio_devices_t devices, audio_output_flags_t flags,
                                   struct audio_config *config, struct audio_stream_out **stream_out,
                                   const char *address) {
	if (config->format != AUDIO_FORMAT_DEFAULT && config->format != AUDIO_FORMAT_PCM_16_BIT) {
		config->format = AUDIO_FORMAT_PCM_16_BIT;
		return -EINVAL;
	}
	if ((config->sample_rate && (config->sample_rate < 8000 || config->sample_rate > 192000)) ||
	    (config->channel_mask && config->channel_mask != AUDIO_CHANNEL_OUT_STEREO &&
	     config->channel_mask != AUDIO_CHANNEL_OUT_MONO)) {
		/* AudioFlinger may retry with the suggested configuration. */
		config->sample_rate = RATE;
		config->channel_mask = AUDIO_CHANNEL_OUT_STEREO;
		config->format = AUDIO_FORMAT_PCM_16_BIT;
		return -EINVAL;
	}
	if (!config->sample_rate) config->sample_rate = RATE;
	if (!config->channel_mask) config->channel_mask = AUDIO_CHANNEL_OUT_STEREO;
	config->format = AUDIO_FORMAT_PCM_16_BIT;

	struct gd_stream_out *out = calloc(1, sizeof *out);
	if (!out) return -ENOMEM;
	out->rate = config->sample_rate;
	out->channels = config->channel_mask == AUDIO_CHANNEL_OUT_MONO ? 1 : 2;
	pthread_mutex_init(&out->lock, NULL);
	out->sock = -1;
	out->standby = 1;
	struct audio_stream *c = &out->stream.common;
	c->get_sample_rate = out_get_sample_rate;
	c->set_sample_rate = out_set_sample_rate;
	c->get_buffer_size = out_get_buffer_size;
	c->get_channels = out_get_channels;
	c->get_format = out_get_format;
	c->set_format = out_set_format;
	c->standby = out_standby;
	c->dump = out_dump;
	c->get_device = out_get_device;
	c->set_device = out_set_device;
	c->set_parameters = out_set_parameters;
	c->get_parameters = out_get_parameters;
	c->add_audio_effect = out_add_audio_effect;
	c->remove_audio_effect = out_remove_audio_effect;
	out->stream.get_latency = out_get_latency;
	out->stream.set_volume = out_set_volume;
	out->stream.write = out_write;
	out->stream.get_render_position = out_get_render_position;
	out->stream.get_next_write_timestamp = out_get_next_write_timestamp;
	out->stream.get_presentation_position = out_get_presentation_position;
	*stream_out = &out->stream;
	return 0;
}

static void adev_close_output_stream(struct audio_hw_device *dev, struct audio_stream_out *stream) {
	struct gd_stream_out *out = (struct gd_stream_out *)stream;
	if (out->sock >= 0) close(out->sock);
	pthread_mutex_destroy(&out->lock);
	free(out);
}

/* ---- capture ---- */


struct gd_stream_in {
	struct audio_stream_in stream;
	char newer[NEWER_FIELDS];
	pthread_mutex_t lock;
	int sock;
	uint64_t frames;
	struct timespec next_retry;
	uint32_t rate, channels;
	uint8_t carry[4]; /* the start of a frame a read ended in */
	size_t ncarry;
};

static void in_connect(struct gd_stream_in *in) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	if (ts.tv_sec < in->next_retry.tv_sec) return;
	in->next_retry.tv_sec = ts.tv_sec + 1;
	int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (s < 0) return;
	struct timeval tv = { 0, 200000 };
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	strcpy(a.sun_path, SOCKET_PATH);
	struct gd_audio_header h = { 0x31494447 /* 'GDI1' */, in->rate, in->channels, 16 };
	if (connect(s, (struct sockaddr *)&a, sizeof a) < 0 || send(s, &h, sizeof h, MSG_NOSIGNAL) != sizeof h) {
		close(s);
		return;
	}
	in->sock = s;
	in->ncarry = 0;
}

#define IN(s) ((const struct gd_stream_in *)(s))
static uint32_t in_get_sample_rate(const struct audio_stream *s) { return IN(s)->rate; }
static int in_set_sample_rate(struct audio_stream *s, uint32_t rate) { return rate == IN(s)->rate ? 0 : -ENOSYS; }
static size_t in_get_buffer_size(const struct audio_stream *s) { return PERIOD_FRAMES(IN(s)->rate) * IN(s)->channels * 2; }
static audio_channel_mask_t in_get_channels(const struct audio_stream *s) {
	return IN(s)->channels == 1 ? AUDIO_CHANNEL_IN_MONO : AUDIO_CHANNEL_IN_STEREO;
}
static audio_format_t in_get_format(const struct audio_stream *s) { return AUDIO_FORMAT_PCM_16_BIT; }
static int in_set_format(struct audio_stream *s, audio_format_t f) { return f == AUDIO_FORMAT_PCM_16_BIT ? 0 : -ENOSYS; }
static int in_dump(const struct audio_stream *s, int fd) { return 0; }
static audio_devices_t in_get_device(const struct audio_stream *s) { return AUDIO_DEVICE_IN_BUILTIN_MIC; }
static int in_set_device(struct audio_stream *s, audio_devices_t d) { return 0; }
static int in_set_parameters(struct audio_stream *s, const char *kv) { return 0; }
static char *in_get_parameters(const struct audio_stream *s, const char *keys) { return strdup(""); }
static int in_add_audio_effect(const struct audio_stream *s, effect_handle_t e) { return 0; }
static int in_remove_audio_effect(const struct audio_stream *s, effect_handle_t e) { return 0; }
static int in_set_gain(struct audio_stream_in *s, float gain) { return 0; }
static uint32_t in_get_input_frames_lost(struct audio_stream_in *s) { return 0; }

/* Standby ends the connection, so the app stops recording. */
static int in_standby(struct audio_stream *s) {
	struct gd_stream_in *in = (struct gd_stream_in *)s;
	pthread_mutex_lock(&in->lock);
	if (in->sock >= 0) close(in->sock);
	in->sock = -1;
	in->next_retry.tv_sec = 0;
	pthread_mutex_unlock(&in->lock);
	return 0;
}

static ssize_t in_read(struct audio_stream_in *s, void *buffer, size_t bytes) {
	struct gd_stream_in *in = (struct gd_stream_in *)s;
	int64_t start = now_ns();
	size_t got = 0;
	pthread_mutex_lock(&in->lock);
	if (in->sock < 0) in_connect(in);
	if (in->sock >= 0 && in->ncarry) {
		memcpy(buffer, in->carry, in->ncarry);
		got = in->ncarry;
		in->ncarry = 0;
	}
	while (in->sock >= 0 && got < bytes) {
		ssize_t n = recv(in->sock, (char *)buffer + got, bytes - got, 0);
		if (n > 0) { got += (size_t)n; continue; }
		if (n < 0 && errno == EINTR) continue;
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break; /* nothing in time */
		close(in->sock);
		in->sock = -1;
	}
	size_t frame = in->channels * 2;
	in->frames += bytes / frame;
	/* A partial frame waits for the rest (the stream stays aligned). */
	in->ncarry = in->sock >= 0 ? got % frame : 0;
	got -= got % frame;
	memcpy(in->carry, (char *)buffer + got, in->ncarry);
	pthread_mutex_unlock(&in->lock);
	if (got < bytes) {
		memset((char *)buffer + got, 0, bytes - got);
		int64_t duration = (int64_t)(bytes / frame) * 1000000000LL / in->rate;
		int64_t left = duration - (now_ns() - start);
		if (left > 0) {
			struct timespec ts = { left / 1000000000LL, left % 1000000000LL };
			nanosleep(&ts, NULL);
		}
	}
	return (ssize_t)bytes;
}

static int in_get_capture_position(const struct audio_stream_in *s, int64_t *frames, int64_t *time) {
	struct gd_stream_in *in = (struct gd_stream_in *)s;
	*frames = (int64_t)in->frames;
	*time = now_ns();
	return 0;
}

static int adev_set_parameters(struct audio_hw_device *dev, const char *kv) { return 0; }
static char *adev_get_parameters(const struct audio_hw_device *dev, const char *keys) { return strdup(""); }
static int adev_init_check(const struct audio_hw_device *dev) { return 0; }
static int adev_set_voice_volume(struct audio_hw_device *dev, float v) { return 0; }
static int adev_set_master_volume(struct audio_hw_device *dev, float v) { return -ENOSYS; }
static int adev_get_master_volume(struct audio_hw_device *dev, float *v) { return -ENOSYS; }
static int adev_set_master_mute(struct audio_hw_device *dev, bool m) { return -ENOSYS; }
static int adev_get_master_mute(struct audio_hw_device *dev, bool *m) { return -ENOSYS; }
static int adev_set_mode(struct audio_hw_device *dev, audio_mode_t mode) { return 0; }
static int adev_set_mic_mute(struct audio_hw_device *dev, bool state) { return 0; }
static int adev_get_mic_mute(const struct audio_hw_device *dev, bool *state) { *state = false; return 0; }
static size_t adev_get_input_buffer_size(const struct audio_hw_device *dev, const struct audio_config *c) {
	return PERIOD_FRAMES(c->sample_rate ? c->sample_rate : RATE) * (c->channel_mask == AUDIO_CHANNEL_IN_STEREO ? 4 : 2);
}

static int adev_open_input_stream(struct audio_hw_device *dev, audio_io_handle_t handle, audio_devices_t devices,
                                  struct audio_config *config, struct audio_stream_in **stream_in,
                                  audio_input_flags_t flags, const char *address, audio_source_t source) {
	if ((config->format != AUDIO_FORMAT_DEFAULT && config->format != AUDIO_FORMAT_PCM_16_BIT) ||
	    (config->sample_rate && (config->sample_rate < 8000 || config->sample_rate > 192000)) ||
	    (config->channel_mask && config->channel_mask != AUDIO_CHANNEL_IN_MONO &&
	     config->channel_mask != AUDIO_CHANNEL_IN_STEREO)) {
		/* AudioFlinger may retry with the suggested configuration. */
		config->sample_rate = RATE;
		config->channel_mask = AUDIO_CHANNEL_IN_MONO;
		config->format = AUDIO_FORMAT_PCM_16_BIT;
		return -EINVAL;
	}
	if (!config->sample_rate) config->sample_rate = RATE;
	if (!config->channel_mask) config->channel_mask = AUDIO_CHANNEL_IN_MONO;
	config->format = AUDIO_FORMAT_PCM_16_BIT;
	struct gd_stream_in *in = calloc(1, sizeof *in);
	if (!in) return -ENOMEM;
	in->rate = config->sample_rate;
	in->channels = config->channel_mask == AUDIO_CHANNEL_IN_STEREO ? 2 : 1;
	pthread_mutex_init(&in->lock, NULL);
	in->sock = -1;
	struct audio_stream *c = &in->stream.common;
	c->get_sample_rate = in_get_sample_rate;
	c->set_sample_rate = in_set_sample_rate;
	c->get_buffer_size = in_get_buffer_size;
	c->get_channels = in_get_channels;
	c->get_format = in_get_format;
	c->set_format = in_set_format;
	c->standby = in_standby;
	c->dump = in_dump;
	c->get_device = in_get_device;
	c->set_device = in_set_device;
	c->set_parameters = in_set_parameters;
	c->get_parameters = in_get_parameters;
	c->add_audio_effect = in_add_audio_effect;
	c->remove_audio_effect = in_remove_audio_effect;
	in->stream.set_gain = in_set_gain;
	in->stream.read = in_read;
	in->stream.get_input_frames_lost = in_get_input_frames_lost;
	in->stream.get_capture_position = in_get_capture_position;
	*stream_in = &in->stream;
	return 0;
}

static void adev_close_input_stream(struct audio_hw_device *dev, struct audio_stream_in *stream) {
	struct gd_stream_in *in = (struct gd_stream_in *)stream;
	if (in->sock >= 0) close(in->sock);
	pthread_mutex_destroy(&in->lock);
	free(in);
}
static int adev_dump(const audio_hw_device_t *dev, int fd) { return 0; }

static int adev_close(hw_device_t *device) {
	free(device);
	return 0;
}

static int adev_open(const hw_module_t *module, const char *name, hw_device_t **device) {
	if (strcmp(name, AUDIO_HARDWARE_INTERFACE) != 0) return -EINVAL;
	struct audio_hw_device *adev = calloc(1, sizeof *adev + NEWER_FIELDS);
	if (!adev) return -ENOMEM;
	adev->common.tag = HARDWARE_DEVICE_TAG;
	adev->common.version = AUDIO_DEVICE_API_VERSION_2_0;
	adev->common.module = (struct hw_module_t *)module;
	adev->common.close = adev_close;
	adev->init_check = adev_init_check;
	adev->set_voice_volume = adev_set_voice_volume;
	adev->set_master_volume = adev_set_master_volume;
	adev->get_master_volume = adev_get_master_volume;
	adev->set_master_mute = adev_set_master_mute;
	adev->get_master_mute = adev_get_master_mute;
	adev->set_mode = adev_set_mode;
	adev->set_mic_mute = adev_set_mic_mute;
	adev->get_mic_mute = adev_get_mic_mute;
	adev->set_parameters = adev_set_parameters;
	adev->get_parameters = adev_get_parameters;
	adev->get_input_buffer_size = adev_get_input_buffer_size;
	adev->open_output_stream = adev_open_output_stream;
	adev->close_output_stream = adev_close_output_stream;
	adev->open_input_stream = adev_open_input_stream;
	adev->close_input_stream = adev_close_input_stream;
	adev->dump = adev_dump;
	*device = &adev->common;
	return 0;
}

static struct hw_module_methods_t hal_module_methods = { .open = adev_open };

__attribute__((visibility("default")))
struct audio_module HAL_MODULE_INFO_SYM = {
	.common = {
		.tag = HARDWARE_MODULE_TAG,
		.module_api_version = AUDIO_MODULE_API_VERSION_0_1,
		.hal_api_version = HARDWARE_HAL_API_VERSION,
		.id = AUDIO_HARDWARE_MODULE_ID,
		.name = "GuestDroid audio HAL",
		.author = "GuestDroid",
		.methods = &hal_module_methods,
	},
};
