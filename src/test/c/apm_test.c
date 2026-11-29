/* apm_test.c — host proof for the WebRTC APM (additive voice: AEC3 + NS).
 * Drives the APM through Medut's C interface (webrtc_apm.h), 48 kHz mono
 * 10 ms frames (480 samples):
 *   AEC: the far-end (render) tone is fed as the echo reference, and the
 *        near-end (capture) input is the SAME tone (the mic hearing the
 *        speaker).  After convergence the capture output must be strongly
 *        suppressed: require > 15 dB (BareSip measured 28.4 dB, eXosip
 *        47.5 dB on their setups — this test's bar is deliberately lower
 *        because the echo path here is ideal, not a room).
 *   NS:  white-noise-only capture (no far-end) must come out quieter:
 *        require > 5 dB (eXosip measured 7.4 dB).
 * AGC is NOT measured here: this APM config enables AEC + NS + the
 * high-pass filter only (webrtc_apm.cpp) — the AGC in SoftStudio is
 * Medut's own bsdk_agc aufilt (RMS normaliser to -20 dBFS), which is
 * static inside processing.c and is proven by the voice test's TX
 * level instead.  That is recorded honestly, not faked.
 * Exit 0 = ALL PASSED.
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdlib.h>
#include <math.h>

#include "audio/webrtc_apm.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define SRATE 48000
#define FR10  (SRATE / 100)   /* 480 samples = 10 ms */

static int passed, failed;

static void check(const char *name, int ok)
{
	if (ok) { passed++; printf("PASS %s\n", name); }
	else    { failed++; printf("FAIL %s\n", name); }
}

static double rms(const int16_t *x, size_t n)
{
	double s = 0;
	size_t i;
	for (i = 0; i < n; i++)
		s += (double)x[i] * x[i];
	return sqrt(s / n);
}

static double db(double ratio)
{
	return 20.0 * log10(ratio);
}

int main(void)
{
	struct bsdk_apm *apm;
	int16_t render[FR10], capture[FR10], scratch[FR10];
	int i, err;
	double in_rms, out_rms;

	check("apm.lib_available", bsdk_webrtc_lib_available());
	apm = bsdk_apm_create();
	check("apm.create", apm != NULL);
	if (!apm)
		return 1;
	bsdk_apm_configure(apm, true, true, 1);  /* v14 (H-S1-3): kModerate, the new default */

	/* ---- AEC: identical tone on render + capture ---- */
	in_rms = out_rms = 0;
	for (i = 0; i < 300; i++) {
		int j;
		/* Same tone, same phase: the mic hears the speaker. */
		for (j = 0; j < FR10; j++) {
			int16_t v = (int16_t)(10000.0 * sin(2.0 * M_PI * 440.0 *
				(i * FR10 + j) / SRATE));
			render[j] = v;
			capture[j] = v;
		}
		err = bsdk_apm_render(apm, render, scratch, SRATE, 1);
		if (err)
			break;
		memcpy(capture, render, sizeof(capture));
		err = bsdk_apm_capture(apm, capture, SRATE, 1);
		if (err)
			break;
		/* Measure only the last 50 frames (converged). */
		if (i >= 250) {
			in_rms += rms(render, FR10);
			out_rms += rms(capture, FR10);
		}
	}
	check("apm.aec_frames_ok", err == 0);
	if (in_rms > 0 && out_rms > 0) {
		double sup = db(in_rms / out_rms);
		printf("  aec: in=%.1f out=%.1f suppression=%.1f dB\n",
		       in_rms / 50, out_rms / 50, sup);
		check("apm.aec_suppression", sup > 15.0);
	} else {
		check("apm.aec_suppression", 0);
	}

	/* ---- NS: white noise only, no far-end ---- */
	bsdk_apm_destroy(apm);
	apm = bsdk_apm_create();
	check("apm.recreate", apm != NULL);
	if (!apm)
		return 1;
	bsdk_apm_configure(apm, true, true, 1);  /* v14 (H-S1-3): kModerate, the new default */
	srand(12345);
	in_rms = out_rms = 0;
	for (i = 0; i < 200; i++) {
		int j;
		for (j = 0; j < FR10; j++) {
			render[j] = 0;
			capture[j] = (int16_t)((rand() % 20001) - 10000);
		}
		err = bsdk_apm_render(apm, render, scratch, SRATE, 1);
		if (err)
			break;
		/* Measure the input RMS before processing, the output
		 * RMS after — same frame, no assumptions about rand(). */
		in_rms += rms(capture, FR10);
		err = bsdk_apm_capture(apm, capture, SRATE, 1);
		if (err)
			break;
		if (i >= 150)
			out_rms += rms(capture, FR10);
	}
	check("apm.ns_frames_ok", err == 0);
	if (in_rms > 0 && out_rms > 0) {
		double sup = db((in_rms / 200) / (out_rms / 50));
		printf("  ns: in=%.1f out=%.1f suppression=%.1f dB\n",
		       in_rms / 200, out_rms / 50, sup);
		check("apm.ns_suppression", sup > 5.0);
	} else {
		check("apm.ns_suppression", 0);
	}

	bsdk_apm_destroy(apm);

	printf("apm_test: %d passed, %d failed\n", passed, failed);
	return failed ? 1 : 0;
}
