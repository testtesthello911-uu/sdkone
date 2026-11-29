/**
 * @file audio_aaudio.c  Android AAudio driver, voice-communication tuned
 *
 * v14 (SoftDial v5.19).  The low-latency path OpenSL ES cannot give:
 * AAudio talks to the HAL through the MMAP/fast-mixer path, so the
 * mouth-to-ear delay is a couple of bursts (2-4 ms each at 48 kHz)
 * instead of OpenSL's queue depth plus AudioFlinger's mixer slice.
 * On a phone that is already warm the difference is the difference
 * between a call that feels live and one that feels like a walkie-talkie.
 *
 *   recorder — input preset AAUDIO_INPUT_PRESET_VOICE_COMMUNICATION (7),
 *              which routes capture through the device's hardware/HAL
 *              AEC + NS + AGC voice path, exactly like sles_vc's
 *              VOICE_COMMUNICATION preset.
 *   player   — usage AAUDIO_USAGE_VOICE_COMMUNICATION + content
 *              AAUDIO_CONTENT_TYPE_SPEECH, so playback uses the
 *              voice-call volume/routing domain (matches
 *              AudioManager.MODE_IN_COMMUNICATION).
 *
 * Registered with mdt_ausrc_register()/mdt_auplay_register() as
 * "aaudio"; src/audio/device.c tries it first and falls back to
 * "sles_vc".  If it cannot initialise, calls use the silent device
 * until the app supplies its own (medut_audio_use_external()).
 *
 * Loading: libaaudio.so does not exist in the android-24 sysroot and
 * minSdk is 24, so every AAudio symbol is resolved at runtime with
 * dlsym() and nothing links against libaaudio at build time.  On
 * Android < 26 the dlopen fails and the driver simply does not
 * register — the fallback in device.c covers it.  The build therefore
 * needs no AAudio header either: the handful of enums and function
 * prototypes used here are declared locally (they are stable ABI
 * since API 26).
 *
 * Sample rate: the stream is opened at the rate the stack asks for and
 * the negotiated rate is checked after open.  A device that will only
 * give a different rate makes this driver refuse (ENODEV) so the
 * caller falls back to sles_vc — the stack's filters and codecs are
 * fixed-rate per stream and a silent resample would break them.
 *
 * Frame size: AAudio delivers one burst per data callback (typically
 * 96-192 frames at 48 kHz, 2-4 ms), not the 10 ms slices OpenSL
 * queues.  The stack's aubuf accepts any sampc, so bursts are handed
 * straight through; accumulating them to 10 ms would throw away the
 * latency this driver exists for.  Buffer depth is the configured
 * audio latency (v14 G5, defaults 160 ms play / 100 ms rec):
 * setBufferSizeInFrames sizes the stream to it, burst-rounded,
 * never below two bursts.
 *
 * Disconnects: an AAudio stream dies on route change (headset plug,
 * Bluetooth, focus loss) and reports it on the error callback.  The
 * error callback spawns a restart thread that closes and reopens the
 * stream with the same parameters — the stack keeps its ausrc/auplay
 * handles throughout, so the call survives.  A restart that fails
 * leaves the direction silent and logs once, like the sles_vc
 * restart-failure path.
 */

#include <dlfcn.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <re.h>
#include <rem.h>
#include "../../src/core/medut_internal.h"
#include "../../src/core/mdt.h"

/* ── AAudio ABI (API 26, stable; declared locally — no NDK header) ─────── */

/* Forward declaration: bsdk_aaudio_init() calls this on dlopen failure
 * before its definition below.  Without it the call is an implicit
 * declaration — a warning on the NDK clang build, an error under
 * -Werror=implicit-function-declaration (the class of bug that
 * killed CI attempt 1). */
void bsdk_aaudio_close(void);

typedef int32_t aaudio_result_t;
typedef int32_t aaudio_direction_t;
typedef int32_t aaudio_format_t;
typedef int32_t aaudio_sharing_mode_t;
typedef int32_t aaudio_performance_mode_t;
typedef int32_t aaudio_usage_t;
typedef int32_t aaudio_content_type_t;
typedef int32_t aaudio_input_preset_t;
typedef int32_t aaudio_stream_state_t;
typedef int32_t aaudio_data_callback_result_t;

