/* transcode_test.c — host proof for the v14 in-engine transcode
 * (codec/ss_transcode.c): G.711 <-> 48 kHz PCM.
 *
 * A 440 Hz sine at 48 kHz goes pcm48 -> G.711 -> pcm48 and must come
 * back with correlation >= 0.85 (lag search, to allow for the FIR
 * resampler delay; the first two frames are skipped for FIR priming).
 * Both µ-law and A-law.  G.711 quantises to 8 bits, so the round trip
 * is lossy by construction — this is not a bit-exact loopback and is
 * never asserted as one.  Silence encodes to 0xFF (µ-law) / 0xD5
 * (A-law).  Wrong lengths are EINVAL, a short output buffer ENOMEM.
 * Exit 0 = ALL PASSED. No network, no Android. */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdlib.h>
#include <math.h>
#include <errno.h>

#include <re.h>
#include "codec/ss_transcode.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define SR       48000
#define FRAMES   40          /* 400 ms */
#define FSZ      480         /* 10 ms @ 48 kHz */
#define GFSZ     80          /* 10 ms @ 8 kHz */

static int fails = 0;

#define CHECK(cond, ...) do { \
	if (!(cond)) { \
		printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); \
		fails++; \
	} \
} while (0)

/* Correlation with a lag search over +/-2 frames (the FIR resampler
 * delays the signal by a few ms).  Computed on frames [skip, n).
 * The lag step is 1 sample: a 440 Hz tone has a ~109-sample period,
 * so a coarse step lands between periods and reports a low
 * correlation for a perfectly good signal.  Returns the best
 * correlation; the best lag (samples) goes to *best_lag when given. */
static double max_corr(const int16_t *a, const int16_t *b, size_t n,
		       size_t skip_frames, int *best_lag)
{
	double best = -2.0;
	size_t skip = skip_frames * FSZ;
	int lag, blag = 0;

	for (lag = -2 * (int)FSZ; lag <= 2 * (int)FSZ; lag++) {
		double sa = 0, sb = 0, sab = 0;
		size_t i, cnt = 0;
		for (i = skip; i < n; i++) {
			long j = (long)i + lag;
			if (j < (long)skip || j >= (long)n)
				continue;
			double x = a[i], y = b[j];
			sa += x * x;
			sb += y * y;
			sab += x * y;
			cnt++;
		}
		if (cnt == 0 || sa == 0 || sb == 0)
			continue;
		double c = sab / sqrt(sa * sb);
		if (c > best) {
			best = c;
			blag = lag;
		}
	}
	if (best_lag)
		*best_lag = blag;
	return best;
}

static void test_roundtrip(int alaw)
{
	struct medut_transcode *t = NULL;
	static int16_t pcm[FRAMES * FSZ];
	static uint8_t g711[FRAMES * GFSZ];
	static int16_t back[FRAMES * FSZ];
	size_t g711c = sizeof(g711), backc = sizeof(back) / sizeof(int16_t);
	int err;
	size_t i;

	/* 440 Hz sine + 880 Hz harmonic at 48 kHz. */
	for (i = 0; i < FRAMES * FSZ; i++) {
		double v = 0.6 * 32767.0 *
			(sin(2 * M_PI * 440.0 * i / SR) +
			 0.3 * sin(2 * M_PI * 880.0 * i / SR));
		pcm[i] = (int16_t)v;
	}

	err = medut_transcode_create(&t);
	CHECK(err == 0 && t != NULL, "%s: create err %d",
	      alaw ? "alaw" : "ulaw", err);
	if (!t)
		return;

	err = medut_transcode_pcm48_to_g711(t, g711, &g711c, pcm,
					    FRAMES * FSZ, alaw);
	CHECK(err == 0, "%s: pcm48->g711 err %d", alaw ? "alaw" : "ulaw",
	      err);
	CHECK(g711c == FRAMES * GFSZ, "%s: g711 bytes %u, want %u",
	      alaw ? "alaw" : "ulaw", (unsigned)g711c,
	      (unsigned)(FRAMES * GFSZ));

	err = medut_transcode_g711_to_pcm48(t, back, &backc, g711, g711c,
					    alaw);
	CHECK(err == 0, "%s: g711->pcm48 err %d", alaw ? "alaw" : "ulaw",
	      err);
	CHECK(backc == FRAMES * FSZ, "%s: pcm samples %u, want %u",
	      alaw ? "alaw" : "ulaw", (unsigned)backc,
	      (unsigned)(FRAMES * FSZ));

	{
		int blag = 0;
		double c = max_corr(pcm, back, FRAMES * FSZ, 2, &blag);
		printf("  %s round-trip corr %.3f (lag %+d samples)\n",
		       alaw ? "alaw" : "ulaw", c, blag);
		CHECK(c >= 0.85, "%s: round-trip corr %.3f < 0.85",
		      alaw ? "alaw" : "ulaw", c);
	}

	medut_transcode_destroy(t);
}

static void test_silence(void)
{
	struct medut_transcode *t = NULL;
	static int16_t pcm[FSZ];
	static uint8_t g711[GFSZ];
	size_t g711c = sizeof(g711);
	int err;

	memset(pcm, 0, sizeof(pcm));
	CHECK(medut_transcode_create(&t) == 0 && t != NULL,
	      "silence: create failed");
	if (!t)
		return;

	err = medut_transcode_pcm48_to_g711(t, g711, &g711c, pcm, FSZ, 0);
	CHECK(err == 0, "silence ulaw err %d", err);
	if (err == 0) {
		size_t i;
		for (i = 0; i < g711c; i++) {
			if (g711[i] != 0xFF)
				break;
		}
		CHECK(i == g711c, "silence ulaw byte %u = 0x%02x, want 0xFF",
		      (unsigned)i, i < g711c ? g711[i] : 0);
	}

	g711c = sizeof(g711);
	err = medut_transcode_pcm48_to_g711(t, g711, &g711c, pcm, FSZ, 1);
	CHECK(err == 0, "silence alaw err %d", err);
	if (err == 0) {
		size_t i;
		for (i = 0; i < g711c; i++) {
			if (g711[i] != 0xD5)
				break;
		}
		CHECK(i == g711c, "silence alaw byte %u = 0x%02x, want 0xD5",
		      (unsigned)i, i < g711c ? g711[i] : 0);
	}

	medut_transcode_destroy(t);
}

