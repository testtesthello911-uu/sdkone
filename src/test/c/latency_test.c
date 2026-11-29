/* latency_test.c — host proof for the v14 G5 audio-latency API
 * (medut_set/get_audio_latency_ms, mdt_audio_latency_frames/buffers).
 *
 * Defaults are the refzip Pz3k sndPlayLatency 160 / sndRecLatency
 * 100 ms.  The setter clamps to 20..500 ms, 0 restores the default.
 * The frame/buffer helpers are the exact math the AAudio and OpenSL
 * drivers use at stream open (burst-rounded frames, floor two
 * bursts; ceil PTIME slices, floor 2, cap 30).  No network, no
 * Android.  Exit 0 = ALL PASSED. */
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>

#include <medut.h>
#include "core/mdt.h"

static int fails = 0;

#define CHECK(cond, ...) do { \
	if (!(cond)) { \
		printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); \
		fails++; \
	} \
} while (0)

int main(void)
{
	medut_config_t cfg;
	uint32_t play_ms = 0, rec_ms = 0;

	/* Defaults from medut_config_init. */
	medut_config_init(&cfg);
	CHECK(cfg.audio_play_latency_ms == 160,
	      "config default play latency %u, want 160",
	      cfg.audio_play_latency_ms);
	CHECK(cfg.audio_rec_latency_ms == 100,
	      "config default rec latency %u, want 100",
	      cfg.audio_rec_latency_ms);

	/* 0 restores the defaults. */
	medut_set_audio_latency_ms(0, 0);
	medut_get_audio_latency_ms(&play_ms, &rec_ms);
	CHECK(play_ms == 160 && rec_ms == 100,
	      "set(0,0) -> (%u,%u), want (160,100)", play_ms, rec_ms);

	/* Round-trip. */
	medut_set_audio_latency_ms(40, 30);
	medut_get_audio_latency_ms(&play_ms, &rec_ms);
	CHECK(play_ms == 40 && rec_ms == 30,
	      "set(40,30) -> (%u,%u), want (40,30)", play_ms, rec_ms);

	/* Clamps: below 20 -> 20, above 500 -> 500. */
	medut_set_audio_latency_ms(10, 9999);
	medut_get_audio_latency_ms(&play_ms, &rec_ms);
	CHECK(play_ms == 20 && rec_ms == 500,
	      "set(10,9999) -> (%u,%u), want (20,500)", play_ms, rec_ms);

	/* NULL halves are ignored. */
	medut_set_audio_latency_ms(160, 100);
	medut_get_audio_latency_ms(&play_ms, NULL);
	CHECK(play_ms == 160, "get(play,NULL) -> %u, want 160", play_ms);
	medut_get_audio_latency_ms(NULL, &rec_ms);
	CHECK(rec_ms == 100, "get(NULL,rec) -> %u, want 100", rec_ms);

	/* AAudio frames: 160 ms at 48 kHz, burst 96 -> 7680 exact. */
	CHECK(mdt_audio_latency_frames(96, 48000, 160) == 7680,
	      "frames(96,48000,160) = %d, want 7680",
	      (int)mdt_audio_latency_frames(96, 48000, 160));
	/* 100 ms at 48 kHz, burst 192 -> 4800 exact. */
	CHECK(mdt_audio_latency_frames(192, 48000, 100) == 4800,
	      "frames(192,48000,100) = %d, want 4800",
	      (int)mdt_audio_latency_frames(192, 48000, 100));
	/* 160 ms at 48 kHz, burst 128 -> 7680 exact. */
	CHECK(mdt_audio_latency_frames(128, 48000, 160) == 7680,
	      "frames(128,48000,160) = %d, want 7680",
	      (int)mdt_audio_latency_frames(128, 48000, 160));
	/* 20 ms at 8 kHz wants 160 frames, burst 96 rounds up to 192 —
	 * the two-burst floor. */
	CHECK(mdt_audio_latency_frames(96, 8000, 20) == 192,
	      "frames(96,8000,20) = %d, want 192",
	      (int)mdt_audio_latency_frames(96, 8000, 20));
	/* Unknown burst: unrounded frame count. */
	CHECK(mdt_audio_latency_frames(0, 48000, 100) == 4800,
	      "frames(0,48000,100) = %d, want 4800",
	      (int)mdt_audio_latency_frames(0, 48000, 100));

	/* OpenSL buffers: 100 ms / 10 ms -> 10; 160 ms -> 16. */
	CHECK(mdt_audio_latency_buffers(100, 10) == 10,
	      "buffers(100,10) = %u, want 10",
	      mdt_audio_latency_buffers(100, 10));
	CHECK(mdt_audio_latency_buffers(160, 10) == 16,
	      "buffers(160,10) = %u, want 16",
	      mdt_audio_latency_buffers(160, 10));
	/* Floor 2, cap 30. */
	CHECK(mdt_audio_latency_buffers(10, 10) == 2,
	      "buffers(10,10) = %u, want 2",
	      mdt_audio_latency_buffers(10, 10));
	CHECK(mdt_audio_latency_buffers(9999, 10) == 30,
	      "buffers(9999,10) = %u, want 30",
	      mdt_audio_latency_buffers(9999, 10));
	CHECK(mdt_audio_latency_buffers(0, 10) == 2,
	      "buffers(0,10) = %u, want 2",
	      mdt_audio_latency_buffers(0, 10));

	if (fails == 0)
		printf("ALL PASSED (latency_test)\n");
	return fails ? 1 : 0;
}