#define AAUDIO_OK                              0
#define AAUDIO_ERROR_DISCONNECTED              (-998)
#define AAUDIO_DIRECTION_OUTPUT                0
#define AAUDIO_DIRECTION_INPUT                 1
#define AAUDIO_FORMAT_PCM_I16                  1
#define AAUDIO_SHARING_MODE_SHARED             1
#define AAUDIO_PERFORMANCE_MODE_LOW_LATENCY     10
#define AAUDIO_USAGE_VOICE_COMMUNICATION       2
#define AAUDIO_CONTENT_TYPE_SPEECH             1
#define AAUDIO_INPUT_PRESET_VOICE_COMMUNICATION 7
#define AAUDIO_CALLBACK_RESULT_CONTINUE        0
#define AAUDIO_CALLBACK_RESULT_STOP            1

struct AAudioStream;
struct AAudioStreamBuilder;

typedef aaudio_data_callback_result_t
	(*AAudioStream_dataCallback)(struct AAudioStream *stream,
				     void *userData, void *audioData,
				     int32_t numFrames);
typedef void (*AAudioStream_errorCallback)(struct AAudioStream *stream,
					   void *userData,
					   aaudio_result_t error);

static aaudio_result_t (*p_AAudio_createStreamBuilder)
	(struct AAudioStreamBuilder **builder);
static void (*p_AAudioStreamBuilder_delete)
	(struct AAudioStreamBuilder *builder);
static void (*p_AAudioStreamBuilder_setDirection)
	(struct AAudioStreamBuilder *builder, aaudio_direction_t direction);
static void (*p_AAudioStreamBuilder_setSharingMode)
	(struct AAudioStreamBuilder *builder, aaudio_sharing_mode_t mode);
static void (*p_AAudioStreamBuilder_setPerformanceMode)
	(struct AAudioStreamBuilder *builder, aaudio_performance_mode_t mode);
static void (*p_AAudioStreamBuilder_setSampleRate)
	(struct AAudioStreamBuilder *builder, int32_t sampleRate);
static void (*p_AAudioStreamBuilder_setChannelCount)
	(struct AAudioStreamBuilder *builder, int32_t channelCount);
static void (*p_AAudioStreamBuilder_setFormat)
	(struct AAudioStreamBuilder *builder, aaudio_format_t format);
static void (*p_AAudioStreamBuilder_setDataCallback)
	(struct AAudioStreamBuilder *builder,
	 AAudioStream_dataCallback callback, void *userData);
static void (*p_AAudioStreamBuilder_setErrorCallback)
	(struct AAudioStreamBuilder *builder,
	 AAudioStream_errorCallback callback, void *userData);
static void (*p_AAudioStreamBuilder_setUsage)
	(struct AAudioStreamBuilder *builder, aaudio_usage_t usage);
static void (*p_AAudioStreamBuilder_setContentType)
	(struct AAudioStreamBuilder *builder,
	 aaudio_content_type_t contentType);
static void (*p_AAudioStreamBuilder_setInputPreset)
	(struct AAudioStreamBuilder *builder,
	 aaudio_input_preset_t inputPreset);
static aaudio_result_t (*p_AAudioStreamBuilder_openStream)
	(struct AAudioStreamBuilder *builder, struct AAudioStream **stream);
static aaudio_result_t (*p_AAudioStream_close)
	(struct AAudioStream *stream);
static aaudio_result_t (*p_AAudioStream_requestStart)
	(struct AAudioStream *stream);
static aaudio_result_t (*p_AAudioStream_requestStop)
	(struct AAudioStream *stream);
static int32_t (*p_AAudioStream_getSampleRate)
	(struct AAudioStream *stream);
static int32_t (*p_AAudioStream_getChannelCount)
	(struct AAudioStream *stream);
static int32_t (*p_AAudioStream_getFramesPerBurst)
	(struct AAudioStream *stream);
static aaudio_result_t (*p_AAudioStream_setBufferSizeInFrames)
	(struct AAudioStream *stream, int32_t numFrames);

static void *s_aaudio_lib = NULL;
static struct mdt_ausrc  *s_ausrc  = NULL;
static struct mdt_auplay *s_auplay = NULL;

