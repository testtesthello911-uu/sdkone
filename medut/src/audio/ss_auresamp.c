/**
 * @file ss_auresamp.c  SoftStudio: sample-rate conversion as a Medut
 * audio filter (mdt_aufilt), both directions.
 *
 * Adapted from the BareSip v6.4 `auresamp` module (BSD-3-Clause): the
 * resampler sits between the codec and the device and rewrites the
 * frame's rate in place — TX: device rate -> codec rate, RX: codec
 * rate -> play rate.  Without it the live 1:1 path has no converter
 * at all: audio.c drops a frame whose rate differs from the codec
 * ("Use module auresamp!") and aureceiver.c only warns about a frame
 * whose rate differs from the player — so a G.711 call (8 kHz codec)
 * on a 48 kHz device lost its TX entirely, and its RX played at the
 * wrong speed.  That is the C-C3 gap from the media audit.
 *
 * Placement: registered LAST in bsdk_audio_processing_init(), so on TX
 * it runs after the whole chain (RNNoise / WebRTC / AEC / gains all
 * see the device's native rate and the resample happens at the encode
 * boundary), and on RX it runs first (the decoded frame is resampled
 * to the play rate before spk_gain and the player).  The RX filters
 * run in reverse list order (aurecv_process_decfilt), so LAST
 * registered = FIRST on RX.  When the rates already match it is a
 * no-op pass-through — an Opus call on a 48 kHz device costs nothing.
 *
 * Integer ratios use libre's FIR auresamp (anti-aliased).  A
 * non-integer pair (e.g. 8 kHz codec on a 44.1 kHz device) falls back
 * to plain linear interpolation — lower quality than the FIR path,
 * but smooth audio instead of dropped frames.  S16LE only; any other
 * format passes through untouched (today's behaviour, no regression).
 *
 * Built unconditionally: libre always ships auresamp, and the fix is
 * core to every call, ON and OFF builds alike.
 */

#include <stdlib.h>
#include <stdint.h>
#include <re.h>
#include <rem.h>
#include "ss_auresamp.h"
#include "../api/bsdk.h"   /* MDT_* logging */


struct ss_auresamp_st {
	union {
		struct mdt_aufilt_enc_st eaf;
		struct mdt_aufilt_dec_st daf;
	} u;                     /* inheritance */

	int16_t *rsampv;         /* resampled data (owned) */
	size_t rsampsz;          /* size of rsampv buffer, bytes */
	struct auresamp resamp;  /* FIR resampler (integer ratios) */
	struct mdt_aufilt_prm oprm;  /* filter output parameters */
	bool linear;             /* non-integer ratio: linear fallback */
	bool logged;
};


static void common_destructor(struct ss_auresamp_st *st)
{
	mem_deref(st->rsampv);
}


static void enc_destructor(void *arg)
{
	struct ss_auresamp_st *st = arg;

	list_unlink(&st->u.eaf.le);
	common_destructor(st);
}


static void dec_destructor(void *arg)
{
	struct ss_auresamp_st *st = arg;

	list_unlink(&st->u.daf.le);
	common_destructor(st);
}


static int rsampv_check_size(struct ss_auresamp_st *st, struct auframe *af)
{
	size_t ptime;
	size_t psize;

	ptime = af->sampc * 1000 / af->srate;
	psize = ptime * st->oprm.srate * st->oprm.ch *
		aufmt_sample_size(af->fmt) / 1000;

	/* auresamp minimum output size is the input size */
	if (psize < auframe_size(af))
		psize = auframe_size(af);
	if (st->rsampsz < psize) {
		st->rsampsz = 0;
		st->rsampv = mem_deref(st->rsampv);
		st->rsampv = mem_zalloc(psize, NULL);
	}

	if (!st->rsampv)
		return ENOMEM;

	st->rsampsz = psize;
	return 0;
}


/* Linear interpolation for rate pairs the FIR resampler refuses
 * (non-integer ratio, e.g. 8000 <-> 44100).  outc is exact for whole
 * 10/20 ms frames at standard rates; a truncated tail loses at most
 * one sample per frame. */
static void resample_linear(int16_t *outv, size_t outc,
			    const int16_t *inv, size_t inc)
{
	size_t i;

	if (!outc || !inc)
		return;

	for (i = 0; i < outc; i++) {
		uint64_t pos = (uint64_t)i * inc / outc;
		size_t p0 = (size_t)pos;
		size_t p1 = p0 + 1 < inc ? p0 + 1 : p0;
		uint32_t frac = (uint32_t)(((uint64_t)i * inc % outc) * 256 / outc);
		int32_t v = (int32_t)inv[p0] * (int32_t)(256 - frac)
			  + (int32_t)inv[p1] * (int32_t)frac;
		outv[i] = (int16_t)(v / 256);
	}
}


