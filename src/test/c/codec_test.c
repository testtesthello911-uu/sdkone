/* codec_test.c — host proof for the SoftStudio codecs (G.711, G.722,
 * AMR-NB, Codec2, Opus).  Each codec round-trips tone frames through
 * its own library (the same libraries the AAR links) and the decoded
 * output must correlate with the original (lag search, to allow for
 * codec lookahead/delay):
 *   G.711 u-law (libre)  corr > 0.95   (near-lossless)
 *   G.722 (SpanDSP)      corr > 0.90
 *   AMR-NB MR122         corr > 0.80   (steady-state frame, see below)
 *   Codec2 2400          pitch + energy (see below — NOT waveform corr)
 *   Opus 48 kHz          corr > 0.90
 * AMR-NB and Codec2 are predictive/parametric codecs with a start-up
 * transient (lookahead, pitch tracking): a single-frame round trip
 * measures the transient, not the codec.  Those two run 10
 * consecutive frames of one continuous tone and measure the LAST
 * frame (steady state).  Codec2 is a parametric vocoder — its
 * synthesis is phase-incoherent, so waveform correlation is
 * meaningless for it (measured 0.17 on a tone whose pitch and energy
 * it preserved exactly; the system libcodec2 gives the identical
 * numbers, so the build is fine).  Its proof is pitch + energy:
 * a 120 Hz vowel-like harmonic stack must come back at ~120 Hz
 * with comparable RMS.  Exit 0 = ALL PASSED.
 * No network, no Android.
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <math.h>

#include <re.h>
#include <rem_g711.h>
#include <spandsp.h>
#include <interf_enc.h>
#include <interf_dec.h>
#include <codec2/codec2.h>
#include <opus/opus.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static int passed, failed;

static void check(const char *name, int ok)
{
	if (ok) { passed++; printf("PASS %s\n", name); }
	else    { failed++; printf("FAIL %s\n", name); }
}

/* Max normalised cross-correlation over a lag window (samples). */
static double max_corr(const int16_t *a, const int16_t *b, size_t n,
		       int maxlag)
{
	double best = -1;
	int lag;
	for (lag = -maxlag; lag <= maxlag; lag++) {
		double sa = 0, sb = 0, sab = 0;
		size_t i, k0, k1;
		/* Overlap region for this lag. */
		k0 = lag < 0 ? (size_t)(-lag) : 0;
		k1 = lag < 0 ? n : n - (size_t)lag;
		if (k1 <= k0 + 10)
			continue;
		for (i = k0; i < k1; i++) {
			double x = a[i];
			double y = b[(int)i + lag];
			sa += x * x;
			sb += y * y;
			sab += x * y;
		}
		if (sa > 0 && sb > 0) {
			double c = sab / sqrt(sa * sb);
			if (c > best)
				best = c;
		}
	}
	return best;
}

static void tone(int16_t *x, size_t n, uint32_t sr, double f, double amp)
{
	size_t i;
	for (i = 0; i < n; i++)
		x[i] = (int16_t)(amp * sin(2.0 * M_PI * f * i / sr));
}

/* Dominant frequency via autocorrelation (lags 20..160 samples =
 * 50..400 Hz at 8 kHz, Codec2's pitch range).  Used for the Codec2
 * proof: a parametric vocoder re-synthesises phase-incoherently, so
 * waveform correlation is meaningless — pitch + energy are the test. */
static double dom_freq(const int16_t *x, size_t n)
{
	double best = -1;
	int blag = 0, lag;
	size_t i;
	for (lag = 20; lag <= 160; lag++) {
		double s = 0, e = 0;
		for (i = 0; i + (size_t)lag < n; i++) {
			s += (double)x[i] * x[i + lag];
			e += (double)x[i] * x[i];
		}
		if (e > 0 && s / e > best) {
			best = s / e;
			blag = lag;
		}
	}
	return 8000.0 / blag;
}

static double rms(const int16_t *x, size_t n)
{
	double s = 0;
	size_t i;
	for (i = 0; i < n; i++)
		s += (double)x[i] * x[i];
	return sqrt(s / n);
}

