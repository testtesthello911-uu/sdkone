/**
 * @file ss_rnnoise.c  SoftStudio: RNNoise noise suppression as a Medut
 * audio filter (mdt_aufilt, encode path only).
 *
 * Adapted from the BareSip v6.4 `ainoise` filter (BareSip v3 donor,
 * BSD-3-Clause): RNNoise works on 10 ms frames at 48 kHz mono
 * (480 samples).  Frames at any other rate, channel count or size pass
 * through untouched (e.g. an 8 kHz PCMU call is not denoised, Opus at
 * 48 kHz is).  The filter is registered FIRST on TX in
 * bsdk_audio_processing_init() (processing.c), so it denoises the raw
 * mic signal before mic-gain / WebRTC NS / AGC / AEC.
 *
 * RNNoise takes float samples in INT16 scale (the demo passes short
 * values straight through as floats — NOT [-1, 1]).  Dividing by 32768
 * makes the signal ~30 dB too quiet and the RNN passes it through
 * unchanged (verified 2026-11-23, BareSip v2).
 *
 * Runtime toggle: medut_set_rnnoise() flips it per frame, including
 * mid-call — off is bit-exact pass-through, the state is destroyed on
 * disable and recreated lazily on enable (no keep-warm).
 *
 * Built only when SOFTSTUDIO_RNNOISE is defined (build_deps.sh builds
 * librnnoise.a from the vendored xiph zip); otherwise this file is
 * empty and nothing registers.
 */

#include <stdlib.h>
#include <re.h>
#include <rem.h>
#include "ss_rnnoise.h"
#include "../api/bsdk.h"   /* MDT_* logging */

#ifdef SOFTSTUDIO_RNNOISE
#include <rnnoise.h>

struct ss_rnnoise_enc {
	struct mdt_aufilt_enc_st af;  /* base class */
	DenoiseState *st;
};


static void enc_destructor(void *arg)
{
	struct ss_rnnoise_enc *st = arg;

	list_unlink(&st->af.le);
	if (st->st)
		rnnoise_destroy(st->st);
}


static int encode_update(struct mdt_aufilt_enc_st **stp, void **ctx,
			 const struct mdt_aufilt *af,
			 struct mdt_aufilt_prm *prm,
			 const struct mdt_audio *au)
{
	struct ss_rnnoise_enc *st;
	(void)ctx;
	(void)af;
	(void)au;

	if (!stp || !prm)
		return EINVAL;

	/* Only 16-bit PCM is supported; other formats are rejected
	 * (the filter is then skipped for that stream, like augain). */
	if (prm->fmt != AUFMT_S16LE) {
		MDT_WARN("rnnoise: format not supported (%s)\n",
			 aufmt_name(prm->fmt));
		return ENOTSUP;
	}

	st = mem_zalloc(sizeof(*st), enc_destructor);
	if (!st)
		return ENOMEM;

	st->st = rnnoise_create(NULL);
	if (!st->st) {
		mem_deref(st);
		return ENOMEM;
	}

	*stp = (struct mdt_aufilt_enc_st *)st;

	return 0;
}


static int encode_frame(struct mdt_aufilt_enc_st *st, struct auframe *af)
{
	struct ss_rnnoise_enc *enc = (struct ss_rnnoise_enc *)st;
	float in[480], out[480];
	int16_t *sampv;
	size_t i;

	if (!st || !af || !af->sampv || !af->sampc)
		return EINVAL;

	/* Runtime toggle (medut_set_rnnoise): off is a bit-exact pass-through.
	 * The state is destroyed on disable and recreated lazily on enable —
	 * bypass-only, no keep-warm: the RNN must not burn CPU while off.
	 * A fresh state on re-enable matches the gate/AGC pattern in
	 * processing.c (fresh state when switched back on).  Destroy/recreate
	 * here, on the audio thread that owns the state, never from the setter.
	 * A frame already in flight keeps the state it started with; the next
	 * frame sees the new setting. */
	if (!bsdk_ap_rnnoise_on()) {
		if (enc->st) {
			rnnoise_destroy(enc->st);
			enc->st = NULL;
		}
		return 0;
	}
	if (!enc->st) {
		enc->st = rnnoise_create(NULL);
		if (!enc->st)
			return 0;  /* no state, no denoise — never fail the frame */
	}

	/* Only 48 kHz mono 10 ms frames (480 samples) are denoised;
	 * anything else passes through untouched. */
	if (af->srate != 48000 || af->ch != 1 || af->sampc != 480)
		return 0;

	sampv = (int16_t *)af->sampv;
	for (i = 0; i < 480; i++)
		in[i] = (float)sampv[i];

	(void)rnnoise_process_frame(enc->st, out, in);

	for (i = 0; i < 480; i++) {
		float v = out[i];
		if (v > 32767.0f)
			v = 32767.0f;
		if (v < -32768.0f)
			v = -32768.0f;
		sampv[i] = (int16_t)v;
	}

	return 0;
}


struct mdt_aufilt ss_rnnoise_filter = {
	.name    = "rnnoise",
	.enabled = true,
	.encupdh = encode_update,
	.ench    = encode_frame,
	.decupdh = NULL,
	.dech    = NULL
};

#endif /* SOFTSTUDIO_RNNOISE */