#define AAUDIO_SYM(name) \
	do { \
		*(void **)(&p_##name) = dlsym(s_aaudio_lib, #name); \
		if (!p_##name) \
			goto fail; \
	} while (0)

static int aaudio_load(void)
{
	if (s_aaudio_lib)
		return 0;

	s_aaudio_lib = dlopen("libaaudio.so", RTLD_NOW | RTLD_LOCAL);
	if (!s_aaudio_lib)
		return ENODEV;

	AAUDIO_SYM(AAudio_createStreamBuilder);
	AAUDIO_SYM(AAudioStreamBuilder_delete);
	AAUDIO_SYM(AAudioStreamBuilder_setDirection);
	AAUDIO_SYM(AAudioStreamBuilder_setSharingMode);
	AAUDIO_SYM(AAudioStreamBuilder_setPerformanceMode);
	AAUDIO_SYM(AAudioStreamBuilder_setSampleRate);
	AAUDIO_SYM(AAudioStreamBuilder_setChannelCount);
	AAUDIO_SYM(AAudioStreamBuilder_setFormat);
	AAUDIO_SYM(AAudioStreamBuilder_setDataCallback);
	AAUDIO_SYM(AAudioStreamBuilder_setErrorCallback);
	AAUDIO_SYM(AAudioStreamBuilder_setUsage);
	AAUDIO_SYM(AAudioStreamBuilder_setContentType);
	AAUDIO_SYM(AAudioStreamBuilder_setInputPreset);
	AAUDIO_SYM(AAudioStreamBuilder_openStream);
	AAUDIO_SYM(AAudioStream_close);
	AAUDIO_SYM(AAudioStream_requestStart);
	AAUDIO_SYM(AAudioStream_requestStop);
	AAUDIO_SYM(AAudioStream_getSampleRate);
	AAUDIO_SYM(AAudioStream_getChannelCount);
	AAUDIO_SYM(AAudioStream_getFramesPerBurst);
	AAUDIO_SYM(AAudioStream_setBufferSizeInFrames);

	return 0;

fail:
	dlclose(s_aaudio_lib);
	s_aaudio_lib = NULL;
	return ENODEV;
}

/* ── Recorder ────────────────────────────────────────────────────────────── */

struct mdt_ausrc_st {
	mdt_ausrc_read_h *rh;
	void         *arg;
	struct mdt_ausrc_prm prm;
	bool          first_frame;   /* logged once — see rec_callback */

	struct AAudioStream *stream;
	pthread_t restart_thread;
	bool      restart_pending;
	bool      restart_started;   /* join the thread in the destructor */
	bool      restart_joined;
	bool      dead;              /* stream closed, restart failed */
};

static int open_recorder(struct mdt_ausrc_st *st);

static aaudio_data_callback_result_t rec_callback(
		struct AAudioStream *stream, void *userData,
		void *audioData, int32_t numFrames)
{
	struct mdt_ausrc_st *st = userData;
	struct auframe af;
	(void)stream;

	if (!st || st->dead || numFrames <= 0)
		return AAUDIO_CALLBACK_RESULT_CONTINUE;

	if (!st->first_frame) {
		st->first_frame = true;
		MDT_INFO("aaudio: capture delivering (%u Hz, %u ch, "
			 "%d frames/callback)\n",
			 st->prm.srate, st->prm.ch, (int)numFrames);
	}

	auframe_init(&af, AUFMT_S16LE, audioData,
		     (size_t)numFrames * st->prm.ch,
		     st->prm.srate, st->prm.ch);
	af.timestamp = tmr_jiffies_usec();

	st->rh(&af, st->arg);

	return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

static void *rec_restart_thread(void *arg)
{
	struct mdt_ausrc_st *st = arg;

	/* The error callback runs on an AAudio thread; reopening there
	 * would deadlock the stream teardown.  Do it here. */
	if (st->stream) {
		(void)p_AAudioStream_close(st->stream);
		st->stream = NULL;
	}
	if (open_recorder(st) != 0) {
		st->dead = true;
		MDT_WARN("aaudio: capture restart failed; mic is now silent\n");
	}
	st->restart_pending = false;
	return NULL;
}

static void rec_error_callback(struct AAudioStream *stream, void *userData,
			       aaudio_result_t error)
{
	struct mdt_ausrc_st *st = userData;
	(void)stream;

	if (error != AAUDIO_ERROR_DISCONNECTED)
		return;

	/* One restart at a time; a second disconnect while one is in
	 * flight is the same route change. */
	if (st->restart_pending)
		return;
	st->restart_pending = true;

	MDT_WARN("aaudio: capture stream disconnected — restarting\n");
	if (pthread_create(&st->restart_thread, NULL,
			   rec_restart_thread, st) != 0) {
		st->restart_pending = false;
		st->dead = true;
		MDT_WARN("aaudio: capture restart thread failed; "
			 "mic is now silent\n");
	}
	else {
		/* Not detached: the destructor joins it, so the stream
		 * cannot be torn down under a restart in flight. */
		st->restart_started = true;
	}
}

static int open_recorder(struct mdt_ausrc_st *st)
{
	struct AAudioStreamBuilder *b = NULL;
	struct AAudioStream *stream = NULL;
	aaudio_result_t r;

	r = p_AAudio_createStreamBuilder(&b);
	if (r != AAUDIO_OK || !b)
		return ENODEV;

	p_AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_INPUT);
	p_AAudioStreamBuilder_setSharingMode(b, AAUDIO_SHARING_MODE_SHARED);
	p_AAudioStreamBuilder_setPerformanceMode(b,
		AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
	p_AAudioStreamBuilder_setSampleRate(b, (int32_t)st->prm.srate);
	p_AAudioStreamBuilder_setChannelCount(b, (int32_t)st->prm.ch);
	p_AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
	p_AAudioStreamBuilder_setInputPreset(b,
		AAUDIO_INPUT_PRESET_VOICE_COMMUNICATION);
	p_AAudioStreamBuilder_setDataCallback(b, rec_callback, st);
	p_AAudioStreamBuilder_setErrorCallback(b, rec_error_callback, st);

	r = p_AAudioStreamBuilder_openStream(b, &stream);
	p_AAudioStreamBuilder_delete(b);
	if (r != AAUDIO_OK || !stream) {
		MDT_WARN("aaudio: open input stream failed (%d)\n", (int)r);
		return ENODEV;
	}

	/* The negotiated rate is the contract: refuse a resample. */
	if (p_AAudioStream_getSampleRate(stream) != (int32_t)st->prm.srate ||
	    p_AAudioStream_getChannelCount(stream) != (int32_t)st->prm.ch) {
		MDT_WARN("aaudio: input negotiated %d Hz/%d ch, wanted "
			 "%u Hz/%u ch — refusing\n",
			 (int)p_AAudioStream_getSampleRate(stream),
			 (int)p_AAudioStream_getChannelCount(stream),
			 st->prm.srate, st->prm.ch);
		(void)p_AAudioStream_close(stream);
		return ENODEV;
	}

	/* v14 (G5): size the stream buffer to the configured capture
	 * latency (default 100 ms), rounded up to whole bursts, never
	 * below two bursts.  AAudio clamps to what the HAL allows; log
	 * what it actually gave us — a clamped buffer shows up on the
	 * phone log as underruns, not as an error here. */
	{
		uint32_t play_ms = 0, rec_ms = 0;
		int32_t burst, want, got;

		mdt_audio_latency_ms(&play_ms, &rec_ms);
		(void)play_ms;
		burst = p_AAudioStream_getFramesPerBurst(stream);
		want = mdt_audio_latency_frames(burst, st->prm.srate,
		                                rec_ms);
		got = want > 0
			? p_AAudioStream_setBufferSizeInFrames(stream, want)
			: 0;
		MDT_INFO("aaudio: input buffer %d frames (%u ms at %u Hz, "
		         "burst %d)\n", (int)got, rec_ms, st->prm.srate,
		         (int)burst);
	}

	r = p_AAudioStream_requestStart(stream);
	if (r != AAUDIO_OK) {
		(void)p_AAudioStream_close(stream);
		return ENODEV;
	}

	st->stream = stream;
	st->dead = false;
	return 0;
}

static void mdt_ausrc_destructor(void *arg)
{
	struct mdt_ausrc_st *st = arg;

	/* Join a restart in flight first: it writes st->stream. */
	if (st->restart_started && !st->restart_joined) {
		pthread_join(st->restart_thread, NULL);
		st->restart_joined = true;
	}

	if (st->stream) {
		(void)p_AAudioStream_requestStop(st->stream);
		(void)p_AAudioStream_close(st->stream);
		st->stream = NULL;
	}
}

static int recorder_alloc(struct mdt_ausrc_st **stp, const struct mdt_ausrc *as,
                          struct mdt_ausrc_prm *prm, const char *device,
                          mdt_ausrc_read_h *rh, mdt_ausrc_error_h *errh, void *arg)
{
	struct mdt_ausrc_st *st;
	int err = 0;
	(void)device;
	(void)errh;

	if (!stp || !as || !prm || !rh)
		return EINVAL;

	if (prm->fmt != AUFMT_S16LE) {
		MDT_WARN("aaudio: record: unsupported sample format (%s)\n",
		        aufmt_name(prm->fmt));
		return ENOTSUP;
	}

	st = mem_zalloc(sizeof(*st), mdt_ausrc_destructor);
	if (!st)
		return ENOMEM;

	st->rh  = rh;
	st->arg = arg;
	st->prm = *prm;

	err = open_recorder(st);
	if (err)
		mem_deref(st);
	else
		*stp = st;

	return err;
}

/* ── Player ──────────────────────────────────────────────────────────────── */

struct mdt_auplay_st {
	mdt_auplay_write_h *wh;
	void           *arg;
	struct mdt_auplay_prm prm;
	bool            first_frame;

	struct AAudioStream *stream;
	pthread_t restart_thread;
	bool      restart_pending;
	bool      restart_started;   /* join the thread in the destructor */
	bool      restart_joined;
	bool      dead;
};

static int open_player(struct mdt_auplay_st *st);

static aaudio_data_callback_result_t play_callback(
		struct AAudioStream *stream, void *userData,
		void *audioData, int32_t numFrames)
{
	struct mdt_auplay_st *st = userData;
	struct auframe af;
	(void)stream;

	if (!st || st->dead || numFrames <= 0)
		return AAUDIO_CALLBACK_RESULT_CONTINUE;

	if (!st->first_frame) {
		st->first_frame = true;
		MDT_INFO("aaudio: playback delivering (%u Hz, %u ch, "
			 "%d frames/callback)\n",
			 st->prm.srate, st->prm.ch, (int)numFrames);
	}

	auframe_init(&af, AUFMT_S16LE, audioData,
		     (size_t)numFrames * st->prm.ch,
		     st->prm.srate, st->prm.ch);

	st->wh(&af, st->arg);

	return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

static void *play_restart_thread(void *arg)
{
	struct mdt_auplay_st *st = arg;

	if (st->stream) {
		(void)p_AAudioStream_close(st->stream);
		st->stream = NULL;
	}
	if (open_player(st) != 0) {
		st->dead = true;
		MDT_WARN("aaudio: playback restart failed; "
			 "speaker is now silent\n");
	}
	st->restart_pending = false;
	return NULL;
}

static void play_error_callback(struct AAudioStream *stream, void *userData,
				aaudio_result_t error)
{
	struct mdt_auplay_st *st = userData;
	(void)stream;

	if (error != AAUDIO_ERROR_DISCONNECTED)
		return;

	if (st->restart_pending)
		return;
	st->restart_pending = true;

	MDT_WARN("aaudio: playback stream disconnected — restarting\n");
	if (pthread_create(&st->restart_thread, NULL,
			   play_restart_thread, st) != 0) {
		st->restart_pending = false;
		st->dead = true;
		MDT_WARN("aaudio: playback restart thread failed; "
			 "speaker is now silent\n");
	}
	else {
		/* Not detached: the destructor joins it, so the stream
		 * cannot be torn down under a restart in flight. */
		st->restart_started = true;
	}
}

static int open_player(struct mdt_auplay_st *st)
{
	struct AAudioStreamBuilder *b = NULL;
	struct AAudioStream *stream = NULL;
	aaudio_result_t r;

	r = p_AAudio_createStreamBuilder(&b);
	if (r != AAUDIO_OK || !b)
		return ENODEV;

	p_AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_OUTPUT);
	p_AAudioStreamBuilder_setSharingMode(b, AAUDIO_SHARING_MODE_SHARED);
	p_AAudioStreamBuilder_setPerformanceMode(b,
		AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
	p_AAudioStreamBuilder_setSampleRate(b, (int32_t)st->prm.srate);
	p_AAudioStreamBuilder_setChannelCount(b, (int32_t)st->prm.ch);
	p_AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
	p_AAudioStreamBuilder_setUsage(b, AAUDIO_USAGE_VOICE_COMMUNICATION);
	p_AAudioStreamBuilder_setContentType(b, AAUDIO_CONTENT_TYPE_SPEECH);
	p_AAudioStreamBuilder_setDataCallback(b, play_callback, st);
	p_AAudioStreamBuilder_setErrorCallback(b, play_error_callback, st);

	r = p_AAudioStreamBuilder_openStream(b, &stream);
	p_AAudioStreamBuilder_delete(b);
	if (r != AAUDIO_OK || !stream) {
		MDT_WARN("aaudio: open output stream failed (%d)\n", (int)r);
		return ENODEV;
	}

	if (p_AAudioStream_getSampleRate(stream) != (int32_t)st->prm.srate ||
	    p_AAudioStream_getChannelCount(stream) != (int32_t)st->prm.ch) {
		MDT_WARN("aaudio: output negotiated %d Hz/%d ch, wanted "
			 "%u Hz/%u ch — refusing\n",
			 (int)p_AAudioStream_getSampleRate(stream),
			 (int)p_AAudioStream_getChannelCount(stream),
			 st->prm.srate, st->prm.ch);
		(void)p_AAudioStream_close(stream);
		return ENODEV;
	}

	/* v14 (G5): same sizing on the play side, from the configured
	 * play latency (default 160 ms).  Every millisecond here IS
	 * mouth-to-ear delay — the app lowers it (e.g. 40 ms) when it
	 * wants this driver's low-latency path. */
	{
		uint32_t play_ms = 0, rec_ms = 0;
		int32_t burst, want, got;

		mdt_audio_latency_ms(&play_ms, &rec_ms);
		(void)rec_ms;
		burst = p_AAudioStream_getFramesPerBurst(stream);
		want = mdt_audio_latency_frames(burst, st->prm.srate,
		                                play_ms);
		got = want > 0
			? p_AAudioStream_setBufferSizeInFrames(stream, want)
			: 0;
		MDT_INFO("aaudio: output buffer %d frames (%u ms at %u Hz, "
		         "burst %d)\n", (int)got, play_ms, st->prm.srate,
		         (int)burst);
	}

	r = p_AAudioStream_requestStart(stream);
	if (r != AAUDIO_OK) {
		(void)p_AAudioStream_close(stream);
		return ENODEV;
	}

	st->stream = stream;
	st->dead = false;
	return 0;
}

static void mdt_auplay_destructor(void *arg)
{
	struct mdt_auplay_st *st = arg;

	/* Join a restart in flight first: it writes st->stream. */
	if (st->restart_started && !st->restart_joined) {
		pthread_join(st->restart_thread, NULL);
		st->restart_joined = true;
	}

	if (st->stream) {
		(void)p_AAudioStream_requestStop(st->stream);
		(void)p_AAudioStream_close(st->stream);
		st->stream = NULL;
	}
}

static int player_alloc(struct mdt_auplay_st **stp, const struct mdt_auplay *ap,
                        struct mdt_auplay_prm *prm, const char *device,
                        mdt_auplay_write_h *wh, void *arg)
{
	struct mdt_auplay_st *st;
	int err = 0;
	(void)device;

	if (!stp || !ap || !prm || !wh)
		return EINVAL;

	if (prm->fmt != AUFMT_S16LE) {
		MDT_WARN("aaudio: play: unsupported sample format (%s)\n",
		        aufmt_name(prm->fmt));
		return ENOTSUP;
	}

	st = mem_zalloc(sizeof(*st), mdt_auplay_destructor);
	if (!st)
		return ENOMEM;

	st->wh  = wh;
	st->arg = arg;
	st->prm = *prm;

	err = open_player(st);
	if (err)
		mem_deref(st);
	else
		*stp = st;

	return err;
}

/* ── Lifecycle ───────────────────────────────────────────────────────────── */

int bsdk_aaudio_init(void)
{
	int err;

	if (aaudio_load() != 0)
		return ENODEV;

	err  = mdt_ausrc_register(&s_ausrc, mdt_ausrcl(), "aaudio",
	                      recorder_alloc);
	err |= mdt_auplay_register(&s_auplay, mdt_auplayl(), "aaudio",
	                       player_alloc);
	if (err) {
		bsdk_aaudio_close();
		return ENODEV;
	}

	MDT_INFO("aaudio: driver registered (libaaudio.so present)\n");
	return 0;
}

void bsdk_aaudio_close(void)
{
	s_ausrc  = mem_deref(s_ausrc);
	s_auplay = mem_deref(s_auplay);

	if (s_aaudio_lib) {
		dlclose(s_aaudio_lib);
		s_aaudio_lib = NULL;
	}
}
