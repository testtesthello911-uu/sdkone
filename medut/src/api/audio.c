/**
 * @file audio.c  Audio device control, mute, and runtime quality settings
 */

#include "bsdk.h"
#include "../audio/ss_vad.h"   /* ss_vad_set_enabled (v14, S1-1) */
#include <math.h>


/* ── medut_audio_mute ──────────────────────────────────────────────────── */

typedef struct { struct medut_call *lc; bool mute; int result; } mute_ctx_t;

static void mute_fn(void *arg)
{
	mute_ctx_t *ctx = arg;
	struct medut_call *lc = ctx->lc;
	if (!lc->ec) { ctx->result = ENOENT; return; }

	ctx->result = mdt_call_mute(lc->ec, ctx->mute);
}

int medut_audio_mute(medut_call_handle_t call, bool mute)
{
	if (!call) return MEDUT_ERR_INVAL;
	mute_ctx_t ctx = {.lc = call, .mute = mute, .result = 0};
	int err = bsdk_dispatch_sync(mute_fn, &ctx);
	return err ? err : ctx.result;
}

/* ── medut_audio_is_muted ──────────────────────────────────────────────── */

typedef struct { struct medut_call *lc; bool result; } is_muted_ctx_t;

static void is_muted_fn(void *arg)
{
	is_muted_ctx_t *ctx = arg;
	struct medut_call *lc = ctx->lc;
	if (!lc->ec) { ctx->result = false; return; }
	ctx->result = mdt_call_is_muted(lc->ec);
}

bool medut_audio_is_muted(medut_call_handle_t call)
{
	if (!call) return false;
	is_muted_ctx_t ctx = {.lc = call, .result = false};
	bsdk_dispatch_sync(is_muted_fn, &ctx);
	return ctx.result;
}

/* ── medut_audio_mute_rx ───────────────────────────────────────────────── */

static void mute_rx_fn(void *arg)
{
	mute_ctx_t *ctx = arg;
	struct medut_call *lc = ctx->lc;
	if (!lc->ec) { ctx->result = ENOENT; return; }

	ctx->result = mdt_call_mute_rx(lc->ec, ctx->mute);
}

int medut_audio_mute_rx(medut_call_handle_t call, bool mute)
{
	if (!call) return MEDUT_ERR_INVAL;
	mute_ctx_t ctx = {.lc = call, .mute = mute, .result = 0};
	int err = bsdk_dispatch_sync(mute_rx_fn, &ctx);
	return err ? err : ctx.result;
}

/* ── medut_audio_set_input_device ──────────────────────────────────────── */

typedef struct { const char *name; int result; } device_ctx_t;

/* The engine also switches any established calls to the new device. */
static void set_input_fn(void *arg)
{
	device_ctx_t *ctx = arg;
	ctx->result = mdt_audio_set_device(true, ctx->name);
}

int medut_audio_set_input_device(const char *name)
{
	device_ctx_t ctx = {.name = name, .result = 0};
	int err = bsdk_dispatch_sync(set_input_fn, &ctx);
	return err ? err : ctx.result;
}

static void set_output_fn(void *arg)
{
	device_ctx_t *ctx = arg;
	ctx->result = mdt_audio_set_device(false, ctx->name);
}

int medut_audio_set_output_device(const char *name)
{
	device_ctx_t ctx = {.name = name, .result = 0};
	int err = bsdk_dispatch_sync(set_output_fn, &ctx);
	return err ? err : ctx.result;
}

/* ── Audio driver selection (v14) ──────────────────────────────────────── */

/* "auto" is the platform driver device.c picked at init; "opensles" is
 * the app-facing name for the "sles_vc" driver.  Takes effect on calls
 * established after this call — existing streams keep their driver,
 * like a device switch mid-call would rebuild them. */
static void set_driver_fn(void *arg)
{
	device_ctx_t *ctx = arg;
	const char *name = ctx->name;

	if (!str_cmp(name, "auto"))
		name = mdt_audio_platform();
	else if (!str_cmp(name, "opensles"))
		name = "sles_vc";

	ctx->result = mdt_audio_use_driver(name);
}

