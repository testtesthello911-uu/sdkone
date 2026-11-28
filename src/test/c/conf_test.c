/* conf_test.c — host proof for the SoftStudio audio conference (ss_conf.c).
 * Drives the ss_conf aufilt directly (no stack, no network): two fake
 * calls (A, B) join one conference; B's decoded RX frame is tapped into
 * the mixer, and A's TX frame must then contain B's audio on top of
 * A's own mic samples (mixminus: each member hears the OTHER members,
 * never itself).
 *   - A TX silence + no B RX tap  -> A TX stays silence.
 *   - B RX = 660 Hz tone, A TX silence -> A TX is the 660 Hz tone
 *     (corr with the tone > 0.9).
 *   - B RX = 660 Hz, A TX = 440 Hz -> A TX is the sum (both tones
 *     present: RMS clearly above either tone alone).
 *   - A RX tap does NOT mix into A's own TX (no self-echo).
 *   - Transcode: B RX at 8 kHz into A TX at 48 kHz (and the reverse)
 *     still carries the tone (corr > 0.9) via the mixer resampler;
 *     32 kHz -> 48 kHz (non-integer ratio) via the linear fallback;
 *     a stereo tap is skipped and counted as dropped.
 * Fake au pointers are registry keys only — they are never dereferenced.
 * Exit 0 = ALL PASSED.  Compile with -DSOFTSTUDIO_CONFERENCE=1.
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <math.h>

#include <re.h>
#include <rem_au.h>
#include <rem_aulevel.h>
#include <rem_auframe.h>
#include "media/ss_conf.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define SRATE 48000
#define FR20  (SRATE / 50)   /* 960 samples = 20 ms */

static const struct mdt_audio *AU_A = (const struct mdt_audio *)(uintptr_t)0x1000;
static const struct mdt_audio *AU_B = (const struct mdt_audio *)(uintptr_t)0x2000;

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

/* Normalised cross-correlation of x with a pure tone of freq f,
 * at sample rate srate. */
static double tone_corr_sr(const int16_t *x, size_t n, double f,
			   uint32_t srate)
{
	double sx = 0, st = 0, sxt = 0;
	size_t i;
	for (i = 0; i < n; i++) {
		double t = sin(2.0 * M_PI * f * i / srate);
		sx += (double)x[i] * x[i];
		st += t * t;
		sxt += (double)x[i] * t;
	}
	if (sx <= 0 || st <= 0)
		return 0;
	return sxt / sqrt(sx * st);
}

static double tone_corr(const int16_t *x, size_t n, double f)
{
	return tone_corr_sr(x, n, f, SRATE);
}

/* Lag-tolerant tone correlation (best over ±5 ms).  The resampler's
 * FIR (auresamp) has a constant group delay (~15.5 samples at 48 kHz
 * plus the zero-order-hold half-sample on upsample), so a resampled
 * tone is phase-shifted against the zero-lag reference even though
 * the waveform is intact (x6 zero-lag corr is 0.014 with rms 5089;
 * x7 is 0.228 with rms 5145 — the tone IS there).  A constant
 * sub-millisecond delay is inaudible and the E2E CLI harness is
 * lag-tolerant too (±50 ms), so the unit test must be as well.
 * The threshold stays > 0.9; only the lag search is added.
 * ON build only (used by the resample cases). */
#ifdef SOFTSTUDIO_TRANSCODE
static double tone_corr_lag(const int16_t *x, size_t n, double f,
			    uint32_t srate)
{
	int max_lag = (int)(srate * 5 / 1000);  /* ±5 ms */
	int lag;
	double best = -2.0;

	for (lag = -max_lag; lag <= max_lag; lag++) {
		double sx = 0, st = 0, sxt = 0;
		size_t lo = lag < 0 ? (size_t)(-lag) : 0;
		size_t hi = lag > 0
			? (n > (size_t)lag ? n - (size_t)lag : 0) : n;
		size_t i;

		if (hi <= lo)
			continue;
		for (i = lo; i < hi; i++) {
			double t = sin(2.0 * M_PI * f *
				       (double)((long)i + lag) / srate);
			double r = (double)x[i];
			sx += r * r;
			st += t * t;
			sxt += r * t;
		}
		if (sx > 0 && st > 0) {
			double c = sxt / sqrt(sx * st);
			if (c > best)
				best = c;
		}
	}
	return best;
}
#endif /* SOFTSTUDIO_TRANSCODE */

