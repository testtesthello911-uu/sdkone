/**
 * @file ss_rnnoise.c  SoftStudio: RNNoise noise suppression as a Medut
 * audio filter (mdt_aufilt, encode AND decode path — v14).
 *
 * Adapted from the BareSip v6.4 `ainoise` filter (BareSip v3 donor,
 * BSD-3-Clause): RNNoise works on 10 ms frames at 48 kHz mono
 * (480 samples).  Frames at 48 kHz are denoised natively; 8/16 kHz
 * mono frames are upsampled to 48 kHz, denoised and downsampled back
 * (v5.18) — before that, an 8 kHz PCMU call was not denoised at all.
 * Other rates, channel counts or non-10 ms-multiple sizes pass
 * through untouched.  The filter is registered FIRST on TX in
 * bsdk_audio_processing_init() (processing.c), so it denoises the raw
 * mic signal before mic-gain / WebRTC NS / AGC / AEC; on RX it runs
 * last (decode filters run in reverse registration order), so it
 * denoises the decoded frame before spk_gain and the player.
 *
 * v14: the decode path.  The peer's background noise used to reach the
 * speaker untouched — the encode denoiser only ever cleaned our own
 * mic.  Encode and decode each keep their own DenoiseState and their
 * own resamplers (the RNN is stateful and the two directions are
 * independent streams); the frame code is shared (rnnoise_run).
 * The same runtime toggle gates both directions.
 *
 * RNNoise takes float samples in INT16 scale (the demo passes short
 * values straight through as floats — NOT [-1, 1]).  Dividing by 32768
 * makes the signal ~30 dB too quiet and the RNN passes it through
 * unchanged (verified 2026-11-23, BareSip v2).
 *
 * v5.18: 8/16 kHz frames are denoised too — upsampled to 48 kHz with
 * libre auresamp (integer ratios 6 and 3), denoised in 480-sample
 * chunks, downsampled back.  A G.711 call's mic signal used to pass
 * through untouched, so the additive chain's denoiser did nothing on
 * the codec Bangladesh uses most.  Non-multiple-of-10 ms frames and
 * non-mono frames still pass through (safe fallback).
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

/* One direction's RNN state.  Encode and decode each own one (v14):
 * the RNN is stateful and the two directions are independent streams,
 * so they must never share a DenoiseState or a resampler. */
struct rnnoise_path {
	DenoiseState *st;
	/* v5.18: persistent resamplers for the 8/16 kHz path.  The FIR
	 * state is streaming state — it must survive across frames of one
	 * call, so it lives here, not on the stack.  auresamp_init() zeroes
	 * the struct; the FIR taps are static tables, so there is nothing
	 * to free in the destructor. */
	struct auresamp up;    /* in-rate -> 48 kHz */
	struct auresamp down;  /* 48 kHz -> in-rate */
	uint32_t resamp_rate;  /* rate the resamplers are set up for */
	bool resamp_ok;
};


struct ss_rnnoise_enc {
	struct mdt_aufilt_enc_st af;  /* base class */
	struct rnnoise_path path;
};


struct ss_rnnoise_dec {
	struct mdt_aufilt_dec_st af;  /* base class */
	struct rnnoise_path path;
};


static void path_dtor(struct rnnoise_path *p)
{
	if (p->st) {
		rnnoise_destroy(p->st);
		p->st = NULL;
	}
}


static void enc_destructor(void *arg)
{
	struct ss_rnnoise_enc *st = arg;

	list_unlink(&st->af.le);
	path_dtor(&st->path);
}


static void dec_destructor(void *arg)
{
	struct ss_rnnoise_dec *st = arg;

	list_unlink(&st->af.le);
	path_dtor(&st->path);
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

	st->path.st = rnnoise_create(NULL);
	if (!st->path.st) {
		mem_deref(st);
		return ENOMEM;
	}

	*stp = (struct mdt_aufilt_enc_st *)st;

	return 0;
}


static int decode_update(struct mdt_aufilt_dec_st **stp, void **ctx,
			 const struct mdt_aufilt *af,
			 struct mdt_aufilt_prm *prm,
			 const struct mdt_audio *au)
{
	struct ss_rnnoise_dec *st;
	(void)ctx;
	(void)af;
	(void)au;

	if (!stp || !prm)
		return EINVAL;

	if (prm->fmt != AUFMT_S16LE) {
		MDT_WARN("rnnoise: format not supported (%s)\n",
			 aufmt_name(prm->fmt));
		return ENOTSUP;
	}

	st = mem_zalloc(sizeof(*st), dec_destructor);
	if (!st)
		return ENOMEM;

	st->path.st = rnnoise_create(NULL);
	if (!st->path.st) {
		mem_deref(st);
		return ENOMEM;
	}

	*stp = (struct mdt_aufilt_dec_st *)st;

	return 0;
}


/* Shared frame runner (v14): one direction's path, either the encoder's
 * or the decoder's.  The toggle/state rules are the same both ways. */
