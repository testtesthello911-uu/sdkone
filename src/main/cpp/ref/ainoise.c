/* ainoise.c — RNNoise noise suppression as a baresip audio filter
 * (aufilt, encode path only).
 *
 * v6.4 design used an `ainoise` app module (RNNoise). Upstream
 * baresip 4.13.0 has NO ainoise module, so this is a small local
 * implementation against librnnoise (xiph/rnnoise, BSD license):
 * the filter is registered from baresipsip_engine_init() when the
 * AAR is built with BARESIPSIP_RNNOISE=1. aufilt_register() enables
 * it, so it runs in the audio TX chain after auresamp/auconv and
 * before encode — exactly where a mic noise suppressor belongs.
 *
 * RNNoise works on 10 ms frames at 48 kHz mono (480 samples).
 * Frames at any other rate, channel count or size pass through
 * untouched (documented — e.g. an 8 kHz PCMU call is not denoised,
 * Opus at 48 kHz is). The SpeexDSP NS/VAD from additive voice stays
 * in the chain; RNNoise is an additional, stronger suppressor.
 */
#include <stdlib.h>
#include <re.h>
#include <rem.h>
#include <baresip.h>

#ifdef HAVE_RNNOISE
#include <rnnoise.h>
#endif

struct ainoise_enc {
	struct aufilt_enc_st af;  /* base class */
#ifdef HAVE_RNNOISE
	DenoiseState *st;
#endif
};

static void enc_destructor(void *arg)
{
	struct ainoise_enc *st = arg;

	list_unlink(&st->af.le);
#ifdef HAVE_RNNOISE
	if (st->st)
		rnnoise_destroy(st->st);
#endif
}

static int encode_update(struct aufilt_enc_st **stp, void **ctx,
			 const struct aufilt *af, struct aufilt_prm *prm,
			 const struct audio *au)
{
	struct ainoise_enc *st;
	(void)ctx;
	(void)af;
	(void)au;

	if (!stp || !prm)
		return EINVAL;

	/* Only 16-bit PCM is supported; other formats are rejected
	 * (the filter is then skipped for that stream, like augain). */
	if (prm->fmt != AUFMT_S16LE) {
		warning("ainoise: format not supported (%s)\n",
			aufmt_name(prm->fmt));
		return ENOTSUP;
	}

	st = mem_zalloc(sizeof(*st), enc_destructor);
	if (!st)
		return ENOMEM;

#ifdef HAVE_RNNOISE
	st->st = rnnoise_create(NULL);
	if (!st->st) {
		mem_deref(st);
		return ENOMEM;
	}
#endif

	*stp = (struct aufilt_enc_st *)st;

	return 0;
}

static int encode_frame(struct aufilt_enc_st *st, struct auframe *af)
{
#ifdef HAVE_RNNOISE
	struct ainoise_enc *enc = (struct ainoise_enc *)st;
	float in[480], out[480];
	int16_t *sampv;
	size_t i;

	if (!st || !af || !af->sampv || !af->sampc)
		return EINVAL;

	/* Only 48 kHz mono 10 ms frames (480 samples) are denoised;
	 * anything else passes through untouched. */
	if (af->srate != 48000 || af->ch != 1 || af->sampc != 480)
		return 0;

	sampv = af->sampv;
	/* RNNoise takes float samples in INT16 scale (the demo passes
	 * short values straight through as floats — NOT [-1, 1]).
	 * Dividing by 32768 makes the signal ~30 dB too quiet and the
	 * RNN passes it through unchanged (verified 2026-11-23). */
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
#else
	(void)st;
	(void)af;
#endif
	return 0;
}

static struct aufilt ainoise = {
	.name    = "ainoise",
	.encupdh = encode_update,
	.ench    = encode_frame,
	.decupdh = NULL,
	.dech    = NULL
};

/* Register the filter in the global aufilt list (enabled by
 * aufilt_register). Call once from baresipsip_engine_init().
 * Without HAVE_RNNOISE this is a no-op: the filter is not
 * registered at all (no dead pass-through in the audio chain). */
int ainoise_register(void)
{
#ifdef HAVE_RNNOISE
	aufilt_register(baresip_aufiltl(), &ainoise);
#endif
	return 0;
}