static int resamp_setup(struct ss_auresamp_st *st, struct auframe *af)
{
	int err;

	err = auresamp_setup(&st->resamp, af->srate, af->ch,
			     st->oprm.srate, st->oprm.ch);
	if (err == ENOTSUP && af->ch == 1 && st->oprm.ch == 1) {
		/* Non-integer ratio, mono: linear interpolation instead
		 * of a dropped frame.  The FIR state is left untouched.
		 * Stereo non-integer pairs pass through (today's
		 * behaviour) — the linear fallback must not interpolate
		 * across interleaved channels. */
		st->linear = true;
		return rsampv_check_size(st, af);
	}
	if (err) {
		MDT_WARN("auresamp: setup %u/%u -> %u/%u failed (%m)\n",
			 af->srate, af->ch,
			 st->oprm.srate, st->oprm.ch, err);
		return err;
	}

	st->linear = false;
	return rsampv_check_size(st, af);
}


static int common_update(struct ss_auresamp_st **stp,
			 struct mdt_aufilt_prm *oprm, mem_destroy_h *dh)
{
	struct ss_auresamp_st *st;

	if (!stp || !oprm)
		return EINVAL;

	if (!oprm->ch || !oprm->srate)
		return EINVAL;

	if (*stp)
		return 0;

	st = mem_zalloc(sizeof(*st), dh);
	if (!st)
		return ENOMEM;

	st->oprm = *oprm;
	auresamp_init(&st->resamp);

	*stp = st;
	return 0;
}


static int common_resample(struct ss_auresamp_st *st, struct auframe *af)
{
	size_t rsampc;
	int err = 0;

	if (!st || !af || !af->sampv || !af->sampc)
		return EINVAL;

	/* S16LE only — any other format passes through untouched. */
	if (af->fmt != AUFMT_S16LE || st->oprm.fmt != AUFMT_S16LE)
		return 0;

	if (!af->ch || !af->srate)
		return EINVAL;

	/* Rates already match: no-op, free any buffer from a previous
	 * codec so it is not held for the rest of the call. */
	if (st->oprm.srate == af->srate && st->oprm.ch == af->ch) {
		st->rsampsz = 0;
		st->rsampv = mem_deref(st->rsampv);
		return 0;
	}

	if (!st->logged) {
		MDT_INFO("auresamp: resample %u/%u -> %u/%u\n",
			 af->srate, af->ch,
			 st->oprm.srate, st->oprm.ch);
		st->logged = true;
	}

	if (st->resamp.irate != af->srate || st->resamp.ich != af->ch ||
	    st->resamp.orate != st->oprm.srate || st->resamp.och != st->oprm.ch)
		err = resamp_setup(st, af);
	else
		err = rsampv_check_size(st, af);

	if (err)
		return err;

	rsampc = st->rsampsz / aufmt_sample_size(af->fmt);
	if (st->linear) {
		rsampc = af->sampc * st->oprm.srate / af->srate;
		if (rsampc * aufmt_sample_size(af->fmt) > st->rsampsz)
			return ENOMEM;
		resample_linear(st->rsampv, rsampc,
				(const int16_t *)af->sampv, af->sampc);
	}
	else {
		err = auresamp(&st->resamp, st->rsampv, &rsampc,
			       (const int16_t *)af->sampv, af->sampc);
		if (err) {
			MDT_WARN("auresamp: resample error (%m)\n", err);
			return err;
		}
	}

	af->sampc = rsampc;
	af->fmt   = st->oprm.fmt;
	af->srate = st->oprm.srate;
	af->ch    = st->oprm.ch;
	af->sampv = st->rsampv;

	return 0;
}


static int encode_update(struct mdt_aufilt_enc_st **stp, void **ctx,
			 const struct mdt_aufilt *af,
			 struct mdt_aufilt_prm *prm,
			 const struct mdt_audio *au)
{
	struct ss_auresamp_st **cstp = (struct ss_auresamp_st **) stp;
	(void)af;
	(void)ctx;
	(void)au;

	/* prm is the codec: the TX target rate is the codec rate. */
	return common_update(cstp, prm, enc_destructor);
}


static int decode_update(struct mdt_aufilt_dec_st **stp, void **ctx,
			 const struct mdt_aufilt *af,
			 struct mdt_aufilt_prm *prm,
			 const struct mdt_audio *au)
{
	struct ss_auresamp_st **cstp = (struct ss_auresamp_st **) stp;
	(void)af;
	(void)ctx;
	(void)au;

	/* prm is the codec overridden by srate_play: the RX target rate
	 * is the play rate. */
	return common_update(cstp, prm, dec_destructor);
}


static int encode(struct mdt_aufilt_enc_st *st, struct auframe *af)
{
	return common_resample((struct ss_auresamp_st *)st, af);
}


static int decode(struct mdt_aufilt_dec_st *st, struct auframe *af)
{
	return common_resample((struct ss_auresamp_st *)st, af);
}


struct mdt_aufilt ss_auresamp_filter = {
	.name    = "ss_auresamp",
	.enabled = true,
	.encupdh = encode_update,
	.ench    = encode,
	.decupdh = decode_update,
	.dech    = decode
};