static int rnnoise_run(struct rnnoise_path *p, struct auframe *af,
		       bool decode)
{
	float in[480], out[480];
	int16_t *sampv;
	size_t i;

	if (!p || !af || !af->sampv || !af->sampc)
		return EINVAL;

	/* Runtime toggle (medut_set_rnnoise / medut_set_rnnoise_mode,
	 * v14 H-S1-1 mode-split): the encode path runs in mode >= 1,
	 * the decode path only in mode 2.  Off is a bit-exact
	 * pass-through.
	 * The state is destroyed on disable and recreated lazily on enable —
	 * bypass-only, no keep-warm: the RNN must not burn CPU while off.
	 * A fresh state on re-enable matches the gate/AGC pattern in
	 * processing.c (fresh state when switched back on).  Destroy/recreate
	 * here, on the audio thread that owns the state, never from the setter.
	 * A frame already in flight keeps the state it started with; the next
	 * frame sees the new setting. */
	if (decode ? !bsdk_ap_rnnoise_decode_on() : !bsdk_ap_rnnoise_on()) {
		if (p->st) {
			rnnoise_destroy(p->st);
			p->st = NULL;
		}
		return 0;
	}
	if (!p->st) {
		p->st = rnnoise_create(NULL);
		if (!p->st)
			return 0;  /* no state, no denoise — never fail the frame */
	}

	/* Only 48 kHz mono 10 ms frames (480 samples) are denoised
	 * natively; 8/16 kHz mono frames are upsampled, denoised in
	 * 480-sample chunks and downsampled back (v5.18).  Anything else
	 * passes through untouched. */
	if (af->srate != 48000 || af->ch != 1 || af->sampc != 480) {
		if (af->ch != 1)
			return 0;
		if (af->srate != 8000 && af->srate != 16000)
			return 0;
		/* Only whole 10 ms chunks: a partial tail stays untouched
		 * rather than being resampled with a made-up length. */
		if (af->sampc % (af->srate / 100) != 0)
			return 0;
		if (!p->resamp_ok || p->resamp_rate != af->srate) {
			auresamp_init(&p->up);
			auresamp_init(&p->down);
			if (auresamp_setup(&p->up, af->srate, 1,
					   48000, 1) != 0)
				return 0;
			if (auresamp_setup(&p->down, 48000, 1,
					   af->srate, 1) != 0) {
				p->resamp_ok = false;
				return 0;
			}
			p->resamp_rate = af->srate;
			p->resamp_ok = true;
		}
		{
			size_t chunk = af->srate / 100; /* 80 @ 8k, 160 @ 16k */
			size_t nchunks = af->sampc / chunk;
			int16_t *sampv = (int16_t *)af->sampv;
			size_t c, i;
			for (c = 0; c < nchunks; c++) {
				int16_t up[480];
				/* v14: the downsample scratch must hold the
				 * INPUT length (480), not the decimated
				 * count — libre FIR-filters in place at the
				 * input length first (resamp.c), so a
				 * chunk-sized buffer returns ENOMEM and the
				 * frame was silently skipped (v5.18 bug: no
				 * 8/16 kHz frame was ever denoised). */
				int16_t dn_full[480];
				size_t upc = 480;
				size_t dnc = 480;
				float in[480], out[480];
				if (auresamp(&p->up, up, &upc,
					     sampv + c * chunk, chunk) != 0)
					continue;
				if (upc != 480)
					continue;
				for (i = 0; i < 480; i++)
					in[i] = (float)up[i];
				(void)rnnoise_process_frame(p->st, out, in);
				for (i = 0; i < 480; i++) {
					float v = out[i];
					if (v > 32767.0f)
						v = 32767.0f;
					if (v < -32768.0f)
						v = -32768.0f;
					up[i] = (int16_t)v;
				}
				if (auresamp(&p->down, dn_full, &dnc,
					     up, 480) != 0)
					continue;
				if (dnc != chunk)
					continue;
				for (i = 0; i < chunk; i++)
					sampv[c * chunk + i] = dn_full[i];
			}
		}
		return 0;
	}

	sampv = (int16_t *)af->sampv;
	for (i = 0; i < 480; i++)
		in[i] = (float)sampv[i];

	(void)rnnoise_process_frame(p->st, out, in);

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


static int encode_frame(struct mdt_aufilt_enc_st *st, struct auframe *af)
{
	if (!st)
		return EINVAL;
	return rnnoise_run(&((struct ss_rnnoise_enc *)st)->path, af, false);
}


static int decode_frame(struct mdt_aufilt_dec_st *st, struct auframe *af)
{
	if (!st)
		return EINVAL;
	return rnnoise_run(&((struct ss_rnnoise_dec *)st)->path, af, true);
}


struct mdt_aufilt ss_rnnoise_filter = {
	.name    = "rnnoise",
	.enabled = true,
	.encupdh = encode_update,
	.ench    = encode_frame,
	.decupdh = decode_update,
	.dech    = decode_frame
};

#endif /* SOFTSTUDIO_RNNOISE */
