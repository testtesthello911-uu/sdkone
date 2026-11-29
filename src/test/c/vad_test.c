/* vad_test.c — host proof for the SoftStudio VAD (ss_vad.c).
 * Drives the ss_vad aufilt directly (no stack, no network): creates the
 * encoder state via ss_vad_filter.encupdh, feeds 10 ms frames at 48 kHz
 * mono S16, and checks ss_vad_is_voiced() / ss_vad_stats_get().
 *   - 50 silence frames  -> 0 voiced frames, is_voiced() == 0.
 *   - 50 tone frames (440 Hz sine) -> most frames voiced, is_voiced() == 1.
 * The VAD never modifies the audio: the tone frame must come out
 * bit-identical (pass-through check).
 * Exit 0 = ALL PASSED.  Compile with -DSOFTSTUDIO_VAD=1.
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <math.h>

#include <re.h>
#include <rem_au.h>
#include <rem_aulevel.h>
#include <rem_auframe.h>
#include "audio/ss_vad.h"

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

int main(void)
{
	struct mdt_aufilt_prm prm;
	struct mdt_aufilt_enc_st *st = NULL;
	void *ctx = NULL;
	struct auframe af;
	int16_t sampv[FR10];
	int16_t keep[FR10];
	uint32_t voiced, total;
	int i, err;

	libre_init();

	prm.srate = SRATE;
	prm.ch = 1;
	prm.fmt = AUFMT_S16LE;

	/* Fake au pointer: the VAD never dereferences it (it is only a
	 * registry key for filters that need one). */
	err = ss_vad_filter.encupdh(&st, &ctx, &ss_vad_filter, &prm,
				     (const struct mdt_audio *)(uintptr_t)0x1000);
	check("vad.create", err == 0 && st != NULL);
	if (!st)
		return 1;

	/* 1. silence -> unvoiced */
	memset(sampv, 0, sizeof(sampv));
	for (i = 0; i < 50; i++) {
		auframe_init(&af, AUFMT_S16LE, sampv, FR10, SRATE, 1);
		err = ss_vad_filter.ench(st, &af);
		if (err)
			break;
	}
	check("vad.silence_ench_ok", err == 0);
	ss_vad_stats_get(&voiced, &total);
	printf("  silence: voiced=%u total=%u is_voiced=%d\n",
	       voiced, total, ss_vad_is_voiced());
	check("vad.silence_unvoiced", voiced == 0 && ss_vad_is_voiced() == 0);

	/* 2. tone -> voiced (and the audio passes through untouched) */
	for (i = 0; i < FR10; i++)
		sampv[i] = (int16_t)(12000.0 * sin(2.0 * M_PI * 440.0 * i / SRATE));
	memcpy(keep, sampv, sizeof(sampv));
	for (i = 0; i < 50; i++) {
		/* Vary the phase so the VAD sees a continuous tone. */
		int j;
		for (j = 0; j < FR10; j++)
			sampv[j] = (int16_t)(12000.0 * sin(2.0 * M_PI * 440.0 *
				(i * FR10 + j) / SRATE));
		auframe_init(&af, AUFMT_S16LE, sampv, FR10, SRATE, 1);
		err = ss_vad_filter.ench(st, &af);
		if (err)
			break;
	}
	check("vad.tone_ench_ok", err == 0);
	ss_vad_stats_get(&voiced, &total);
	printf("  tone: voiced=%u total=%u is_voiced=%d\n",
	       voiced, total, ss_vad_is_voiced());
	/* 50 silence + 50 tone frames = 100 total; the tone must be
	 * voiced in at least 40 of its 50 frames. */
	check("vad.tone_voiced", voiced >= 40 && ss_vad_is_voiced() == 1);

	/* 3. pass-through: the tone frame must come out bit-identical
	 * (the VAD is a meter only — it never modifies the audio). */
	for (i = 0; i < FR10; i++)
		sampv[i] = (int16_t)(12000.0 * sin(2.0 * M_PI * 440.0 * i / SRATE));
	memcpy(keep, sampv, sizeof(sampv));
	auframe_init(&af, AUFMT_S16LE, sampv, FR10, SRATE, 1);
	ss_vad_filter.ench(st, &af);
	check("vad.passthrough_exact", memcmp(sampv, keep, sizeof(sampv)) == 0);

	/* 4. runtime off/on (v14, S1-1): off is a pass-through — the
	 * tone is unmeasured (is_voiced 0, counters frozen); back on,
	 * the tone is voiced again. */
	ss_vad_stats_get(&voiced, &total);
	{
		uint32_t voiced_off = voiced, total_off = total;
		ss_vad_set_enabled(false);
		for (i = 0; i < 20; i++) {
			auframe_init(&af, AUFMT_S16LE, sampv, FR10, SRATE, 1);
			err = ss_vad_filter.ench(st, &af);
			if (err)
				break;
		}
		check("vad.off_ench_ok", err == 0);
		ss_vad_stats_get(&voiced, &total);
		printf("  off: voiced=%u total=%u is_voiced=%d\n",
		       voiced, total, ss_vad_is_voiced());
		check("vad.off_unmeasured",
		      voiced == voiced_off && total == total_off &&
		      ss_vad_is_voiced() == 0);
		check("vad.off_passthrough",
		      memcmp(sampv, keep, sizeof(sampv)) == 0);
		ss_vad_set_enabled(true);
		for (i = 0; i < 50; i++) {
			int j;
			for (j = 0; j < FR10; j++)
				sampv[j] = (int16_t)(12000.0 * sin(2.0 * M_PI * 440.0 *
					(i * FR10 + j) / SRATE));
			auframe_init(&af, AUFMT_S16LE, sampv, FR10, SRATE, 1);
			err = ss_vad_filter.ench(st, &af);
			if (err)
				break;
		}
		ss_vad_stats_get(&voiced, &total);
		printf("  back on: voiced=%u total=%u is_voiced=%d\n",
		       voiced, total, ss_vad_is_voiced());
		check("vad.back_on_voiced",
		      voiced >= voiced_off + 40 && ss_vad_is_voiced() == 1);
	}

	mem_deref(st);
	libre_close();

	printf("vad_test: %d passed, %d failed\n", passed, failed);
	return failed ? 1 : 0;
}
