/**
 * @file ss_vad.c  SoftStudio: voice activity detection as a Medut
 * audio filter (mdt_aufilt, encode path only).
 *
 * WebRTC Vad C API (webrtc_vad.h, from the APM 1.3 tarball —
 * the C API lives in webrtc_vad.c + vad_core.c + vad_filterbank.c +
 * vad_gmm.c + vad_sp.c, plus the signal_processing library they
 * call; build_deps.sh compiles them all into libvad.a, plain C,
 * no C++ and no APM dependency, so the VAD works even when the
 * additive voice (APM) is off).
 *
 * The VAD supports 8/16/32/48 kHz and 10/20/30 ms frames
 * (webrtc_vad.c: kValidRates[] = { 8000, 16000, 32000, 48000 } —
 * the header's doc comment saying 8/16/32 only is outdated;
 * at 48 kHz the VAD internally resamples to 8 kHz).
 * Frames at any other rate, channel count or size pass through
 * untouched.  The filter NEVER modifies the audio — it only
 * measures: the latest voiced/unvoiced result + frame counters
 * are exposed via ss_vad_is_voiced() / ss_vad_stats_get() for the
 * JNI (isVoiceActive) and the facade's Opus DTX switch.
 *
 * Registered AFTER RNNoise on TX in bsdk_audio_processing_init()
 * (processing.c), so the VAD measures the denoised mic signal.
 *
 * Built only when SOFTSTUDIO_VAD is defined (build_deps.sh
 * build_vad); otherwise this file is empty and nothing registers.
 */

#include <stdlib.h>
#include <re.h>
#include <rem.h>
#include "ss_vad.h"
#include "../api/bsdk.h"   /* MDT_* logging */

#ifdef SOFTSTUDIO_VAD
#include <webrtc_vad.h>


/* Latest TX-frame result + counters.  The audio thread(s) write,
 * the JNI reads — libre atomics (re_atomic_rlx_*), same as
 * processing.c. */
static unsigned s_voiced;        /* 1 = last TX frame was voiced */
static unsigned s_voiced_frames;
static unsigned s_total_frames;

/* Runtime on/off (v14, S1-1): default ON — the VAD only measures, it
 * never modifies audio.  Off is a pass-through: no measurement,
 * ss_vad_is_voiced() reads false, counters freeze.  The app's AUTO
 * value maps to ON (the engine default). */
static RE_ATOMIC bool s_vad_on = true;


bool ss_vad_is_enabled(void)
{
	return re_atomic_rlx(&s_vad_on);
}


void ss_vad_set_enabled(bool on)
{
	re_atomic_rlx_set(&s_vad_on, on);
	if (!on)
		re_atomic_rlx_set(&s_voiced, 0u);
}


int ss_vad_is_voiced(void)
{
	return (int)re_atomic_rlx(&s_voiced);
}


void ss_vad_stats_get(uint32_t *voiced_frames, uint32_t *total_frames)
{
	if (voiced_frames)
		*voiced_frames = re_atomic_rlx(&s_voiced_frames);
	if (total_frames)
		*total_frames = re_atomic_rlx(&s_total_frames);
}


struct ss_vad_enc {
	struct mdt_aufilt_enc_st af;  /* base class */
	VadInst *vad;
};


static void enc_destructor(void *arg)
{
	struct ss_vad_enc *st = arg;

	list_unlink(&st->af.le);
	if (st->vad)
		WebRtcVad_Free(st->vad);
}


static int encode_update(struct mdt_aufilt_enc_st **stp, void **ctx,
			 const struct mdt_aufilt *af,
			 struct mdt_aufilt_prm *prm,
			 const struct mdt_audio *au)
{
	struct ss_vad_enc *st;
	(void)ctx;
	(void)af;
	(void)au;

	if (!stp || !prm)
		return EINVAL;

	/* Only 16-bit PCM is supported; other formats are rejected
	 * (the filter is then skipped for that stream, like augain). */
	if (prm->fmt != AUFMT_S16LE) {
		MDT_WARN("vad: format not supported (%s)\n",
			 aufmt_name(prm->fmt));
		return ENOTSUP;
	}

	st = mem_zalloc(sizeof(*st), enc_destructor);
	if (!st)
		return ENOMEM;

	st->vad = WebRtcVad_Create();
	if (!st->vad) {
		mem_deref(st);
		return ENOMEM;
	}

	if (WebRtcVad_Init(st->vad) != 0) {
		mem_deref(st);
		return EINVAL;
	}

	/* Mode 0 = least aggressive (best for not clipping speech
	 * starts); the VAD only reports, it never gates audio. */
	if (WebRtcVad_set_mode(st->vad, 0) != 0) {
		mem_deref(st);
		return EINVAL;
	}

	*stp = (struct mdt_aufilt_enc_st *)st;

	return 0;
}


static int encode_frame(struct mdt_aufilt_enc_st *st, struct auframe *af)
{
	struct ss_vad_enc *enc = (struct ss_vad_enc *)st;
	const int16_t *sampv;
	size_t frame10;   /* samples in one 10 ms chunk at this rate */
	size_t nchunk;
	size_t i;

	if (!st || !af || !af->sampv || !af->sampc)
		return EINVAL;

	/* Off (S1-1): pass through unmeasured, and report unvoiced —
	 * the counters freeze while off. */
	if (!re_atomic_rlx(&s_vad_on)) {
		re_atomic_rlx_set(&s_voiced, 0u);
		return 0;
	}

	/* The VAD measures a mono frame; anything else passes through
	 * untouched (the audio is never modified by this filter). */
	if (af->ch != 1)
		return 0;

	switch (af->srate) {
	case 8000:
	case 16000:
	case 32000:
	case 48000:
		break;
	default:
		return 0;
	}

	frame10 = (size_t)af->srate / 100;   /* 10 ms in samples */
	if (af->sampc % frame10)
		return 0;
	nchunk = af->sampc / frame10;
	if (nchunk < 1 || nchunk > 3)   /* 10 / 20 / 30 ms only */
		return 0;

	sampv = (const int16_t *)af->sampv;
	for (i = 0; i < nchunk; i++) {
		int r = WebRtcVad_Process(enc->vad, (int)af->srate,
					  sampv + i * frame10, frame10);
		if (r < 0)
			continue;   /* error: ignore this chunk */
		re_atomic_rlx_set(&s_voiced, (unsigned)r);
		re_atomic_rlx_add(&s_total_frames, 1u);
		if (r == 1)
			re_atomic_rlx_add(&s_voiced_frames, 1u);
	}

	return 0;
}


struct mdt_aufilt ss_vad_filter = {
	.name    = "ss_vad",
	.enabled = true,
	.encupdh = encode_update,
	.ench    = encode_frame,
	.decupdh = NULL,
	.dech    = NULL
};

#endif /* SOFTSTUDIO_VAD */