static void tone_sr(int16_t *x, size_t n, double f, double amp,
		    uint32_t srate)
{
	size_t i;
	for (i = 0; i < n; i++)
		x[i] = (int16_t)(amp * sin(2.0 * M_PI * f * i / srate));
}

static void tone(int16_t *x, size_t n, double f, double amp)
{
	tone_sr(x, n, f, amp, SRATE);
}

int main(void)
{
	struct medut_conf *conf = NULL;
	struct mdt_aufilt_prm prm;
	struct mdt_aufilt_enc_st *encA = NULL;
	struct mdt_aufilt_dec_st *decA = NULL, *decB = NULL;
	void *ctx = NULL;
	struct auframe af;
	int16_t tx[FR20], rx[FR20];
	int err;

	libre_init();

	prm.srate = SRATE;
	prm.ch = 1;
	prm.fmt = AUFMT_S16LE;

	check("conf.create", ss_conf_create(&conf) == 0 && conf != NULL);
	check("conf.add_A", ss_conf_add_call(conf, AU_A) == 0);
	check("conf.add_B", ss_conf_add_call(conf, AU_B) == 0);
	check("conf.count_2", ss_conf_member_count(conf) == 2);

	err = ss_conf_filter.encupdh(&encA, &ctx, &ss_conf_filter, &prm, AU_A);
	check("conf.encA", err == 0 && encA != NULL);
	err = ss_conf_filter.decupdh(&decA, &ctx, &ss_conf_filter, &prm, AU_A);
	check("conf.decA", err == 0 && decA != NULL);
	err = ss_conf_filter.decupdh(&decB, &ctx, &ss_conf_filter, &prm, AU_B);
	check("conf.decB", err == 0 && decB != NULL);

	/* 1. No RX tap yet: A's TX silence stays silence. */
	memset(tx, 0, sizeof(tx));
	auframe_init(&af, AUFMT_S16LE, tx, FR20, SRATE, 1);
	check("conf.encode_no_rx", ss_conf_filter.ench(encA, &af) == 0);
	check("conf.no_rx_silence", rms(tx, FR20) == 0);

	/* 2. B's RX = 660 Hz tone; A's TX silence -> A's TX is the tone. */
	tone(rx, FR20, 660.0, 8000.0);
	auframe_init(&af, AUFMT_S16LE, rx, FR20, SRATE, 1);
	check("conf.decode_B", ss_conf_filter.dech(decB, &af) == 0);
	memset(tx, 0, sizeof(tx));
	auframe_init(&af, AUFMT_S16LE, tx, FR20, SRATE, 1);
	check("conf.encode_A", ss_conf_filter.ench(encA, &af) == 0);
	printf("  A TX after B tap: rms=%.1f corr660=%.3f\n",
	       rms(tx, FR20), tone_corr(tx, FR20, 660.0));
	check("conf.mix_B_into_A", tone_corr(tx, FR20, 660.0) > 0.9);

	/* 3. A TX = 440 Hz + B's 660 Hz tap -> both tones present. */
	tone(tx, FR20, 440.0, 8000.0);
	auframe_init(&af, AUFMT_S16LE, tx, FR20, SRATE, 1);
	check("conf.encode_A2", ss_conf_filter.ench(encA, &af) == 0);
	printf("  A TX 440+660: rms=%.1f corr440=%.3f corr660=%.3f\n",
	       rms(tx, FR20), tone_corr(tx, FR20, 440.0),
	       tone_corr(tx, FR20, 660.0));
	check("conf.mix_sum", tone_corr(tx, FR20, 440.0) > 0.6 &&
	      tone_corr(tx, FR20, 660.0) > 0.6);

	/* 4. No self-echo: A's own RX tap must NOT mix into A's TX. */
	tone(rx, FR20, 880.0, 8000.0);
	auframe_init(&af, AUFMT_S16LE, rx, FR20, SRATE, 1);
	check("conf.decode_A", ss_conf_filter.dech(decA, &af) == 0);
	memset(tx, 0, sizeof(tx));
	auframe_init(&af, AUFMT_S16LE, tx, FR20, SRATE, 1);
	check("conf.encode_A3", ss_conf_filter.ench(encA, &af) == 0);
	printf("  A TX after A tap: rms=%.1f corr880=%.3f corr660=%.3f\n",
	       rms(tx, FR20), tone_corr(tx, FR20, 880.0),
	       tone_corr(tx, FR20, 660.0));
	check("conf.no_self_echo", tone_corr(tx, FR20, 880.0) < 0.1);

	/* 5. Remove B: one member left, nothing to mix. */
	check("conf.remove_B", ss_conf_remove_call(conf, AU_B) == 0);
	check("conf.count_1", ss_conf_member_count(conf) == 1);
	memset(tx, 0, sizeof(tx));
	auframe_init(&af, AUFMT_S16LE, tx, FR20, SRATE, 1);
	ss_conf_filter.ench(encA, &af);
	check("conf.single_silence", rms(tx, FR20) == 0);

	mem_deref(encA);
	mem_deref(decA);
	mem_deref(decB);
	ss_conf_destroy(conf);

	/* ── Transcode: cross-rate members ───────────────────────────────
	 * Each case runs in its own fresh conference (two members) so a
	 * leftover tap cannot leak into the next case.  G.711 is 8 kHz /
	 * 160 samples per 20 ms, Opus is 48 kHz / 960 — before the
	 * resampling change the mixer mixed NOTHING across those rates.
	 * The bar is the same as the same-rate case: corr > 0.9. */
	{
		struct medut_conf *c2 = NULL;
		struct mdt_aufilt_enc_st *enc = NULL;
		struct mdt_aufilt_dec_st *dec = NULL;
		int16_t tx48[960], rx8[160];
#ifdef SOFTSTUDIO_TRANSCODE
		int16_t tx8[160], rx48[960], rx32[640];
#endif
		int16_t rx48s[960 * 2];
		uint64_t drop_before;

		/* 6. 8 kHz -> 48 kHz (G.711 RX into an Opus TX).
		 * ON build only: with SOFTSTUDIO_TRANSCODE off the
		 * mixer skips cross-rate members (see the #else case
		 * below), so these cases must not run there. */
#ifdef SOFTSTUDIO_TRANSCODE
		check("conf.x6_create",
		      ss_conf_create(&c2) == 0 && c2 != NULL);
		check("conf.x6_add_A", ss_conf_add_call(c2, AU_A) == 0);
		check("conf.x6_add_B", ss_conf_add_call(c2, AU_B) == 0);
		check("conf.x6_enc",
		      ss_conf_filter.encupdh(&enc, &ctx, &ss_conf_filter,
					     &prm, AU_A) == 0 &&
		      enc != NULL);
		check("conf.x6_dec",
		      ss_conf_filter.decupdh(&dec, &ctx, &ss_conf_filter,
					     &prm, AU_B) == 0 &&
		      dec != NULL);
		tone_sr(rx8, 160, 660.0, 8000.0, 8000);
		auframe_init(&af, AUFMT_S16LE, rx8, 160, 8000, 1);
		check("conf.x6_decode_B", ss_conf_filter.dech(dec, &af) == 0);
		{
			uint64_t res_before = ss_conf_resampled_frames();
			memset(tx48, 0, sizeof(tx48));
			auframe_init(&af, AUFMT_S16LE, tx48, 960, 48000, 1);
			check("conf.x6_encode_A",
			      ss_conf_filter.ench(enc, &af) == 0);
			printf("  A TX 48k after B 8k tap: rms=%.1f "
			       "corr660=%.3f (lag-tolerant, FIR group delay) "
			       "resampled=%llu\n",
			       rms(tx48, 960),
			       tone_corr_lag(tx48, 960, 660.0, 48000),
			       (unsigned long long)
				       (ss_conf_resampled_frames() -
					res_before));
			check("conf.x6_mix_8k_into_48k",
			      tone_corr_lag(tx48, 960, 660.0, 48000) > 0.9);
			check("conf.x6_resampled_counted",
			      ss_conf_resampled_frames() > res_before);
		}
		mem_deref(enc);
		mem_deref(dec);
		ss_conf_destroy(c2);
		enc = NULL;
		dec = NULL;
		c2 = NULL;

		/* 7. 48 kHz -> 8 kHz (Opus RX into a G.711 TX). */
		check("conf.x7_create",
		      ss_conf_create(&c2) == 0 && c2 != NULL);
		check("conf.x7_add_A", ss_conf_add_call(c2, AU_A) == 0);
		check("conf.x7_add_B", ss_conf_add_call(c2, AU_B) == 0);
		check("conf.x7_enc",
		      ss_conf_filter.encupdh(&enc, &ctx, &ss_conf_filter,
					     &prm, AU_A) == 0 &&
		      enc != NULL);
		check("conf.x7_dec",
		      ss_conf_filter.decupdh(&dec, &ctx, &ss_conf_filter,
					     &prm, AU_B) == 0 &&
		      dec != NULL);
		tone_sr(rx48, 960, 660.0, 8000.0, 48000);
		auframe_init(&af, AUFMT_S16LE, rx48, 960, 48000, 1);
		check("conf.x7_decode_B", ss_conf_filter.dech(dec, &af) == 0);
		memset(tx8, 0, sizeof(tx8));
		auframe_init(&af, AUFMT_S16LE, tx8, 160, 8000, 1);
		check("conf.x7_encode_A", ss_conf_filter.ench(enc, &af) == 0);
		printf("  A TX 8k after B 48k tap: rms=%.1f corr660=%.3f "
		       "(lag-tolerant, FIR group delay)\n",
		       rms(tx8, 160),
		       tone_corr_lag(tx8, 160, 660.0, 8000));
		check("conf.x7_mix_48k_into_8k",
		      tone_corr_lag(tx8, 160, 660.0, 8000) > 0.9);
		mem_deref(enc);
		mem_deref(dec);
		ss_conf_destroy(c2);
		enc = NULL;
		dec = NULL;
		c2 = NULL;

		/* 8. 32 kHz -> 48 kHz: non-integer ratio, so libre
		 * auresamp refuses it and the linear-interpolation
		 * fallback must carry the tone. */
		check("conf.x8_create",
		      ss_conf_create(&c2) == 0 && c2 != NULL);
		check("conf.x8_add_A", ss_conf_add_call(c2, AU_A) == 0);
		check("conf.x8_add_B", ss_conf_add_call(c2, AU_B) == 0);
		check("conf.x8_enc",
		      ss_conf_filter.encupdh(&enc, &ctx, &ss_conf_filter,
					     &prm, AU_A) == 0 &&
		      enc != NULL);
		check("conf.x8_dec",
		      ss_conf_filter.decupdh(&dec, &ctx, &ss_conf_filter,
					     &prm, AU_B) == 0 &&
		      dec != NULL);
		tone_sr(rx32, 640, 660.0, 8000.0, 32000);
		auframe_init(&af, AUFMT_S16LE, rx32, 640, 32000, 1);
		check("conf.x8_decode_B", ss_conf_filter.dech(dec, &af) == 0);
		memset(tx48, 0, sizeof(tx48));
		auframe_init(&af, AUFMT_S16LE, tx48, 960, 48000, 1);
		check("conf.x8_encode_A", ss_conf_filter.ench(enc, &af) == 0);
		printf("  A TX 48k after B 32k tap: rms=%.1f corr660=%.3f\n",
		       rms(tx48, 960),
		       tone_corr_sr(tx48, 960, 660.0, 48000));
		check("conf.x8_mix_32k_into_48k",
		      tone_corr_sr(tx48, 960, 660.0, 48000) > 0.9);
		mem_deref(enc);
		mem_deref(dec);
		ss_conf_destroy(c2);
		enc = NULL;
		dec = NULL;
		c2 = NULL;
#else
		/* 6-off. Transcode OFF: a cross-rate member is SKIPPED
		 * (the gate) — the TX stays silence and the skip is
		 * COUNTED instead of silent. */
		check("conf.x6off_create",
		      ss_conf_create(&c2) == 0 && c2 != NULL);
		check("conf.x6off_add_A", ss_conf_add_call(c2, AU_A) == 0);
		check("conf.x6off_add_B", ss_conf_add_call(c2, AU_B) == 0);
		check("conf.x6off_enc",
		      ss_conf_filter.encupdh(&enc, &ctx, &ss_conf_filter,
					     &prm, AU_A) == 0 &&
		      enc != NULL);
		check("conf.x6off_dec",
		      ss_conf_filter.decupdh(&dec, &ctx, &ss_conf_filter,
					     &prm, AU_B) == 0 &&
		      dec != NULL);
		tone_sr(rx8, 160, 660.0, 8000.0, 8000);
		auframe_init(&af, AUFMT_S16LE, rx8, 160, 8000, 1);
		check("conf.x6off_decode_B",
		      ss_conf_filter.dech(dec, &af) == 0);
		drop_before = ss_conf_dropped_frames();
		memset(tx48, 0, sizeof(tx48));
		auframe_init(&af, AUFMT_S16LE, tx48, 960, 48000, 1);
		check("conf.x6off_encode_A",
		      ss_conf_filter.ench(enc, &af) == 0);
		check("conf.x6off_cross_rate_silence",
		      rms(tx48, 960) == 0);
		check("conf.x6off_drop_counted",
		      ss_conf_dropped_frames() > drop_before);
		mem_deref(enc);
		mem_deref(dec);
		ss_conf_destroy(c2);
		enc = NULL;
		dec = NULL;
		c2 = NULL;
#endif /* SOFTSTUDIO_TRANSCODE */

		/* 9. Stereo is skipped (mono-only v1) and COUNTED: the
		 * TX stays silence and the dropped counter moves. */
		check("conf.x9_create",
		      ss_conf_create(&c2) == 0 && c2 != NULL);
		check("conf.x9_add_A", ss_conf_add_call(c2, AU_A) == 0);
		check("conf.x9_add_B", ss_conf_add_call(c2, AU_B) == 0);
		check("conf.x9_enc",
		      ss_conf_filter.encupdh(&enc, &ctx, &ss_conf_filter,
					     &prm, AU_A) == 0 &&
		      enc != NULL);
		check("conf.x9_dec",
		      ss_conf_filter.decupdh(&dec, &ctx, &ss_conf_filter,
					     &prm, AU_B) == 0 &&
		      dec != NULL);
		{
			size_t i;
			for (i = 0; i < 960; i++) {
				int16_t s = (int16_t)(8000.0 *
					sin(2.0 * M_PI * 660.0 * i /
					    48000));
				rx48s[2 * i] = s;
				rx48s[2 * i + 1] = s;
			}
		}
		auframe_init(&af, AUFMT_S16LE, rx48s, 960 * 2, 48000, 2);
		check("conf.x9_decode_B", ss_conf_filter.dech(dec, &af) == 0);
		drop_before = ss_conf_dropped_frames();
		memset(tx48, 0, sizeof(tx48));
		auframe_init(&af, AUFMT_S16LE, tx48, 960, 48000, 1);
		check("conf.x9_encode_A", ss_conf_filter.ench(enc, &af) == 0);
		check("conf.x9_stereo_silence", rms(tx48, 960) == 0);
		check("conf.x9_drop_counted",
		      ss_conf_dropped_frames() > drop_before);
		mem_deref(enc);
		mem_deref(dec);
		ss_conf_destroy(c2);
	}

	libre_close();

	printf("conf_test: %d passed, %d failed\n", passed, failed);
	return failed ? 1 : 0;
}
