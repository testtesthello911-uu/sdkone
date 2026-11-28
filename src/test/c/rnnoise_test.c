/* rnnoise_test.c — host proof that librnnoise actually denoises.
 * 1 s of 48 kHz mono: 0.5 s sine (440 Hz) + white noise, then 0.5 s
 * noise only. Each 10 ms frame (480 samples) goes through
 * rnnoise_process_frame. Metrics:
 *   - noise-only region: output RMS must drop a lot vs input
 *     (RNNoise suppresses steady noise hard; require >= 8 dB).
 *   - sine region: output RMS must stay within 0.5x..1.5x of input
 *     (speech/tone is preserved, not muted).
 * NOTE: rnnoise_process_frame takes float samples in INT16 scale
 * (the upstream demo passes short values straight through as
 * floats) — NOT [-1, 1]. Dividing by 32768 makes the signal ~30 dB
 * too quiet and the RNN passes it through unchanged (verified
 * 2026-11-23: -0.6 dB with [-1, 1], -27 dB with int16 scale).
 * Exit 0 = PASS. No network, no Android. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <rnnoise.h>

#ifdef SOFTSTUDIO_RNNOISE
#include <re.h>
#include <rem_au.h>
#include <rem_aulevel.h>
#include <rem_auframe.h>
#include "audio/ss_rnnoise.h"
#include "api/bsdk.h"
#endif

#define SR 48000
#define FRAMES 100          /* 100 x 10 ms = 1 s */
#define FSZ 480

static double rms(const float *x, int n)
{
	double s = 0;
	int i;
	for (i = 0; i < n; i++)
		s += (double)x[i] * x[i];
	return sqrt(s / n);
}

#ifdef SOFTSTUDIO_RNNOISE
/* One 10 ms frame of 0.5 s sine + white noise, then noise only — the same
 * signal as the direct test, as int16 samples for the filter. */
static void gen_pcm(int16_t *pcm, int f)
{
	int sine_part = (f < 50);
	int i;
	for (i = 0; i < FSZ; i++) {
		float noise = ((float)rand() / RAND_MAX * 2 - 1) * 0.15f * 32768.0f;
		float s = sine_part
			? 0.5f * 32768.0f * sinf(2 * 3.14159265f * 440 * (f * FSZ + i) / SR)
			: 0.0f;
		float v = s + noise;
		pcm[i] = (int16_t)(v > 32767.0f ? 32767 : v < -32768.0f ? -32768 : v);
	}
}

static double rms_s16(const int16_t *x, int n)
{
	double s = 0;
	int i;
	for (i = 0; i < n; i++)
		s += (double)x[i] * x[i];
	return sqrt(s / n);
}

/* Drive the real ss_rnnoise filter through its aufilt hooks and flip the
 * runtime toggle (medut_set_rnnoise / bsdk_ap_set_rnnoise) between frames:
 *   off -> output == input bit-exact (state destroyed, bypass-only)
 *   on  -> >= 8 dB noise-only reduction, sine preserved (fresh state)
 *   off again -> bit-exact again (the destroy/recreate cycle)
 * Returns 1 on pass, 0 on fail.  Needs libre_init for re mem. */