int medut_audio_set_driver(const char *name)
{
	device_ctx_t ctx = {.name = name, .result = 0};
	int err = bsdk_dispatch_sync(set_driver_fn, &ctx);
	return err ? err : ctx.result;
}

const char *medut_audio_get_driver(void)
{
	return mdt_audio_driver();
}

/* ── App-owned audio device ──────────────────────────────────────────────── */

static void use_external_fn(void *arg)
{
	bool *enable = arg;

	/* The engine moves every stream — including calls already up, the
	 * same way a device switch does — and future ones. */
	if (mdt_audio_use_external(*enable) == ENOENT) {
		/* Nothing to go back to — this build has no platform device
		 * compiled in. Leaving "external" in place beats pointing the
		 * stack at a device that does not exist. */
		MDT_WARN("Medut: no platform audio device to restore; "
		        "staying on the app-owned device\n");
		return;
	}

	/* The audio filters read this per frame, and from it decide what runs
	 * on this very call (audio_processing.c):
	 *
	 * Going back to the platform device puts its hardware canceller, NS and
	 * AGC back in the path, so the SDK's own versions stop: stacked, the
	 * suppressor only half-duplexes a call the hardware had already made
	 * full-duplex, and the gate and AGC only cost speech.
	 *
	 * Deliberately one-directional for the suppressor: taking the device
	 * does NOT switch it on, on any platform.  An app that displaces our
	 * drivers is expected to capture through VOICE_COMMUNICATION /
	 * VoiceProcessingIO itself, and silently ducking its TX by 16.5 dB
	 * would be the SDK fighting the platform — the exact failure this
	 * feature exists to avoid.  Apps that want the fallback ask for it with
	 * medut_set_aec_mode().  NS and AGC follow what the app's engine
	 * reports through medut_audio_external_set_voice_path(). */
	bsdk_audio_external_sync();
	bsdk_ap_external_changed(*enable);
}

int medut_audio_use_external(bool enable)
{
	bool flag = enable;
	return bsdk_dispatch_sync(use_external_fn, &flag);
}

/* Not dispatched: an atomic the filters read per frame, written from the
 * app's device start/stop, which must not wait on the SIP thread. */
void medut_audio_external_set_voice_path(bool active)
{
	bsdk_ap_external_voice_path(active);
}

static RE_ATOMIC bool s_external_selected;

bool bsdk_audio_external_selected(void)
{
	return re_atomic_rlx(&s_external_selected);
}

void bsdk_audio_external_sync(void)
{
	re_atomic_rlx_set(&s_external_selected, mdt_audio_is_external());
}

/* ── Audio device enumeration ────────────────────────────────────────────── */

typedef struct {
	medut_audio_device_t *devices;
	int                     max_count;
	int                     result;
	bool                    is_input;
} enum_dev_ctx_t;

static void enum_input_fn(void *arg)
{
	enum_dev_ctx_t *ctx = arg;
	ctx->result = mdt_audio_list_devices(true, ctx->devices, ctx->max_count);
}

static void enum_output_fn(void *arg)
{
	enum_dev_ctx_t *ctx = arg;
	ctx->result = mdt_audio_list_devices(false, ctx->devices,
	                                     ctx->max_count);
}

int medut_audio_list_input_devices(medut_audio_device_t *devices, int max_count)
{
	if (!devices || max_count <= 0) return MEDUT_ERR_INVAL;
	enum_dev_ctx_t ctx = {
		.devices   = devices,
		.max_count = max_count,
		.result    = 0,
		.is_input  = true,
	};
	int err = bsdk_dispatch_sync(enum_input_fn, &ctx);
	return err ? err : ctx.result;
}

int medut_audio_list_output_devices(medut_audio_device_t *devices, int max_count)
{
	if (!devices || max_count <= 0) return MEDUT_ERR_INVAL;
	enum_dev_ctx_t ctx = {
		.devices   = devices,
		.max_count = max_count,
		.result    = 0,
		.is_input  = false,
	};
	int err = bsdk_dispatch_sync(enum_output_fn, &ctx);
	return err ? err : ctx.result;
}