int main(void)
{
	int16_t pcm[960], dec[960];
	uint8_t enc[1024];
	double c;
	int i, n, err;

	libre_init();

	/* ---- G.711 u-law (libre) ---- */
	{
		tone(pcm, 160, 8000, 440.0, 12000.0);
		for (i = 0; i < 160; i++)
			enc[i] = g711_pcm2ulaw(pcm[i]);
		for (i = 0; i < 160; i++)
			dec[i] = g711_ulaw2pcm(enc[i]);
		c = max_corr(pcm, dec, 160, 2);
		printf("  g711: corr=%.3f\n", c);
		check("codec.g711", c > 0.95);
	}

	/* ---- G.722 (SpanDSP, 64 kbit/s, 16 kHz) ---- */
	{
		g722_encode_state_t *e;
		g722_decode_state_t *d;
		tone(pcm, 320, 16000, 440.0, 12000.0);
		e = g722_encode_init(NULL, 64000, 0);
		d = g722_decode_init(NULL, 64000, 0);
		check("codec.g722_init", e != NULL && d != NULL);
		if (e && d) {
			n = g722_encode(e, enc, pcm, 320);
			check("codec.g722_enc_bytes", n == 160);
			n = g722_decode(d, dec, enc, 160);
			check("codec.g722_dec_samples", n == 320);
			c = max_corr(pcm, dec, 320, 16);
			printf("  g722: corr=%.3f\n", c);
			check("codec.g722", c > 0.90);
		}
		g722_encode_release(e);
		g722_decode_release(d);
	}

	/* ---- AMR-NB MR122 (opencore-amr, 8 kHz), 10-frame steady state ---- */
	{
		void *e, *d;
		int16_t pcm10[1600], dec10[1600];
		uint8_t enc10[10 * 32];
		int f;
		/* One continuous tone (phase-continuous across frames). */
		tone(pcm10, 1600, 8000, 440.0, 12000.0);
		e = Encoder_Interface_init(0);
		d = Decoder_Interface_init();
		check("codec.amr_init", e != NULL && d != NULL);
		if (e && d) {
			/* MR122 = mode 7; 32 bytes per 20 ms frame. */
			for (f = 0; f < 10; f++) {
				n = Encoder_Interface_Encode(e, MR122,
				                             pcm10 + f * 160,
				                             enc10 + f * 32, 0);
				if (f == 0)
					check("codec.amr_enc_bytes", n == 32);
				Decoder_Interface_Decode(d, enc10 + f * 32,
				                         dec10 + f * 160, 0);
			}
			/* Steady state: correlate the last frame only — the
			 * first frames carry the start-up transient. */
			c = max_corr(pcm10 + 9 * 160, dec10 + 9 * 160, 160, 40);
			printf("  amr: corr=%.3f (steady-state frame 10)\n", c);
			check("codec.amr", c > 0.80);
		}
		Encoder_Interface_exit(e);
		Decoder_Interface_exit(d);
	}

	/* ---- Codec2 2400 (8 kHz): pitch + energy, NOT waveform corr ----
	 * A parametric vocoder re-synthesises phase-incoherently: the
	 * waveform correlation of a tone is ~0.17 even though the codec
	 * preserves pitch (119 Hz out for 120 Hz in) and energy.  So the
	 * proof is: a 120 Hz vowel-like harmonic stack (10 frames) must
	 * come back at ~120 Hz with comparable RMS. */
	{
		struct CODEC2 *c2;
		int16_t pcm10[1600], dec10[1600];
		uint8_t enc10[10 * 6];
		int f, h;
		size_t i;
		double pf_in, pf_out, r_in, r_out;
		/* Vowel-like: 120 Hz pitch + harmonics to 3 kHz, 1/h falloff. */
		for (i = 0; i < 1600; i++) {
			double v = 0;
			for (h = 1; h <= 25; h++)
				v += (1.0 / h) *
				     sin(2.0 * M_PI * 120.0 * h * i / 8000);
			pcm10[i] = (int16_t)(9000.0 * v / 3.5);
		}
		c2 = codec2_create(CODEC2_MODE_2400);
		check("codec.codec2_init", c2 != NULL);
		if (c2) {
			check("codec.codec2_frame",
			      codec2_samples_per_frame(c2) == 160 &&
			      codec2_bits_per_frame(c2) == 48);
			for (f = 0; f < 10; f++) {
				codec2_encode(c2, enc10 + f * 6, pcm10 + f * 160);
				codec2_decode(c2, dec10 + f * 160, enc10 + f * 6);
			}
			pf_in = dom_freq(pcm10, 1600);
			pf_out = dom_freq(dec10, 1600);
			r_in = rms(pcm10, 1600);
			r_out = rms(dec10, 1600);
			printf("  codec2: pitch in=%.0f Hz out=%.0f Hz, "
			       "rms in=%.0f out=%.0f\n",
			       pf_in, pf_out, r_in, r_out);
			check("codec.codec2_pitch",
			      fabs(pf_out - 120.0) / 120.0 < 0.15);
			check("codec.codec2_energy",
			      r_out > 0.5 * r_in && r_out < 2.0 * r_in);
			codec2_destroy(c2);
		}
	}

	/* ---- Opus 48 kHz ---- */
	{
		OpusEncoder *e;
		OpusDecoder *d;
		tone(pcm, 960, 48000, 440.0, 12000.0);
		e = opus_encoder_create(48000, 1, OPUS_APPLICATION_VOIP, &err);
		d = opus_decoder_create(48000, 1, &err);
		check("codec.opus_init", e != NULL && d != NULL);
		if (e && d) {
			opus_encoder_ctl(e, OPUS_SET_BITRATE(64000));
			n = opus_encode(e, pcm, 960, enc, sizeof(enc));
			check("codec.opus_enc_bytes", n > 0 && n < 400);
			n = opus_decode(d, enc, n, dec, 960, 0);
			check("codec.opus_dec_samples", n == 960);
			c = max_corr(pcm, dec, 960, 960);
			printf("  opus: corr=%.3f\n", c);
			check("codec.opus", c > 0.90);
		}
		if (e)
			opus_encoder_destroy(e);
		if (d)
			opus_decoder_destroy(d);
	}

	libre_close();

	printf("codec_test: %d passed, %d failed\n", passed, failed);
	return failed ? 1 : 0;
}