/* v14 (C8 live path): the two PCM resample halves — an 8 kHz tone
 * upsampled to 48 kHz and back must come back with correlation
 * >= 0.85 (lag search, FIR priming skipped).  Pure resample, no
 * G.711 coding, so the loss is FIR-only. */
static double max_corr8(const int16_t *a, const int16_t *b, size_t n)
{
	double best = -2.0;
	int lag;

	for (lag = -160; lag <= 160; lag++) {
		double sa = 0, sb = 0, sab = 0;
		size_t i, cnt = 0;
		for (i = 160; i < n; i++) {
			long j = (long)i + lag;
			if (j < 160 || j >= (long)n)
				continue;
			double x = a[i], y = b[j];
			sa += x * x; sb += y * y; sab += x * y;
			cnt++;
		}
		if (cnt == 0 || sa == 0 || sb == 0)
			continue;
		double c = sab / sqrt(sa * sb);
		if (c > best)
			best = c;
	}
	return best;
}

static void test_pcm_roundtrip(void)
{
	struct medut_transcode *t = NULL;
	static int16_t pcm8[800], pcm48[4800], back8[800];
	size_t outc;
	double corr;
	int err, i;

	CHECK(medut_transcode_create(&t) == 0 && t != NULL,
	      "pcm: create failed");
	if (!t)
		return;

	/* 440 Hz tone at 8 kHz, 100 ms. */
	for (i = 0; i < 800; i++)
		pcm8[i] = (int16_t)(12000.0 * sin(2.0 * M_PI * 440.0 * i / 8000));

	outc = 4800;
	err = medut_transcode_pcm8_to_pcm48(t, pcm48, &outc, pcm8, 800);
	CHECK(err == 0 && outc == 4800,
	      "pcm8->48: err %d out %zu, want 0/4800", err, outc);

	outc = 800;
	err = medut_transcode_pcm48_to_pcm8(t, back8, &outc, pcm48, 4800);
	CHECK(err == 0 && outc == 800,
	      "pcm48->8: err %d out %zu, want 0/800", err, outc);

	corr = max_corr8(pcm8, back8, 800);
	printf("  pcm 8k<->48k round-trip corr=%.3f\n", corr);
	CHECK(corr >= 0.85, "pcm round-trip corr %.3f < 0.85", corr);

	/* Error paths: wrong lengths, short buffer, NULL handle. */
	outc = 4800;
	err = medut_transcode_pcm8_to_pcm48(t, pcm48, &outc, pcm8, 81);
	CHECK(err == EINVAL, "pcm8 81 samples -> err %d, want EINVAL", err);
	outc = 100;
	err = medut_transcode_pcm8_to_pcm48(t, pcm48, &outc, pcm8, 800);
	CHECK(err == ENOMEM, "pcm short buffer -> err %d, want ENOMEM", err);
	outc = 800;
	err = medut_transcode_pcm48_to_pcm8(NULL, back8, &outc, pcm48, 4800);
	CHECK(err == EINVAL, "pcm null handle -> err %d, want EINVAL", err);

	medut_transcode_destroy(t);
}

static void test_errors(void)
{
	struct medut_transcode *t = NULL;
	static int16_t pcm[FSZ];
	static uint8_t g711[GFSZ];
	static uint8_t g711_big[160];
	size_t outc;
	int err;

	CHECK(medut_transcode_create(&t) == 0 && t != NULL,
	      "errors: create failed");
	if (!t)
		return;

	/* Wrong input lengths. */
	outc = FSZ;
	err = medut_transcode_g711_to_pcm48(t, pcm, &outc, g711_big, 81, 0);
	CHECK(err == EINVAL, "g711 81 bytes -> err %d, want EINVAL", err);
	outc = GFSZ;
	err = medut_transcode_pcm48_to_g711(t, g711, &outc, pcm, 481, 0);
	CHECK(err == EINVAL, "pcm 481 samples -> err %d, want EINVAL", err);

	/* Output buffer too small. */
	outc = 100;
	err = medut_transcode_g711_to_pcm48(t, pcm, &outc, g711, GFSZ, 0);
	CHECK(err == ENOMEM, "short pcm buffer -> err %d, want ENOMEM", err);
	outc = 10;
	err = medut_transcode_pcm48_to_g711(t, g711, &outc, pcm, FSZ, 0);
	CHECK(err == ENOMEM, "short g711 buffer -> err %d, want ENOMEM", err);

	/* NULL handle. */
	outc = FSZ;
	err = medut_transcode_g711_to_pcm48(NULL, pcm, &outc, g711, GFSZ, 0);
	CHECK(err == EINVAL, "null handle -> err %d, want EINVAL", err);

	medut_transcode_destroy(t);
}

int main(void)
{
	libre_init();

	test_roundtrip(0);
	test_roundtrip(1);
	test_silence();
	test_pcm_roundtrip();
	test_errors();

	libre_close();

	if (fails) {
		printf("transcode_test: %d FAILURES\n", fails);
		return 1;
	}
	printf("transcode_test: ALL PASSED\n");
	return 0;
}