/* ── Runtime audio processing toggles ───────────────────────────────────── */

/* Each setter records an input for audio_processing.c on the re thread,
 * which keeps concurrent setters in order; every filter reads the inputs per
 * frame, so the change reaches calls already up on their next frame.
 *
 * Not the stack's filter enable flag: the stack reads that only when it builds
 * a call's filter chain, and rebuilds only on a codec change — so it would
 * reach the next call, never this one. */
static void set_ns_fn(void *arg)  { bsdk_ap_set_ns(*(bool *)arg); }
static void set_agc_fn(void *arg) { bsdk_ap_set_agc(*(bool *)arg); }
/* The cfg mirror lives here, on the re thread with the atomic: if the
 * dispatch fails (not initialized, shutting down) the two cannot diverge
 * — a caller-thread mirror would record a value the filter never got. */
static void set_rnnoise_fn(void *arg)
{
	bsdk_ap_set_rnnoise(*(bool *)arg);
	g_bsdk.cfg.rnnoise = *(bool *)arg;
}
static void set_aec_fn(void *arg) { bsdk_ap_set_aec(*(bool *)arg); }
static void set_aec_mode_fn(void *arg) { bsdk_ap_set_aec_mode(*(bool *)arg); }

void medut_set_aec(bool enable)
{
	/* Re-enables the echo control init settled on (the aec_mode, or the
	 * suppressor if WEBRTC fell back); disables it when enable=false.
	 * Back-compat shim for the former bool aec API — so it does not go
	 * through set_aec_mode's ENOTSUP for a WEBRTC that fell back.  Not a
	 * request for the suppressor on an app-owned device: apps call this
	 * to mean "keep echo control on", and on iOS that put the suppressor
	 * on top of VoiceProcessingIO. */
	bool on = enable && g_bsdk.cfg.aec_mode != MEDUT_AEC_OFF;
	bsdk_dispatch_sync(set_aec_fn, &on);
}

int medut_set_aec_mode(medut_aec_mode_t mode)
{
	/* Only AEC_OFF ↔ init_mode transitions are valid at runtime.
	 * Switching between SUPPRESSOR and WEBRTC requires re-init. */
	if (mode != MEDUT_AEC_OFF && mode != g_bsdk.cfg.aec_mode) {
		MDT_WARN("Medut: set_aec_mode: cannot switch from %d to %d at runtime "
		        "(only OFF ↔ init mode transitions allowed)\n",
		        (int)g_bsdk.cfg.aec_mode, (int)mode);
		return EINVAL;
	}

#if !defined(MEDUT_HAS_WEBRTC_AEC)
	/* SoftStudio patch #15 (2026-11-25): upstream gates WEBRTC AEC on
	 * the desktop profile, but the APM is linked statically into the
	 * SoftStudio AAR on every profile (MEDUT_WITH_WEBRTC_AEC is
	 * "desktop Linux and Android (SoftStudio) only" in CMake, and
	 * MEDUT_HAS_WEBRTC_AEC=1 is defined whenever it is ON).  The only
	 * truthful gate is whether the APM is in the build at all. */
	if (mode == MEDUT_AEC_WEBRTC) {
		MDT_WARN("Medut: set_aec_mode: WEBRTC AEC not available "
		        "(requires a build with MEDUT_WITH_WEBRTC_AEC=ON)\n");
		return ENOTSUP;
	}
#endif

	bool on = mode != MEDUT_AEC_OFF;
	return bsdk_dispatch_sync(set_aec_mode_fn, &on);
}