static int filter_toggle_test(void)
{
	struct mdt_aufilt_prm prm;
	struct mdt_aufilt_enc_st *enc = NULL;
	void *fctx = NULL;
	struct auframe af;
	int16_t pcm[FSZ], orig[FSZ];
	double in_sine = 0, out_sine = 0, in_noise = 0, out_noise = 0;
	int f, ok = 1;

	libre_init();

	prm.srate = SR; prm.ch = 1; prm.fmt = AUFMT_S16LE;
	if (ss_rnnoise_filter.encupdh(&enc, &fctx, &ss_rnnoise_filter,
	                              &prm, NULL) != 0 || !enc) {
		printf("FAIL rnnoise.filter_setup: encupdh failed\n");
		libre_close();
		return 0;
	}
	auframe_init(&af, AUFMT_S16LE, pcm, FSZ, SR, 1);

	/* OFF: three frames, each bit-exact (the first destroys the state
	 * created at setup; the rest prove the bypass holds). */
	bsdk_ap_set_rnnoise(false);
	srand(54321);
	for (f = 0; f < 3; f++) {
		gen_pcm(pcm, f);
		memcpy(orig, pcm, sizeof(pcm));
		if (ss_rnnoise_filter.ench(enc, &af) != 0 ||
		    memcmp(pcm, orig, sizeof(pcm)) != 0) {
			printf("FAIL rnnoise.filter_off: frame %d not bit-exact\n", f);
			ok = 0;
		}
	}
	if (ok)
		printf("PASS rnnoise.filter_off: 3 frames bit-exact\n");

	/* ON: 100 fresh frames (state recreated lazily on the first one). */
	bsdk_ap_set_rnnoise(true);
	srand(12345);
	for (f = 0; f < FRAMES; f++) {
		gen_pcm(pcm, f);
		memcpy(orig, pcm, sizeof(pcm));
		if (ss_rnnoise_filter.ench(enc, &af) != 0) {
			printf("FAIL rnnoise.filter_on: frame %d error\n", f);
			ok = 0;
			break;
		}
		if (f >= 5) {
			if (f < 50) {
				in_sine += rms_s16(orig, FSZ);
				out_sine += rms_s16(pcm, FSZ);
			} else {
				in_noise += rms_s16(orig, FSZ);
				out_noise += rms_s16(pcm, FSZ);
			}
		}
	}
	{
		double noise_db = 20 * log10(in_noise / out_noise);
		double sine_ratio = out_sine / in_sine;
		printf("rnnoise.filter: noise-only in=%.4f out=%.4f (reduction %.1f dB)\n",
		       in_noise, out_noise, noise_db);
		printf("rnnoise.filter: sine in=%.4f out=%.4f (ratio %.2f)\n",
		       in_sine, out_sine, sine_ratio);
		if (noise_db < 8.0) {
			printf("FAIL rnnoise.filter_on_noise: %.1f dB < 8 dB\n", noise_db);
			ok = 0;
		} else {
			printf("PASS rnnoise.filter_on_noise: %.1f dB\n", noise_db);
		}
		if (sine_ratio < 0.5 || sine_ratio > 1.5) {
			printf("FAIL rnnoise.filter_on_sine: ratio %.2f outside 0.5..1.5\n",
			       sine_ratio);
			ok = 0;
		} else {
			printf("PASS rnnoise.filter_on_sine: ratio %.2f\n", sine_ratio);
		}
	}

	/* OFF again, after use: bit-exact once more (state destroyed). */
	bsdk_ap_set_rnnoise(false);
	gen_pcm(pcm, 0);
	memcpy(orig, pcm, sizeof(pcm));
	if (ss_rnnoise_filter.ench(enc, &af) != 0 ||
	    memcmp(pcm, orig, sizeof(pcm)) != 0) {
		printf("FAIL rnnoise.filter_off_again: not bit-exact\n");
		ok = 0;
	} else {
		printf("PASS rnnoise.filter_off_again: bit-exact\n");
	}

	mem_deref(enc);
	libre_close();
	return ok;
}
#endif /* SOFTSTUDIO_RNNOISE */

int main(void)
{
	DenoiseState *st = rnnoise_create(NULL);
	float in[FSZ], out[FSZ];
	double in_sine = 0, out_sine = 0, in_noise = 0, out_noise = 0;
	int f, i;
	unsigned seed = 12345;

	if (!st) {
		printf("FAIL rnnoise_create returned NULL\n");
		return 1;
	}
	srand(seed);
	for (f = 0; f < FRAMES; f++) {
		int sine_part = (f < 50);
		for (i = 0; i < FSZ; i++) {
			float noise = ((float)rand() / RAND_MAX * 2 - 1) * 0.15f * 32768.0f;
			float s = sine_part
				? 0.5f * 32768.0f * sinf(2 * 3.14159265f * 440 * (f * FSZ + i) / SR)
				: 0.0f;
			in[i] = s + noise;
		}
		(void)rnnoise_process_frame(st, out, in);
		/* Skip the first 5 frames (filter warm-up) in the metrics. */
		if (f >= 5) {
			if (sine_part) {
				in_sine += rms(in, FSZ);
				out_sine += rms(out, FSZ);
			} else {
				in_noise += rms(in, FSZ);
				out_noise += rms(out, FSZ);
			}
		}
	}
	rnnoise_destroy(st);

	{
		double noise_db = 20 * log10(in_noise / out_noise);
		double sine_ratio = out_sine / in_sine;
		int ok = 1;
		printf("rnnoise: noise-only in=%.4f out=%.4f (reduction %.1f dB)\n",
		       in_noise, out_noise, noise_db);
		printf("rnnoise: sine in=%.4f out=%.4f (ratio %.2f)\n",
		       in_sine, out_sine, sine_ratio);
		if (noise_db < 8.0) {
			printf("FAIL rnnoise.noise_reduction: %.1f dB < 8 dB\n",
			       noise_db);
			ok = 0;
		} else {
			printf("PASS rnnoise.noise_reduction: %.1f dB\n", noise_db);
		}
		if (sine_ratio < 0.5 || sine_ratio > 1.5) {
			printf("FAIL rnnoise.sine_preserved: ratio %.2f outside 0.5..1.5\n",
			       sine_ratio);
			ok = 0;
		} else {
			printf("PASS rnnoise.sine_preserved: ratio %.2f\n", sine_ratio);
		}
#ifdef SOFTSTUDIO_RNNOISE
		if (!filter_toggle_test())
			ok = 0;
#else
		printf("rnnoise.filter: SKIP (SOFTSTUDIO_RNNOISE not in this build)\n");
#endif
		printf("rnnoise_test: %s\n", ok ? "ALL PASSED" : "FAILED");
		return ok ? 0 : 1;
	}
}
