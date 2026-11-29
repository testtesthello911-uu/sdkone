/**
 * @file ss_limiter.c
 *
 * Soft limiter (peak clamp), v14 (SoftDial v5.19).
 *
 * Why: the gains in this chain can push a loud talker over full scale —
 * the AGC targets −20 dBFS but a shout arrives faster than its 70 dB/s
 * down-ramp, the APM's GainController1 is adaptive, and a far-end clip
 * arrives already clipped.  A hard clip at 32767 squares the wave and
 * the distortion survives Opus; a soft clamp bends it.  ±0.98 (±32107)
 * leaves headroom for the resampler's FIR ringing on RX (auresamp runs
 * after this filter on RX) and for the device to add its own gain.
 *
 * What it is not: a compressor, an AGC, a lookahead limiter.  It has no
 * state, no attack/release, no threshold curve — above the knee the gain
 * is 1/x, below it 1.  It costs one pass over the frame and cannot pump.
 *
 * Placement: registered LAST in bsdk_audio_processing_init(), after
 * ss_auresamp_filter, so on TX it runs after the whole chain (clamp at
 * the encode boundary, at the codec rate) and on RX it runs first (the
 * decoded frame is clamped before spk_gain and the player).  Ungated:
 * ON and OFF builds alike, encode and decode.
 */

#include <math.h>
#include <stdint.h>
#include <string.h>
#include <re.h>
#include <rem.h>
#include "ss_limiter.h"
#include "../core/mdt_mod.h"

/* ±0.98 of full scale. */
#define LIMITER_THRESHOLD 0.98f
#define LIMITER_MAX       ((int16_t)(LIMITER_THRESHOLD * 32767.0f))


/* The limiter is stateless (no per-call state), but the aufilt chain
 * requires every update handler to allocate a state: aufilt_setup()
 * dereferences it unconditionally (encst->af = af) and appends it to
 * the chain list.  An update that returns 0 without allocating
 * segfaults the callee at answer time (CI voice-test, v14 attempt 2)
 * — the first setup that reaches the limiter dereferences NULL.
 * So each direction gets an (empty) state with a destructor that
 * unlinks it from the chain, like every other aufilt. */
struct ss_limiter_enc {
	struct mdt_aufilt_enc_st base;
};

struct ss_limiter_dec {
	struct mdt_aufilt_dec_st base;
};

static void enc_destructor(void *arg)
{
	struct ss_limiter_enc *st = arg;

	list_unlink(&st->base.le);
}

static void dec_destructor(void *arg)
{
	struct ss_limiter_dec *st = arg;

	list_unlink(&st->base.le);
}


static int encode_update(struct mdt_aufilt_enc_st **stp, void **ctx,
			 const struct mdt_aufilt *af, struct mdt_aufilt_prm *prm,
			 const struct mdt_audio *au)
{
	struct ss_limiter_enc *st;
	(void)ctx; (void)af; (void)prm; (void)au;

	if (!stp)
		return EINVAL;

	st = mem_zalloc(sizeof(*st), enc_destructor);
	if (!st)
		return ENOMEM;

	*stp = (struct mdt_aufilt_enc_st *)st;
	return 0;
}


static int decode_update(struct mdt_aufilt_dec_st **stp, void **ctx,
			 const struct mdt_aufilt *af, struct mdt_aufilt_prm *prm,
			 const struct mdt_audio *au)
{
	struct ss_limiter_dec *st;
	(void)ctx; (void)af; (void)prm; (void)au;

	if (!stp)
		return EINVAL;

	st = mem_zalloc(sizeof(*st), dec_destructor);
	if (!st)
		return ENOMEM;

	*stp = (struct mdt_aufilt_dec_st *)st;
	return 0;
}


/* Soft clamp, in place, S16LE only.  Below the threshold the sample is
 * untouched; above it, s = sign * (thr + (1 - thr) * tanh((|s| - thr) /
 * (1 - thr) * 0.5)) — a knee that bends toward full scale without ever
 * reaching it.  The tanh is per-sample; at 48 kHz a 20 ms frame is 960
 * samples and the cost is negligible next to the codec. */
static int clamp_frame(struct auframe *af)
{
	if (af->fmt != AUFMT_S16LE)
		return 0;

	int16_t *p = (int16_t *)af->sampv;
	size_t n = af->sampc;

	for (size_t i = 0; i < n; i++) {
		int16_t s = p[i];
		if (s > LIMITER_MAX || s < -LIMITER_MAX) {
			float x = (float)s / 32767.0f;
			float ax = fabsf(x);
			float y = LIMITER_THRESHOLD +
				  (1.0f - LIMITER_THRESHOLD) *
				  tanhf((ax - LIMITER_THRESHOLD) /
					(1.0f - LIMITER_THRESHOLD) * 0.5f);
			p[i] = (int16_t)(copysignf(y, x) * 32767.0f);
		}
	}

	return 0;
}


static int encode(struct mdt_aufilt_enc_st *st, struct auframe *af)
{
	(void)st;
	return clamp_frame(af);
}


static int decode(struct mdt_aufilt_dec_st *st, struct auframe *af)
{
	(void)st;
	return clamp_frame(af);
}


struct mdt_aufilt ss_limiter_filter = {
	.name    = "ss_limiter",
	.enabled = true,
	.encupdh = encode_update,
	.ench    = encode,
	.decupdh = decode_update,
	.dech    = decode
};