void medut_set_aec_suppression_level(float level)
{
	/* Negated so NaN clamps to 0 too: NaN fails every comparison. */
	if (!(level >= 0.0f)) level = 0.0f;
	if (level > 1.0f) level = 1.0f;
	/* aec_suppression_level=0 → floor=1.0 (no attenuation)
	 * aec_suppression_level=1 → floor=0.15 (−16.5 dB, default)
	 * Mapping inverted because floor is a minimum gain, not a suppression amount. */
	bsdk_aec_floor_store(1.0f - level * 0.85f);
	g_bsdk.cfg.aec_suppression_level = level;

	/* v14 (H-S1-5): the suppressor is OFF on the phone (backend
	 * WEBRTC), so the floor above is a no-op there — map the same
	 * per-route level to the APM NS level instead (the app already
	 * sends this per route: earpiece/wired 0.5, speaker 0.85).
	 * level <= 0.6 -> kModerate, > 0.6 -> kHigh.  The dedicated
	 * medut_set_ns_level() writes the same atomic; the last call
	 * wins, and the app sends consistent values for both.  This
	 * fires only on explicit runtime calls — there is no internal
	 * caller, so init's default 1.0 never overrides the kModerate
	 * default. */
	bsdk_ap_set_ns_level(level <= 0.6f ? 1 : 2);
}

/* v5.18: which AEC backend actually runs — 0 off, 1 suppressor,
 * 2 WebRTC AEC3, 3 WebRTC requested but fell back to the suppressor.
 * The Report reads this instead of the requested mode, so it can
 * never claim WebRTC while the phone runs the suppressor. */
int medut_audio_get_aec_backend(void)
{
	return bsdk_ap_get_backend();
}

void medut_set_ns(bool enable)
{
	bsdk_dispatch_sync(set_ns_fn, &enable);
	g_bsdk.cfg.ns = enable;
}

void medut_set_rnnoise(bool enable)
{
	bsdk_dispatch_sync(set_rnnoise_fn, &enable);
}

/* v14 (H-S1-1): RNNoise mode — 0 off, 1 encode-only, 2 encode+decode.
 * The cfg mirror is mode != 0 (medut_set_rnnoise() maps true to 1). */
static void set_rnnoise_mode_fn(void *arg)
{
	int mode = *(int *)arg;
	bsdk_ap_set_rnnoise_mode(mode);
	g_bsdk.cfg.rnnoise = mode != 0;
}

void medut_set_rnnoise_mode(int mode)
{
	bsdk_dispatch_sync(set_rnnoise_mode_fn, &mode);
}

/* v14 (H-S1-3/G10): APM NS level — 0 kLow, 1 kModerate, 2 kHigh. */
static void set_ns_level_fn(void *arg)
{
	bsdk_ap_set_ns_level(*(int *)arg);
}

void medut_set_ns_level(int level)
{
	bsdk_dispatch_sync(set_ns_level_fn, &level);
}

/* v14 (C8): G.711 <-> 48 kHz live-path transcode on/off.  Takes
 * effect on calls established after the call. */
static void set_transcode_fn(void *arg)
{
	bool on = *(bool *)arg;
	mdt_config_set_transcode(on);
	g_bsdk.cfg.transcode = on;
}

void medut_set_transcode(bool enable)
{
	bsdk_dispatch_sync(set_transcode_fn, &enable);
}

/* v14 (S1-1): VAD on/off.  Default ON; AUTO maps to ON.  The VAD
 * only measures, so off is a pass-through with isVoiceActive false. */
static void set_vad_fn(void *arg)
{
#ifdef SOFTSTUDIO_VAD
	ss_vad_set_enabled(*(bool *)arg);
#else
	(void)arg;  /* VAD not in this build: the setter is a no-op */
#endif
}

void medut_set_vad(bool enable)
{
	bsdk_dispatch_sync(set_vad_fn, &enable);
}

/* v14 (S1-2): RTP port range.  0/0 restores the default 1024..49152;
 * otherwise the range is clamped in mdt_config_set_rtp_ports(). */
typedef struct {
	uint32_t min_port;
	uint32_t max_port;
} rtp_ports_ctx_t;

static void set_rtp_ports_fn(void *arg)
{
	rtp_ports_ctx_t *ctx = arg;
	mdt_config_set_rtp_ports(&ctx->min_port, &ctx->max_port);
	g_bsdk.cfg.rtp_min_port = ctx->min_port;
	g_bsdk.cfg.rtp_max_port = ctx->max_port;
}

void medut_set_rtp_port_range(uint32_t min_port, uint32_t max_port)
{
	rtp_ports_ctx_t ctx = { .min_port = min_port, .max_port = max_port };
	bsdk_dispatch_sync(set_rtp_ports_fn, &ctx);
}

void medut_set_agc(bool enable)
{
	bsdk_dispatch_sync(set_agc_fn, &enable);
	g_bsdk.cfg.agc = enable;
}

void medut_set_mic_gain_db(float db)
{
	if (db < -20.0f) db = -20.0f;
	if (db >  20.0f) db =  20.0f;
	bsdk_mic_gain_store(powf(10.0f, db / 20.0f));
	g_bsdk.cfg.mic_gain_db = db;
}

void medut_set_speaker_gain_db(float db)
{
	if (db < -20.0f) db = -20.0f;
	if (db >  20.0f) db =  20.0f;
	bsdk_spk_gain_store(powf(10.0f, db / 20.0f));
	g_bsdk.cfg.speaker_gain_db = db;
}

/* ── Per-call DSCP ───────────────────────────────────────────────────────── */

typedef struct {
	struct medut_call *lc;
	uint8_t              dscp;
	int                  result;
} dscp_ctx_t;

static void set_dscp_rtp_fn(void *arg)
{
	dscp_ctx_t *ctx = arg;
	if (!ctx->lc->ec) { ctx->result = ENOENT; return; }

	ctx->result = mdt_call_set_dscp_rtp(ctx->lc->ec, ctx->dscp);
}

int medut_call_set_dscp_rtp(medut_call_handle_t call, uint8_t dscp)
{
	if (!call) return MEDUT_ERR_INVAL;
	dscp_ctx_t ctx = { .lc = call, .dscp = dscp, .result = 0 };
	int err = bsdk_dispatch_sync(set_dscp_rtp_fn, &ctx);
	return err ? err : ctx.result;
}

/* ── v14 per-call codec list / global codec lock ───────────────────────── */

typedef struct {
	struct medut_call *lc;
	const char        *codecs;
	int                result;
} codec_list_ctx_t;

static void set_codec_list_fn(void *arg)
{
	codec_list_ctx_t *ctx = arg;
	if (!ctx->lc->ec) { ctx->result = ENOENT; return; }

	ctx->result = mdt_call_set_codec_list(ctx->lc->ec, ctx->codecs);
}

int medut_call_set_codec_list(medut_call_handle_t call, const char *codecs)
{
	if (!call) return MEDUT_ERR_INVAL;
	codec_list_ctx_t ctx = { .lc = call, .codecs = codecs, .result = 0 };
	int err = bsdk_dispatch_sync(set_codec_list_fn, &ctx);
	return err ? err : ctx.result;
}

static void set_codec_lock_fn(void *arg)
{
	const char **codecs = arg;
	(void)mdt_codec_lock_set(*codecs);
}

int medut_set_codec_lock(const char *codecs)
{
	const char *csv = codecs;
	return bsdk_dispatch_sync(set_codec_lock_fn, &csv);
}

/* ── Global jitter buffer bounds ─────────────────────────────────────────── */

typedef struct {
	medut_jbuf_type_t type;
	uint32_t            min_ms;
	uint32_t            max_ms;
} jbuf_ctx_t;

static void set_jbuf_fn(void *arg)
{
	jbuf_ctx_t *ctx = arg;
	mdt_jbuf_configure(ctx->type, ctx->min_ms, ctx->max_ms);
}

void medut_set_jitter_buffer(uint32_t min_ms, uint32_t max_ms)
{
	jbuf_ctx_t ctx = { g_bsdk.cfg.jbuf_type, min_ms, max_ms };
	bsdk_dispatch_sync(set_jbuf_fn, &ctx);
	g_bsdk.cfg.jitter_buffer_min_ms = min_ms;
	g_bsdk.cfg.jitter_buffer_max_ms = max_ms;
}

/* ── medut_set_jitter_buffer_init_ms (v14, B-05 A3) ─────────────────────── */

static void set_jbuf_init_fn(void *arg)
{
	uint32_t *ms = arg;
	mdt_jbuf_configure_init(*ms);
}

void medut_set_jitter_buffer_init_ms(uint32_t init_ms)
{
	bsdk_dispatch_sync(set_jbuf_init_fn, &init_ms);
	g_bsdk.cfg.jitter_buffer_init_ms = init_ms;
}

/* ── medut_set/get_audio_latency_ms (v14, G5, S1-A4) ──────────────────── */
/* Driver buffer latency: the refzip Pz3k sndPlayLatency 160 /
 * sndRecLatency 100 ms.  The drivers read these at stream open, so
 * the setters are plain stores — no dispatch, no per-call state.
 * 0 restores the default; anything else clamps to 20..500 ms. */

#define AUDIO_LATENCY_PLAY_DEFAULT_MS 160
#define AUDIO_LATENCY_REC_DEFAULT_MS  100
#define AUDIO_LATENCY_MIN_MS          20
#define AUDIO_LATENCY_MAX_MS          500

static uint32_t clamp_latency_ms(uint32_t ms, uint32_t dflt)
{
	if (ms == 0)
		return dflt;
	if (ms < AUDIO_LATENCY_MIN_MS)
		return AUDIO_LATENCY_MIN_MS;
	if (ms > AUDIO_LATENCY_MAX_MS)
		return AUDIO_LATENCY_MAX_MS;
	return ms;
}

void medut_set_audio_latency_ms(uint32_t play_ms, uint32_t rec_ms)
{
	g_bsdk.cfg.audio_play_latency_ms =
		clamp_latency_ms(play_ms, AUDIO_LATENCY_PLAY_DEFAULT_MS);
	g_bsdk.cfg.audio_rec_latency_ms =
		clamp_latency_ms(rec_ms, AUDIO_LATENCY_REC_DEFAULT_MS);
}

void medut_get_audio_latency_ms(uint32_t *play_ms, uint32_t *rec_ms)
{
	if (play_ms)
		*play_ms = g_bsdk.cfg.audio_play_latency_ms;
	if (rec_ms)
		*rec_ms = g_bsdk.cfg.audio_rec_latency_ms;
}

void mdt_audio_latency_ms(uint32_t *play_ms, uint32_t *rec_ms)
{
	medut_get_audio_latency_ms(play_ms, rec_ms);
}

/* AAudio buffer size in frames for a requested latency: the frames
 * that latency holds at this rate, rounded up to whole bursts, never
 * below two bursts (the low-latency floor).  burst <= 0 (unknown)
 * returns the unrounded frame count.  Pure arithmetic — host-tested
 * in latency_test.c. */
int32_t mdt_audio_latency_frames(int32_t burst, uint32_t srate,
                                 uint32_t latency_ms)
{
	uint32_t want = (latency_ms * srate + 999u) / 1000u;
	int32_t frames;

	if (burst <= 0)
		return (int32_t)want;

	frames = (int32_t)(((want + (uint32_t)burst - 1u) /
	                    (uint32_t)burst) * (uint32_t)burst);
	if (frames < burst * 2)
		frames = burst * 2;
	return frames;
}

/* OpenSL ES queue depth for a latency in PTIME slices: ceil(ms/ptime),
 * at least 2 (one in flight, one to write into), at most 30 (300 ms).
 * Pure arithmetic — host-tested in latency_test.c. */
uint32_t mdt_audio_latency_buffers(uint32_t latency_ms, uint32_t ptime_ms)
{
	uint32_t n;

	if (ptime_ms == 0)
		return 2;
	n = (latency_ms + ptime_ms - 1u) / ptime_ms;
	if (n < 2)
		n = 2;
	if (n > 30)
		n = 30;
	return n;
}

/* ── medut_set_jitter_buffer_type ──────────────────────────────────────── */

void medut_set_jitter_buffer_type(medut_jbuf_type_t type)
{
	/* The bounds' defaults depend on the type, so re-apply them too. */
	jbuf_ctx_t ctx = { type, g_bsdk.cfg.jitter_buffer_min_ms,
	                   g_bsdk.cfg.jitter_buffer_max_ms };
	bsdk_dispatch_sync(set_jbuf_fn, &ctx);
	g_bsdk.cfg.jbuf_type = type;
}
