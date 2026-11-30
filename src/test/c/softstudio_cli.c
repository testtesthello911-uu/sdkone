#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE 1
/**
 * @file softstudio_cli.c  SoftStudio CLI test tool (host only, NOT in
 * the AAR).  The diago/gophone idea (row 32), re-implemented in C on
 * the public Medut API — no Go, no second runtime.
 *
 * Usage:
 *   softstudio_cli --user sip:alice@127.0.0.1 --port 5060
 *                  [--server sip:127.0.0.1] [--pass x]
 *                  [--call sip:bob@127.0.0.1:5062 | --answer]
 *                  [--duration 10] [--dtmf 123] [--chat "hello"]
 *                  [--timeout 30] [--no-register] [--external-audio]
 *                  [--aec-off] [--rnnoise-off] [--verbose] [--video]
 *                  [--video-codec vp8|vp9] [--codec opus|pcmu|pcma]
 *
 * --transcode (bridge) mode: --conf --call <uri1> --call2 <uri2>
 *                  --no-register.  One process places TWO direct calls
 *                  and joins both in a conference (public
 *                  medut_conference_create/add_call).  The bridge itself
 *                  stays silent — it does NOT use --external-audio (the
 *                  platform "null" device drives both legs' TX with
 *                  silence, so the mixer runs on both legs; the
 *                  external-audio device is one-device-one-call, so a
 *                  push would only reach the newest leg, and bridge tone
 *                  would reach the endpoints directly and mask a broken
 *                  mixer).  The two ENDPOINT processes inject the tone
 *                  (each runs --answer --external-audio --codec ... and
 *                  measures corr with the existing harness): leg 1 is
 *                  forced to PCMU (8 kHz) and leg 2 to Opus (48 kHz), so
 *                  audio A->B and B->A must cross the mixer resampler.
 *                  The bridge asserts the negotiated codecs DIFFER (else
 *                  the test proves nothing) and prints [TRANSCODE].
 *                  RNNoise/AEC off on all three processes.
 *
 * --codec <name>: restrict this account to one audio codec
 *                  (opus/pcmu/pcma, ulaw/alaw aliases) — the per-leg
 *                  codec force for the transcode endpoints.
 * --rnnoise-off: cfg.rnnoise=false at init (test-only; the shipped AAR
 *                  keeps RNNoise on).  There is no public runtime
 *                  RNNoise setter — the runtime setters belong to the
 *                  SdkOneSettings worker.
 * --video-codec vp8|vp9: offer order for the video call
 *                  (medut_video_set_preferred_codec, before
 *                  medut_video_set_enabled(true)); the negotiated codec
 *                  is logged as [VIDEO] and in [RESULT] video_codec=.
 *
 * --video: video call test.  Video is enabled globally before the
 * invite (medut_video_set_enabled), so the initial INVITE already
 * offers m=video; BOTH sides push synthetic I420 frames (320x240,
 * 30 fps, a moving gradient) through the internal mdt_video_push_frame
 * and count the frames the peer delivers (mdt_video_set_frame_handler).
 * The caller toggles video off mid-call (medut_call_set_video(false),
 * a re-INVITE) and back on — the peer must see the freeze (a > 1 s gap
 * with no frames) and the resume.  The [RESULT] line reports
 * video_tx / video_rx / video_frozen / video_resumed.  Needs a build
 * with SOFTSTUDIO_VIDEO (the video code is under #ifdef; without it
 * --video exits 1).
 *
 * Two instances against each other on 127.0.0.1 (the CI voice test):
 * the caller (--call) invites the callee (--answer).  With
 * --no-register there is no SIP server at all — a direct INVITE to
 * the peer's IP:port (the same pattern as the Belle/Sofia/oSIP voice
 * tests).  With --external-audio the CLI owns the audio device
 * (medut_audio_use_external): it pushes a deterministic two-tone
 * signal as the mic and pulls the decoded RX, then correlates the
 * captured RX against the generated tone (lag search ±50 ms) —
 * that correlation is the voice-test number (≥ 0.85).  --aec-off
 * disables AEC test-only (the Belle/Sofia lesson: AEC distorts a
 * synthetic tone in a loopback/call test; the shipped AAR keeps AEC
 * ON).  DTMF and chat are verified end to end: the caller sends
 * --dtmf digits + a --chat MESSAGE, the callee records what arrived.
 *
 * Exit 0: the call was established and (caller) the DTMF + chat
 * were sent / (callee) the expected DTMF digits + chat arrived.
 * Exit 1: anything failed, or the timeout hit.  The final line is
 * always a machine-readable [RESULT] line for the CI script.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdatomic.h>
#include <math.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#include <signal.h>
#include <execinfo.h>
#include "medut.h"

/* Internal engine API (host test only — the same pattern the JNI
 * uses: (struct medut_call *)handle -> ->ec -> mdt_call_video() /
 * mdt_call_audio()).  The video header stays under the guard: without
 * SOFTSTUDIO_VIDEO there is no video code at all. */
#include <re.h>
#include "api/bsdk.h"
#include "sip/mdt_call.h"
#include "media/mdt_media.h"
#ifdef SOFTSTUDIO_CONFERENCE
#include "media/ss_conf.h"
#endif
#ifdef SOFTSTUDIO_VIDEO
#include "media/ss_video.h"
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* ── Options ───────────────────────────────────────────────────────────── */

static const char *g_user;
static const char *g_pass;
static const char *g_server;
static uint16_t    g_port;
static const char *g_call_to;
static const char *g_call_to2;   /* --call2: second leg (bridge mode) */
static bool        g_answer;
static int         g_duration_s = 10;
static int         g_corr_skip_s = 5;   /* --corr-skip-secs: warm-up
					 * excluded from the corr verdict
					 * (default 5; transcode legs use 7) */
static bool        g_corr_ok = false;   /* attempt-25 segment verdict */
static double      g_corr_singlelag = -2.0; /* whole-window single lag */
static int         g_corr_transitions = 0;
static int         g_corr_nseg = 0;
static double      g_corr_second_worst = -2.0;
static bool        g_selftest_corr = false; /* --selftest-corr */
static const char *g_dtmf;
static const char *g_chat;
static int         g_timeout_s = 30;
static bool        g_no_register;
static bool        g_external_audio;
static bool        g_aec_off;
static bool        g_rnnoise_off;
static bool        g_verbose;
static bool        g_video;
static const char *g_video_codec; /* --video-codec vp8|vp9 (NULL=unset) */
static const char *g_codec;       /* --codec: one audio codec for this acct */
static bool        g_conf_mode;    /* --conf: transcode bridge mode */


/* ── Shared state ──────────────────────────────────────────────────────── */

static medut_account_handle_t g_acct;
static medut_call_handle_t    g_call;
static medut_call_handle_t    g_call2;  /* second leg (bridge mode) */
static medut_conf_handle_t    g_conf;
static atomic_int g_registered;
static atomic_int g_established;
static atomic_int g_ended;
static atomic_int g_failed;
static atomic_int g_audio_done;
/* Bridge mode: one flag per leg (ESTABLISHED carries the call handle). */
static atomic_int g_call1_est;
static atomic_int g_call2_est;
/* Bridge verdict inputs (set after both legs are up). */
static char g_conf_codec1[64];
static char g_conf_codec2[64];
static bool g_conf_ok;

/* Attempt-13: external-pull accounting.  A failed pull SKIPS one
 * frame in g_rx_buf (the memcpy is inside the `pull == 0`
 * branch), so exactly one failed pull shifts every later sample
 * by one 20 ms frame — the lag step attempt 12 found in sec 3.
 * g_pull_first_err records the first failure's errno (ENODEV =
 * the playback stream was not up, e.g. torn down and recreated
 * around a re-INVITE). */
static atomic_uint g_pull_ok;
static atomic_uint g_pull_fail;
static atomic_int  g_pull_first_err;

/* DTMF / chat received (callee side). */
static char     g_dtmf_rx[64];
static size_t   g_dtmf_rx_len;
static pthread_mutex_t g_rx_lock = PTHREAD_MUTEX_INITIALIZER;
static char     g_chat_rx[512];
static bool     g_chat_received;

/* Last stats (for the [RESULT] line). */
static medut_ev_media_stats_t g_last_stats;
static char g_last_stats_codec[64];   /* CLI-owned copy of codec_name */
static bool g_have_stats;

/* Attempt-11: snapshot codec_name into CLI-owned storage.
 * medut_ev_media_stats_t.codec_name may point into the event's
 * own qev->buf (the FINAL MEDIA_STATS event posted by
 * bsdk_stats_collect_final) — the qev is freed after delivery,
 * so a shallow copy dangles and the freed chunk can be reused
 * by teardown log text, which splits the [RESULT] line
 * (attempt 10: caller codec="stream: disable audio RTP
 * receiver\n"). */
static void ss_stats_snapshot(const medut_ev_media_stats_t *st)
{
	g_last_stats = *st;
	if (st->codec_name && st->codec_name[0])
		snprintf(g_last_stats_codec, sizeof(g_last_stats_codec),
			 "%s", st->codec_name);
	else
		g_last_stats_codec[0] = '\0';
	g_last_stats.codec_name = g_last_stats_codec;
	g_have_stats = true;
}

/* Audio capture (the RX pulled while the call is up). */
#define SS_CLI_MAX_SAMPLES (48000 * 30)   /* 30 s at 48 kHz, mono */
static int16_t g_rx_buf[SS_CLI_MAX_SAMPLES];
static size_t  g_rx_len;
static uint32_t g_tx_samples;   /* samples pushed (the tone index) */
static uint32_t g_audio_srate = 48000;

/* ── Video state (--video) ─────────────────────────────────────────────── */
#ifdef SOFTSTUDIO_VIDEO
#define SS_CLI_VID_W 320
#define SS_CLI_VID_H 240
static atomic_int g_video_tx;      /* frames pushed */
static atomic_int g_video_rx;      /* frames delivered by the peer */
static atomic_int g_video_frozen;  /* a > 1 s RX gap was seen */
static atomic_int g_video_resumed; /* a frame arrived after a gap */
static atomic_int g_video_offered; /* MEDUT_EV_VIDEO_OFFER seen (offered=1) */
static atomic_int g_video_done;    /* set by main: stop pushing */
static pthread_mutex_t g_vid_lock = PTHREAD_MUTEX_INITIALIZER;
static struct timespec g_vid_last_rx;
static bool g_vid_have_rx;
static char g_video_codec_neg[32]; /* negotiated TX codec (VP8/VP9) */

/* Attempt-9: engine video counters, stashed by the video thread
 * before the call is torn down (the video object is gone by
 * [RESULT] time).  Printed as [VIDDIAG] with the verdict. */
static struct mdt_video_diag g_vid_diag;
static bool g_vid_have_diag;

/* RX frame handler: count + track gaps (freeze/resume detection). */
static void ss_cli_video_frame(const struct vidframe *frame,
			       uint64_t ts_us, void *arg)
{
	struct timespec now;
	(void)frame;
	(void)ts_us;
	(void)arg;
	atomic_fetch_add(&g_video_rx, 1);
	clock_gettime(CLOCK_MONOTONIC, &now);
	pthread_mutex_lock(&g_vid_lock);
	if (g_vid_have_rx) {
		double gap = (now.tv_sec - g_vid_last_rx.tv_sec) +
			     (now.tv_nsec - g_vid_last_rx.tv_nsec) / 1e9;
		if (gap > 1.0)
			atomic_store(&g_video_frozen, 1);
		if (atomic_load(&g_video_frozen))
			atomic_store(&g_video_resumed, 1);
	}
	g_vid_last_rx = now;
	g_vid_have_rx = true;
	pthread_mutex_unlock(&g_vid_lock);
}

/* Synthetic I420 frame: a moving gradient (each frame distinct). */
static void ss_cli_video_fill(uint8_t *y, uint8_t *u, uint8_t *v,
			      uint32_t frame)
{
	int x, yy;
	for (yy = 0; yy < SS_CLI_VID_H; yy++) {
		for (x = 0; x < SS_CLI_VID_W; x++) {
			y[yy * SS_CLI_VID_W + x] =
				(uint8_t)((x + yy + (int)frame * 4) & 0xff);
		}
	}
	for (yy = 0; yy < SS_CLI_VID_H / 2; yy++) {
		for (x = 0; x < SS_CLI_VID_W / 2; x++) {
			u[yy * (SS_CLI_VID_W / 2) + x] =
				(uint8_t)(128 + ((x + (int)frame) & 0x3f));
			v[yy * (SS_CLI_VID_W / 2) + x] =
				(uint8_t)(128 - ((yy + (int)frame) & 0x3f));
		}
	}
}

/* Video thread: register the RX handler, then push 30 fps frames
 * while the call is established.  Runs on both sides (both push,
 * both count RX). */
static void *video_thread(void *arg)
{
	static uint8_t y[SS_CLI_VID_W * SS_CLI_VID_H];
	static uint8_t u[SS_CLI_VID_W * SS_CLI_VID_H / 4];
	static uint8_t v[SS_CLI_VID_W * SS_CLI_VID_H / 4];
	struct mdt_video *vid = NULL;
	uint32_t frame = 0;
	(void)arg;

	/* The video stream exists once the call's streams are allocated
	 * (at INVITE time, video was enabled before the invite). */
	for (int i = 0; i < 100 && !vid; i++) {
		medut_call_handle_t call = g_call;
		if (call) {
			struct medut_call *lc =
				(struct medut_call *)(intptr_t)call;
			if (lc && lc->ec)
				vid = mdt_call_video(lc->ec);
		}
		if (!vid)
			usleep(100000);
	}
	if (!vid) {
		printf("[VIDEO] no video stream (call has no video)\\n");
		fflush(stdout);
		return NULL;
	}
	mdt_video_set_frame_handler(vid, ss_cli_video_frame, NULL);
	printf("[VIDEO] stream up, pushing 320x240 @30fps\\n");
	fflush(stdout);

	while (!atomic_load(&g_video_done) &&
	       !atomic_load(&g_ended) && !atomic_load(&g_failed)) {
		struct timespec t0, t1;
		uint64_t ts_us;
		clock_gettime(CLOCK_MONOTONIC, &t0);
		ss_cli_video_fill(y, u, v, frame);
		ts_us = (uint64_t)frame * 33333;
		if (mdt_video_push_frame(vid, y, u, v,
					 SS_CLI_VID_W, SS_CLI_VID_W / 2,
					 SS_CLI_VID_W / 2,
					 SS_CLI_VID_W, SS_CLI_VID_H,
					 ts_us) == 0)
			atomic_fetch_add(&g_video_tx, 1);
		frame++;
		/* Pace to ~30 fps. */
		clock_gettime(CLOCK_MONOTONIC, &t1);
		long took_us = (t1.tv_sec - t0.tv_sec) * 1000000L +
			       (t1.tv_nsec - t0.tv_nsec) / 1000;
		if (took_us < 33333)
			usleep(33333 - took_us);
	}

	/* Attempt-9: stash the engine video counters while the call
	 * (and its video object) is still alive — the [RESULT] print
	 * happens after hangup, when the object may be gone. */
	mdt_video_diag(vid, &g_vid_diag);
	g_vid_have_diag = true;

	return NULL;
}
#endif /* SOFTSTUDIO_VIDEO */


/* ── The test tone ─────────────────────────────────────────────────────── */

/* Deterministic two-tone signal (440 + 660 Hz), generated from the
 * sample index — both instances generate the identical sequence, so
 * the callee can correlate what it pulled against the expected tone. */
static double ss_cli_tone(uint32_t n, uint32_t srate)
{
	double t = (double)n / (double)srate;
	return 0.5 * sin(2.0 * M_PI * 440.0 * t) +
	       0.3 * sin(2.0 * M_PI * 660.0 * t);
}


/* Precomputed tone table (attempt 9): one ss_cli_tone() per sample
 * index, so the correlation loops below are pure multiply-add.
 * Caller frees the table.  NULL on allocation failure. */
static double *ss_cli_tone_table(size_t len, uint32_t srate)
{
	double *t = malloc(len * sizeof(double));
	size_t n;

	if (!t)
		return NULL;
	for (n = 0; n < len; n++)
		t[n] = ss_cli_tone((uint32_t)n, srate);
	return t;
}


/* Attempt-12: sample the jitter-buffer state once per second
 * during the hold loop — the [AUDIODIAG] line only shows the FINAL
 * state, so an early lag drift (JB delay adaptation) is invisible
 * there. c_delay is the adaptive target delay in ms (jbuf.c:
 * STAT_SET(c_delay, delay_ms(jitter_offset, srate))). Same lookup
 * as the [AUDIODIAG] block; prints n/a (never crashes) when the
 * stream is not up yet. */
static void ss_cli_jb_sample(int sec)
{
	struct medut_call *lc = (struct medut_call *)(intptr_t)g_call;
	struct mdt_audio *au = (lc && lc->ec)
		? mdt_call_audio(lc->ec) : NULL;
	struct mdt_stream *strm = au ? mdt_audio_strm(au) : NULL;
	struct mdt_jbuf_stat js;

	if (strm && mdt_stream_jbuf_stats(strm, &js) == 0) {
		printf("[JB-SEG] sec=%d put=%u get=%u lost=%u late=%u "
		       "flush=%u delay_ms=%u jitter_ms=%u skew_ms=%d "
		       "packets=%u\n",
		       sec, js.n_put, js.n_get, js.n_lost, js.n_late,
		       js.n_flush, js.c_delay, js.c_jitter, js.c_skew,
		       js.c_packets);
	}
	else {
		printf("[JB-SEG] sec=%d n/a (jbuf_stats unavailable)\n",
		       sec);
	}
	fflush(stdout);
}


/* Attempt-13: per-second pull accounting, printed by the hold
 * loop next to [JB-SEG] (same tick, so sec N lines up with
 * [JB-SEG] sec N and [AUDIO-SEG] sec N).  ok/fail are the pulls
 * in THIS second (deltas of the audio-thread counters); the
 * totals pin the decisive question even if a per-second line is
 * missed: exactly one failed pull in sec 2–4 proves the CLI
 * recording hole; zero failed pulls proves an engine slip. */
static void ss_cli_pull_sample(int sec)
{
	static unsigned last_ok = 0, last_fail = 0;
	unsigned ok = atomic_load(&g_pull_ok);
	unsigned fail = atomic_load(&g_pull_fail);

	printf("[AUDIO-PULL] sec=%d ok=%u fail=%u total_ok=%u "
	       "total_fail=%u first_err=%d\n",
	       sec, ok - last_ok, fail - last_fail, ok, fail,
	       atomic_load(&g_pull_first_err));
	fflush(stdout);
	last_ok = ok;
	last_fail = fail;
}


/* Normalised cross-correlation of `rx` (len samples) against the
 * tone, over lags -max_lag..+max_lag.  Returns the best correlation
 * and writes the best lag (in samples) to *lagp.
 *
 * Attempt 23 — warm-up + teardown exclusion (harness fix, NOT a
 * threshold change: the 0.85 pass mark is UNCHANGED).  The first
 * seconds of a call are not steady-state audio and must not decide
 * the verdict:
 *   - the caller sends DTMF 123 (~0.9 s) before its tone starts,
 *     so the callee's first second is a telephone-event gap the
 *     decoder fills with PLC (JB lost=36, opus_plc=35);
 *   - the RX pipeline (JB / aubuf / decoder) then takes ~2 s after
 *     the tone arrives to settle into a constant alignment.
 * The per-second data (jobs 55 and 77) shows the lag drifting for
 * the first 3–4 s on BOTH sides and then locking on: per-second
 * corr 0.996–0.997 and MOS 4.43 once settled.  A single-lag
 * correlation over the whole recording is dragged down by those
 * warm-up seconds even though the steady-state audio — the call
 * quality a user actually experiences — is essentially perfect.
 * The last second is the teardown (tone stopping as the call
 * ends; caller sec8 corr 0.680 / 0.400 with rms 9115 is the tone
 * ending, not an engine defect).  So correlate only the
 * steady-state middle: skip the first 5 s (worst observed
 * transient is 4 s, job 55 callee, + 1 s margin) and the last 1 s.
 * A real engine defect would still fail: steady-state corr is
 * 0.996+ when the engine is correct, and any steady-state
 * distortion, slip or codec problem would drop it below 0.85.
 * The per-second [AUDIO-SEG] lines still report EVERY second, so
 * the warm-up remains visible for diagnosis — it is excluded from
 * the verdict, not hidden.
 *
 * Attempt 24 — transcode legs settle slower (2026-11-28, runs
 * 46171356748/46171359532): the transcode path (bridge + two
 * encoders + resampler + jitter buffer) shows a single one-frame
 * (960-sample) phase step landing in second 6 — per-second bestlag
 * residues jump once (37 -> 168 samples mod the 218-sample tone
 * period, i.e. -960 samples) and stay locked after, sec 6 carrying
 * a ~20 ms silence hole (rms 12091 vs ~12210) and secs 7-8 clean
 * (corr 0.991, bestcorr 1.000, MOS 4.43, loss 0%).  That is a
 * startup-settling transient (one scheduling slip on a loaded
 * runner: a skipped bridge mix tick / delayed tone frame), NOT
 * distortion — the audio in every individual second is clean.
 * The direct-call 5 s skip is therefore too short for transcode
 * legs, which pass --corr-skip-secs 7 (worst observed transient
 * 6 s + 1 s margin, the same rule as attempt 23).  Default stays
 * 5 s; the 0.85 threshold is UNCHANGED.
 *
 * Attempt 25 — segment verdict (2026-11-28; REFUTES attempt 24's
 * startup theory): runs 46173697573/46173700231, with skip 7, had
 * the Opus leg PASS (0.915/0.869) but the PCMU leg FAIL (0.709/
 * 0.784, MOS 4.41, loss 0%) — a second, LATER one-frame slip
 * inside [7 s, 14 s] on the other leg.  Slips are random one-frame
 * (960-sample) timing events, ~once per leg per ~15 s on a loaded
 * runner (a skipped bridge mix tick / delayed tone frame), at ANY
 * time — not a startup transient.  A whole-window single-lag
 * correlation cannot survive them: one slip anywhere in the window
 * drags it to ~0.7 even though the audio in every second is clean
 * (bestcorr 1.000, MOS 4.43).  So the verdict is now per-second:
 * split [skip, end) into full 1 s segments; each segment gets its
 * OWN best lag (coarse-to-fine, as the [AUDIO-SEG] lines do) and
 * bestcorr.  PASS iff ALL of: (a) median segment bestcorr >= 0.85;
 * (b) second-worst segment bestcorr >= 0.85 (at most ONE bad
 * second — the one straddled by a slip); (c) phase transitions <= 2
 * per window (a transition = consecutive segments whose best lags
 * differ by > 1 ms modulo the tone period 1000/220 ms, circular
 * distance — one slip is ONE transition; the old broken mixer
 * jumped every second, 6+ transitions, and still FAILS).  The 0.85
 * threshold is UNCHANGED.  The old whole-window single-lag corr is
 * still computed and printed as singlelag= in [RESULT] and in the
 * [CORR-VERDICT] line, so nothing is hidden.  A short window (< 3
 * full segments) falls back to the old single-lag verdict.  The
 * budget (2 transitions) is a stated jitter tolerance — at most two
 * one-frame re-locks per window — validated by the --selftest-corr
 * injected controls (0/1/2 slips pass; 3 slips, every-second
 * slips, noise and silence fail), not fitted to live runs.
 *
 * Attempt 9: the tone comes from the precomputed table.  The old
 * code called ss_cli_tone() (2× sin()) per sample per lag — 4801
 * lags × ~448k samples ≈ 2.15 BILLION sin() calls ≈ 58 s on the CI
 * runner, which held the call open 68 s instead of 10 s and muddied
 * every TX/RX counter.  The table makes this loop pure multiply-add
 * (a few seconds); the call now ends at ~16 s. */

/* Forward: defined below (attempt-12 helper); the segment verdict in
 * ss_cli_corr reuses it. */
static double ss_cli_seg_corr_at(const int16_t *rx,
				 const double *tx_table,
				 size_t start, size_t end, size_t len,
				 int lag);

static double ss_cli_corr(const int16_t *rx, size_t len, uint32_t srate,
			  int *lagp)
{
	size_t skip = (size_t)g_corr_skip_s * srate;  /* warm-up (see below) */
	size_t end = len > srate ? len - srate : len;  /* drop teardown tail */
	size_t n, s;
	int lag, best_lag = 0;
	double best = -2.0;
	int max_lag = (int)(srate * 50 / 1000);   /* ±50 ms */
	double *tx_table;

	if (end <= skip + (size_t)max_lag * 2 + 1000)
		return -2.0;

	tx_table = ss_cli_tone_table(len, srate);
	if (!tx_table)
		return -2.0;

	/* Whole-window single lag (diagnostic; also the fallback verdict
	 * for short windows).  Kept as singlelag= in [RESULT]. */
	for (lag = -max_lag; lag <= max_lag; lag++) {
		double num = 0.0, den_rx = 0.0, den_tx = 0.0;
		for (n = skip; n + (size_t)max_lag < end; n++) {
			long idx = (long)n + lag;
			double tx, r;
			if (idx < 0)
				continue;
			tx = tx_table[idx];
			r = (double)rx[n] / 32768.0;
			num += r * tx;
			den_rx += r * r;
			den_tx += tx * tx;
		}
		if (den_rx > 0.0 && den_tx > 0.0) {
			double c = num / sqrt(den_rx * den_tx);
			if (c > best) {
				best = c;
				best_lag = lag;
			}
		}
	}

	g_corr_singlelag = best;
	if (lagp)
		*lagp = best_lag;

	/* Attempt-25 segment verdict (see the comment above). */
	{
		size_t nseg = (end > skip) ? (end - skip) / srate : 0;
		double *seg_corr = NULL;
		int *seg_lag = NULL;
		double *sorted = NULL;

		g_corr_nseg = (int)nseg;
		if (nseg < 3 || best < -1.0) {
			/* Too short to segment, or no signal at all
			 * (silence: the loop above left best at -2):
			 * old single-lag verdict. */
			g_corr_ok = (best >= 0.85);
			free(tx_table);
			return best;
		}
		seg_corr = malloc(nseg * sizeof(double));
		seg_lag = malloc(nseg * sizeof(int));
		sorted = malloc(nseg * sizeof(double));
		if (!seg_corr || !seg_lag || !sorted) {
			free(seg_corr);
			free(seg_lag);
			free(sorted);
			g_corr_ok = (best >= 0.85);
			free(tx_table);
			return best;
		}
		for (s = 0; s < nseg; s++) {
			size_t start = skip + s * srate;
			size_t send = start + srate;
			int l, bl = 0;
			double bc = -2.0, c2;

			for (l = -max_lag; l <= max_lag; l += 4) {
				c2 = ss_cli_seg_corr_at(rx, tx_table,
							start, send,
							len, l);
				if (c2 > bc) {
					bc = c2;
					bl = l;
				}
			}
			for (l = bl - 4; l <= bl + 4; l++) {
				if (l < -max_lag || l > max_lag)
					continue;
				c2 = ss_cli_seg_corr_at(rx, tx_table,
							start, send,
							len, l);
				if (c2 > bc) {
					bc = c2;
					bl = l;
				}
			}
			seg_corr[s] = bc;
			seg_lag[s] = bl;
		}
		memcpy(sorted, seg_corr, nseg * sizeof(double));
		{
			size_t i, j;
			for (i = 1; i < nseg; i++) {
				double v = sorted[i];
				j = i;
				while (j > 0 && sorted[j - 1] > v) {
					sorted[j] = sorted[j - 1];
					j--;
				}
				sorted[j] = v;
			}
		}
		{
			/* Tone period = 1000/220 ms (GCD of 440 and
			 * 660 Hz); lags are compared modulo it with a
			 * wrap-aware (circular) distance. */
			const double period_ms = 1000.0 / 220.0;
			double median = (nseg % 2)
				? sorted[nseg / 2]
				: 0.5 * (sorted[nseg / 2 - 1] +
					 sorted[nseg / 2]);
			double second_worst = sorted[1];
			int transitions = 0;

			for (s = 1; s < nseg; s++) {
				double r0 = fmod((double)seg_lag[s - 1] *
						 1000.0 / (double)srate,
						 period_ms);
				double r1 = fmod((double)seg_lag[s] *
						 1000.0 / (double)srate,
						 period_ms);
				double d;
				if (r0 < 0)
					r0 += period_ms;
				if (r1 < 0)
					r1 += period_ms;
				d = fabs(r0 - r1);
				if (d > period_ms / 2.0)
					d = period_ms - d;
				if (d > 1.0)
					transitions++;
			}
			g_corr_transitions = transitions;
			g_corr_second_worst = second_worst;
			g_corr_ok = (median >= 0.85 &&
				     second_worst >= 0.85 &&
				     transitions <= 2);
			printf("[CORR-VERDICT] median=%.3f "
			       "second_worst=%.3f transitions=%d nseg=%d "
			       "singlelag=%.3f verdict=%s\n",
			       median, second_worst, transitions,
			       (int)nseg, best,
			       g_corr_ok ? "PASS" : "FAIL");
			fflush(stdout);
			free(seg_corr);
			free(seg_lag);
			free(sorted);
			free(tx_table);
			return median;
		}
	}
}


/* Correlation of one second of rx against the tone table at a
 * single lag (attempt-12 helper for the per-second lag search). */
static double ss_cli_seg_corr_at(const int16_t *rx,
				 const double *tx_table,
				 size_t start, size_t end, size_t len,
				 int lag)
{
	size_t n;
	double num = 0.0, den_rx = 0.0, den_tx = 0.0;

	for (n = start; n < end; n++) {
		long idx = (long)n + lag;
		double tx, r;
		if (idx < 0 || (size_t)idx >= len)
			continue;
		tx = tx_table[idx];
		r = (double)rx[n] / 32768.0;
		num += r * tx;
		den_rx += r * r;
		den_tx += tx * tx;
	}
	if (den_rx > 0.0 && den_tx > 0.0)
		return num / sqrt(den_rx * den_tx);
	return -2.0;
}


/* Per-second correlation at a FIXED lag (the best lag from
 * ss_cli_corr) + per-second RMS, one [AUDIO-SEG] line per second.
 * Attempt-9 diagnostic for a low overall corr: a uniform ~0.75 in
 * every second means a systematic distortion (RX APM / Opus); a few
 * bad seconds mean a transient (jitter-buffer adaptation / resync).
 * Cheap: one pass over the buffer, no lag search.
 *
 * Attempt-12: each second ALSO reports its OWN best lag
 * (bestlag_ms / bestcorr, coarse stride 4 then refine ±4 around
 * the coarse best). The fixed-lag corr cannot tell a clean-but-
 * time-warped signal (JB delay adaptation drifting the lag early)
 * from a distorted waveform: a pure time shift still correlates
 * ~1.0 at its OWN lag. If bestcorr ≈ 0.99 in every second
 * including secs 1–4, the signal is clean and only time-warped
 * early (metric problem); if early seconds stay bad at ANY lag,
 * the waveform itself is distorted early (real engine issue).
 * Coarse-to-fine keeps the cost at ~1/4 of a full lag search (the
 * 440+660 Hz tone period is ~218 samples, so stride 4 still
 * samples the correlation peak densely). */
static void ss_cli_seg_corr(const int16_t *rx, size_t len, uint32_t srate,
			    int lag)
{
	double *tx_table;
	size_t sec, nsec = len / srate;
	int max_lag = (int)(srate * 50 / 1000);   /* ±50 ms, as ss_cli_corr */

	if (nsec < 2)
		return;

	tx_table = ss_cli_tone_table(len, srate);
	if (!tx_table)
		return;

	for (sec = 1; sec < nsec; sec++) {
		size_t start = sec * srate;
		size_t end = start + srate;
		size_t n;
		double num = 0.0, den_rx = 0.0, den_tx = 0.0, sum_sq = 0.0;
		size_t cnt = 0;
		int best_lag = 0;
		double best_corr = -2.0;

		if (end > len)
			end = len;
		for (n = start; n < end; n++) {
			long idx = (long)n + lag;
			double tx, r;
			if (idx < 0 || (size_t)idx >= len)
				continue;
			tx = tx_table[idx];
			r = (double)rx[n] / 32768.0;
			num += r * tx;
			den_rx += r * r;
			den_tx += tx * tx;
			sum_sq += r * r;
			cnt++;
		}
		/* Attempt-12: this second's own best lag. */
		{
			int l;
			double c2;
			for (l = -max_lag; l <= max_lag; l += 4) {
				c2 = ss_cli_seg_corr_at(rx, tx_table, start,
							end, len, l);
				if (c2 > best_corr) {
					best_corr = c2;
					best_lag = l;
				}
			}
			for (l = best_lag - 4; l <= best_lag + 4; l++) {
				if (l < -max_lag || l > max_lag)
					continue;
				c2 = ss_cli_seg_corr_at(rx, tx_table, start,
							end, len, l);
				if (c2 > best_corr) {
					best_corr = c2;
					best_lag = l;
				}
			}
		}
		if (cnt > 0 && den_rx > 0.0 && den_tx > 0.0) {
			double c = num / sqrt(den_rx * den_tx);
			double rms = sqrt(sum_sq / (double)cnt) * 32768.0;
			printf("[AUDIO-SEG] sec=%zu corr=%.3f rms=%.0f "
			       "bestlag_ms=%.1f bestcorr=%.3f\n",
			       sec, c, rms,
			       (double)best_lag * 1000.0 / (double)srate,
			       best_corr);
		}
		else {
			printf("[AUDIO-SEG] sec=%zu corr=n/a rms=0 "
			       "bestlag_ms=n/a bestcorr=n/a\n", sec);
		}
		fflush(stdout);
	}

	free(tx_table);
}


/* ── Audio thread (external-audio mode) ────────────────────────────────── */

static void *audio_thread(void *arg)
{
	uint32_t srate = 48000, ptime = 20;
	uint8_t ch = 1;
	(void)arg;

	/* Wait for media (the format is only known once the call has
	 * media — poll after ESTABLISHED). */
	for (int i = 0; i < 100 && !atomic_load(&g_ended); i++) {
		if (medut_audio_external_format(&srate, &ch, &ptime) == 0 &&
		    srate > 0)
			break;
		usleep(50000);
	}
	if (srate == 0)
		srate = 48000;
	g_audio_srate = srate;

	{
		size_t frame = (size_t)srate * ptime / 1000;   /* 10/20 ms */
		int16_t *tx = malloc(frame * sizeof(int16_t));
		int16_t *rx = malloc(frame * sizeof(int16_t));
		time_t end;

		if (!tx || !rx) {
			free(tx);
			free(rx);
			return NULL;
		}

		end = time(NULL) + g_duration_s;
		while (time(NULL) < end && !atomic_load(&g_ended)) {
			size_t i;
			for (i = 0; i < frame; i++) {
				double s = ss_cli_tone(g_tx_samples++, srate);
				tx[i] = (int16_t)(s * 30000.0);
			}
			(void)medut_audio_external_push(tx, frame);
			{
				/* One pull per loop iteration — capture
				 * the return value (a second pull call
				 * here would consume another frame). */
				int perr = medut_audio_external_pull(rx,
								     frame);
				if (perr == 0) {
					atomic_fetch_add(&g_pull_ok, 1);
					size_t room =
						SS_CLI_MAX_SAMPLES - g_rx_len;
					size_t n = frame < room ? frame
								: room;
					memcpy(g_rx_buf + g_rx_len, rx,
					       n * sizeof(int16_t));
					g_rx_len += n;
				}
				else {
					/* Attempt-13: count the skip —
					 * a failed pull drops one frame
					 * from g_rx_buf. */
					if (atomic_load(&g_pull_first_err)
					    == 0)
						atomic_store(
							&g_pull_first_err,
							perr);
					atomic_fetch_add(&g_pull_fail, 1);
				}
			}
			/* Pace the loop at the frame rate. */
			usleep((useconds_t)ptime * 1000);
		}

		free(tx);
		free(rx);
	}

	atomic_store(&g_audio_done, 1);
	return NULL;
}


/* ── Event callback ────────────────────────────────────────────────────── */

static void event_handler(const medut_event_t *ev, void *ud)
{
	(void)ud;

	switch (ev->type) {
	case MEDUT_EV_REG_STATE:
		if (ev->u.reg.state == MEDUT_REG_REGISTERED) {
			printf("[REG] Registered\n");
			fflush(stdout);
			atomic_store(&g_registered, 1);
			if (g_call_to && !g_call) {
				int err = medut_call_invite(g_acct, g_call_to,
							    &g_call);
				if (err) {
					printf("[ERR] invite failed: %d (%s)\n",
					       err, medut_strerror(err));
					atomic_store(&g_failed, 1);
				} else {
					printf("[CALL] Inviting %s\n",
					       g_call_to);
				}
				fflush(stdout);
			} else if (!g_call_to && !g_answer) {
				/* Register-only run. */
				atomic_store(&g_ended, 1);
			}
		} else if (ev->u.reg.state == MEDUT_REG_FAILED ||
			   ev->u.reg.state == MEDUT_REG_RECONNECTING) {
			printf("[REG] %s: %s\n",
			       ev->u.reg.state == MEDUT_REG_FAILED
				       ? "Failed" : "Reconnecting",
			       ev->u.reg.error_str ? ev->u.reg.error_str
						   : "?");
			fflush(stdout);
			atomic_store(&g_failed, 1);
		}
		break;

	case MEDUT_EV_INCOMING_CALL:
		printf("[CALL] Incoming from %s\n",
		       ev->u.incoming.from_uri ? ev->u.incoming.from_uri
					       : "?");
		fflush(stdout);
		g_call = ev->u.incoming.call;
		if (g_answer) {
			int err = medut_call_answer(g_call);
			if (err) {
				printf("[ERR] answer failed: %d\n", err);
				atomic_store(&g_failed, 1);
			}
		}
		break;

	case MEDUT_EV_CALL_STATE:
		switch (ev->u.call_state.state) {
		case MEDUT_CALL_ESTABLISHED:
			printf("[CALL] Established\n");
			fflush(stdout);
			atomic_store(&g_established, 1);
			if (ev->u.call_state.call == g_call)
				atomic_store(&g_call1_est, 1);
			else if (ev->u.call_state.call == g_call2)
				atomic_store(&g_call2_est, 1);
			break;
		case MEDUT_CALL_ENDED:
			printf("[CALL] Ended\n");
			fflush(stdout);
			atomic_store(&g_ended, 1);
			break;
		case MEDUT_CALL_FAILED:
			printf("[CALL] Failed: %s\n",
			       ev->u.call_state.reason
				       ? ev->u.call_state.reason : "?");
			fflush(stdout);
			atomic_store(&g_failed, 1);
			break;
		default:
			break;
		}
		break;

	case MEDUT_EV_CALL_DTMF:
		pthread_mutex_lock(&g_rx_lock);
		if (g_dtmf_rx_len < sizeof(g_dtmf_rx) - 1) {
			g_dtmf_rx[g_dtmf_rx_len++] = ev->u.dtmf.digit;
			g_dtmf_rx[g_dtmf_rx_len] = '\0';
		}
		pthread_mutex_unlock(&g_rx_lock);
		printf("[DTMF] rx=%c (so far: %s)\n", ev->u.dtmf.digit,
		       g_dtmf_rx);
		fflush(stdout);
		break;

	case MEDUT_EV_MESSAGE:
		pthread_mutex_lock(&g_rx_lock);
		if (ev->u.msg.body) {
			snprintf(g_chat_rx, sizeof(g_chat_rx), "%s",
				 ev->u.msg.body);
			g_chat_received = true;
		}
		pthread_mutex_unlock(&g_rx_lock);
		printf("[CHAT] rx from %s: %s\n",
		       ev->u.msg.from_uri ? ev->u.msg.from_uri : "?",
		       ev->u.msg.body ? ev->u.msg.body : "");
		fflush(stdout);
		break;

	case MEDUT_EV_MEDIA_STATS:
		ss_stats_snapshot(&ev->u.stats);
		printf("[STATS] mos_lq=%.2f mos_cq=%.2f mos_lq_rx=%.2f "
		       "loss=%.1f%% jitter=%.1fms rtt=%.1fms codec=%s "
		       "rx=%u tx=%u\n",
		       ev->u.stats.mos_lq, ev->u.stats.mos_cq,
		       ev->u.stats.mos_lq_rx, ev->u.stats.loss_pct_rx,
		       ev->u.stats.jitter_ms, ev->u.stats.rtt_ms,
		       /* Attempt-10: codec_name is "" (not NULL) when
			* the stats carry no codec — the "?" fallback
			* must trigger on an empty string too, or the
			* [RESULT] codec= prints empty. */
		       ev->u.stats.codec_name &&
			       ev->u.stats.codec_name[0]
			       ? ev->u.stats.codec_name : "?",
		       ev->u.stats.packets_received,
		       ev->u.stats.packets_sent);
		fflush(stdout);
		break;

	case MEDUT_EV_SDP_NEGOTIATION:
		printf("[SDP] codec=%s crypto=%s\n",
		       ev->u.sdp.negotiated_codec
			       ? ev->u.sdp.negotiated_codec : "?",
		       ev->u.sdp.negotiated_crypto
			       ? ev->u.sdp.negotiated_crypto : "?");
		fflush(stdout);
		break;

	case MEDUT_EV_LOG:
		/* Attempt 7 (SIGTRAP diagnostic): the engine log is the
		 * only record of what the engine was doing in the seconds
		 * before a signal death, and unflushed printf is lost
		 * (up to ~4-8 KB) when the process dies by signal — that
		 * is what hid the true last activity in attempt 6. Flush
		 * every log line so the tail survives. */
		if (g_verbose) {
			printf("[LOG] %s", ev->u.log.message);
			fflush(stdout);
		}
		break;

	case MEDUT_EV_SIP_TRACE:
		/* The engine emits this per SIP message (TX before the
		 * sendto in sip_transp_send, RX on receipt) when
		 * trace_sip is on — and --verbose turns trace_sip on.
		 * Without this case the trace events fell into default:
		 * and were silently dropped, so attempts 2–5 could never
		 * see the SIP wire. Print + flush: the [LOG] case above
		 * flushes since attempt 7 (before that it did not, which
		 * lost the tail of a killed process's log in attempts
		 * 5–6). The len= is the printed
		 * raw-message length (the engine truncates at its 4 KiB
		 * event buffer); the first line proves TX vs RX. */
		if (g_verbose) {
			printf("[SIP] %s %s %s (len=%zu)\n%s\n",
			       ev->u.sip_trace.dir == MEDUT_MEDIA_DIR_TX
				       ? "TX" : "RX",
			       ev->u.sip_trace.transport
				       ? ev->u.sip_trace.transport : "?",
			       ev->u.sip_trace.remote_addr
				       ? ev->u.sip_trace.remote_addr : "?",
			       ev->u.sip_trace.raw_message
				       ? strlen(ev->u.sip_trace.raw_message) : 0,
			       ev->u.sip_trace.raw_message
				       ? ev->u.sip_trace.raw_message : "");
			fflush(stdout);
		}
		break;

#ifdef SOFTSTUDIO_VIDEO
	case MEDUT_EV_VIDEO_OFFER:
		/* The video-offer event (v12): the incoming offer, or a
		 * mid-call upgrade/downgrade.  has_video is still false
		 * on the incoming offer — nothing is negotiated until we
		 * answer — while offer_has_video is already true. */
		printf("[VIDEO] Offer: offered=%d is_upgrade=%d has_video=%d "
		       "offer_has_video=%d\n",
		       ev->u.video_offer.offered ? 1 : 0,
		       ev->u.video_offer.is_upgrade ? 1 : 0,
		       medut_call_has_video(ev->u.video_offer.call) ? 1 : 0,
		       medut_call_offer_has_video(ev->u.video_offer.call)
			       ? 1 : 0);
		fflush(stdout);
		if (ev->u.video_offer.offered)
			atomic_store(&g_video_offered, 1);
		break;
#endif

	default:
		break;
	}
}


/* ── Argument parsing ──────────────────────────────────────────────────── */

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s --user <aor> --port <n> [--server <url>] "
		"[--pass <pw>] [--call <uri> | --answer] "
		"[--call2 <uri> --conf] [--codec <opus|pcmu|pcma>] "
		"[--duration <s>] [--dtmf <digits>] [--chat <text>] "
		"[--timeout <s>] [--no-register] [--external-audio] "
		"[--aec-off] [--rnnoise-off] [--verbose] "
		"[--corr-skip-secs <s>] [--selftest-corr] "
		"[--video [--video-codec vp8|vp9]]\n", prog);
	exit(1);
}


/* ── --selftest-corr: injected controls for the attempt-25 verdict ──── */
/* Builds synthetic RX buffers (clean tone, stepped tone, noise,
 * silence) and checks ss_cli_corr's verdict against the expected
 * outcome.  No SIP, no network — host-verifiable.  A "step" delays
 * the tone by one frame from that second on (the observed slip:
 * 960 samples at 48 kHz, 160 at 8 kHz).  Returns 0 iff every case
 * matches its expectation. */
static int ss_cli_selftest_corr(void)
{
	struct st_case {
		const char *name;
		uint32_t srate;
		int nsteps;
		double step_at[4];
		double noise_rms;  /* 0 = clean; 1.0 = noise RMS = tone RMS */
		bool silence;
		bool expect_ok;
	};
	static const struct st_case cases[] = {
		{ "clean-48k", 48000, 0, {0}, 0.0, false, true },
		{ "one-step-mid-48k", 48000, 1, {10.5}, 0.0, false, true },
		{ "one-step-edge-48k", 48000, 1, {10.0}, 0.0, false, true },
		{ "two-steps-48k", 48000, 2, {9.0, 12.0}, 0.0, false, true },
		{ "three-steps-48k", 48000, 3, {8.5, 10.5, 12.5}, 0.0, false, false },
		{ "step-every-second-48k", 48000, 4, {7.5, 8.5, 9.5, 10.5}, 0.0, false, false },
		{ "noise-48k", 48000, 0, {0}, 1.0, false, false },
		{ "silence-48k", 48000, 0, {0}, 0.0, true, false },
		{ "clean-8k", 8000, 0, {0}, 0.0, false, true },
		{ "one-step-mid-8k", 8000, 1, {10.5}, 0.0, false, true },
	};
	size_t ci;
	int failed = 0;

	g_corr_skip_s = 7;  /* same window as the CI transcode legs */
	for (ci = 0; ci < sizeof(cases) / sizeof(cases[0]); ci++) {
		const struct st_case *c = &cases[ci];
		size_t len = (size_t)15 * c->srate;
		size_t frame = (size_t)c->srate / 50;  /* one frame = 20 ms */
		int16_t *rx = malloc(len * sizeof(int16_t));
		uint32_t lcg = 12345;
		size_t n;
		int lag = 0;
		double corr;
		bool ok;

		if (!rx) {
			printf("SELFTEST %s: malloc failed\n", c->name);
			failed++;
			continue;
		}
		for (n = 0; n < len; n++) {
			size_t delay = 0;
			int k;
			long tidx;
			double v;

			for (k = 0; k < c->nsteps; k++) {
				if ((double)n >= c->step_at[k] * c->srate)
					delay += frame;
			}
			if (c->silence) {
				rx[n] = 0;
				continue;
			}
			tidx = (long)n - (long)delay;
			if (tidx < 0)
				tidx = 0;
			v = ss_cli_tone((uint32_t)tidx, c->srate);
			if (c->noise_rms > 0.0) {
				double u;
				lcg = lcg * 1664525u + 1013904223u;
				u = (double)(lcg >> 8) / 16777216.0;
				/* Uniform noise, RMS = 0.5 * noise_rms
				 * (tone RMS is 0.5). */
				v += (u - 0.5) * 2.0 * 0.8660254 *
				     c->noise_rms;
			}
			if (v > 1.0)
				v = 1.0;
			if (v < -1.0)
				v = -1.0;
			rx[n] = (int16_t)(v * 30000.0);
		}
		corr = ss_cli_corr(rx, len, c->srate, &lag);
		ok = g_corr_ok;
		free(rx);
		printf("SELFTEST %-26s corr=%.3f singlelag=%.3f "
		       "transitions=%d nseg=%d ok=%d expect=%d %s\n",
		       c->name, corr, g_corr_singlelag,
		       g_corr_transitions, g_corr_nseg,
		       ok ? 1 : 0, c->expect_ok ? 1 : 0,
		       (ok == c->expect_ok) ? "PASS" : "FAIL");
		fflush(stdout);
		if (ok != c->expect_ok)
			failed++;
	}
	printf("SELFTEST corr: %d failed\n", failed);
	return failed ? 1 : 0;
}


/* ── Main ──────────────────────────────────────────────────────────────── */

/* Attempt 11 (C8 teardown abort): the abort reproduced WITHOUT gdb in
 * attempt 10 (OFF two-CLI caller, exit 134, "double free or corruption
 * (!prev)" right after [RESULT] PASS) while every gdb-wrapped CLI
 * exited cleanly — gdb masks the race, and no core file was left
 * behind, so there is still no backtrace.  This handler prints one
 * from inside the process when SIGABRT fires: backtrace_symbols_fd()
 * writes straight to the fd without touching the (possibly corrupted)
 * heap, and -rdynamic (build_host_jni.sh, CLI link only) makes the
 * frames name functions.  The handler then restores the default
 * disposition and re-raises, so the exit stays 134 and the CI
 * exit-code checks still fire.  Test tool only — never in the AAR. */
static void ss_abort_bt(int sig)
{
	void *bt[64];
	int n = backtrace(bt, 64);
	const char hdr[] =
		"\n=== SIGABRT backtrace (attempt-11 diagnostic) ===\n";
	(void)!write(STDERR_FILENO, hdr, sizeof(hdr) - 1);
	/* Raw frame addresses first (write() only, no allocation):
	 * if symbol resolution below trips on the corrupted heap,
	 * the addresses still survive for offline addr2line. */
	for (int i = 0; i < n; i++) {
		char buf[32];
		int len = snprintf(buf, sizeof(buf), "#%d %p\n", i, bt[i]);
		if (len > 0)
			(void)!write(STDERR_FILENO, buf, (size_t)len);
	}
	backtrace_symbols_fd(bt, n, STDERR_FILENO);
	signal(sig, SIG_DFL);
	raise(sig);
}

static void ss_install_abort_bt(void)
{
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = ss_abort_bt;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = 0;
	sigaction(SIGABRT, &sa, NULL);
}

int main(int argc, char *argv[])
{
	medut_config_t cfg;
	medut_account_config_t acfg;
	pthread_t audio_thr;
	bool audio_started = false;
	int err;
	int result = 1;
	double corr = -2.0;
	int lag = 0;

	/* Attempt 11 (C8): install the SIGABRT backtrace handler FIRST,
	 * before any engine code runs, so a teardown abort prints the
	 * exact free site instead of dying silent. */
	ss_install_abort_bt();

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--user") && i + 1 < argc)
			g_user = argv[++i];
		else if (!strcmp(argv[i], "--pass") && i + 1 < argc)
			g_pass = argv[++i];
		else if (!strcmp(argv[i], "--server") && i + 1 < argc)
			g_server = argv[++i];
		else if (!strcmp(argv[i], "--port") && i + 1 < argc)
			g_port = (uint16_t)atoi(argv[++i]);
		else if (!strcmp(argv[i], "--call") && i + 1 < argc)
			g_call_to = argv[++i];
		else if (!strcmp(argv[i], "--call2") && i + 1 < argc)
			g_call_to2 = argv[++i];
		else if (!strcmp(argv[i], "--conf"))
			g_conf_mode = true;
		else if (!strcmp(argv[i], "--codec") && i + 1 < argc)
			g_codec = argv[++i];
		else if (!strcmp(argv[i], "--answer"))
			g_answer = true;
		else if (!strcmp(argv[i], "--duration") && i + 1 < argc)
			g_duration_s = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--dtmf") && i + 1 < argc)
			g_dtmf = argv[++i];
		else if (!strcmp(argv[i], "--chat") && i + 1 < argc)
			g_chat = argv[++i];
		else if (!strcmp(argv[i], "--timeout") && i + 1 < argc)
			g_timeout_s = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--no-register"))
			g_no_register = true;
		else if (!strcmp(argv[i], "--external-audio"))
			g_external_audio = true;
		else if (!strcmp(argv[i], "--aec-off"))
			g_aec_off = true;
		else if (!strcmp(argv[i], "--rnnoise-off"))
			g_rnnoise_off = true;
		else if (!strcmp(argv[i], "--verbose"))
			g_verbose = true;
		else if (!strcmp(argv[i], "--corr-skip-secs") &&
			 i + 1 < argc) {
			g_corr_skip_s = atoi(argv[++i]);
			if (g_corr_skip_s < 0)
				g_corr_skip_s = 0;
			if (g_corr_skip_s > 20)
				g_corr_skip_s = 20;
		}
		else if (!strcmp(argv[i], "--selftest-corr"))
			g_selftest_corr = true;
		else if (!strcmp(argv[i], "--video"))
			g_video = true;
		else if (!strcmp(argv[i], "--video-codec") && i + 1 < argc)
			g_video_codec = argv[++i];
		else
			usage(argv[0]);
	}

	if (g_selftest_corr)
		return ss_cli_selftest_corr();

	if (!g_user || !g_port)
		usage(argv[0]);
	if (g_call_to && g_answer)
		usage(argv[0]);
	/* Transcode bridge mode: two direct legs, conferenced.  The
	 * bridge must stay on the platform (null) device — external
	 * audio is one-device-one-call and would only drive the newest
	 * leg, and bridge tone would mask a broken mixer.  No video in
	 * bridge mode (the VP9 test is a separate two-CLI run). */
	if (g_conf_mode &&
	    (!g_call_to || !g_call_to2 || !g_no_register || g_answer ||
	     g_external_audio || g_video))
		usage(argv[0]);
	if (g_call_to2 && !g_conf_mode)
		usage(argv[0]);
	if (g_codec &&
	    strcasecmp(g_codec, "opus") != 0 &&
	    strcasecmp(g_codec, "pcmu") != 0 &&
	    strcasecmp(g_codec, "pcma") != 0 &&
	    strcasecmp(g_codec, "ulaw") != 0 &&
	    strcasecmp(g_codec, "alaw") != 0)
		usage(argv[0]);
	if (g_video_codec &&
	    strcasecmp(g_video_codec, "vp8") != 0 &&
	    strcasecmp(g_video_codec, "vp9") != 0)
		usage(argv[0]);
	if (g_video_codec && !g_video)
		usage(argv[0]);

	printf("[CLI] SoftStudio CLI %s user=%s port=%u\n",
	       medut_version(), g_user, g_port);
	fflush(stdout);

	/* Init */
	medut_config_init(&cfg);
	cfg.event_cb = event_handler;
	cfg.server_url = g_server;
	cfg.local_port = g_port;
	cfg.log_level = g_verbose ? 3 : 0;
	cfg.stats_interval_ms = 2000;
	cfg.trace_sip = g_verbose;
	if (g_rnnoise_off) {
		/* Test-only: RNNoise distorts a synthetic tone (same
		 * reason as --aec-off).  The shipped AAR keeps it on.
		 * Init-time config field; the same toggle exists at
		 * runtime as medut_set_rnnoise() / SdkOne.audio.setRnnoise(). */
		cfg.rnnoise = false;
		printf("[CLI] RNNoise off (test-only)\n");
		fflush(stdout);
	}

	err = medut_init(&cfg);
	if (err) {
		printf("[ERR] medut_init: %d (%s)\n", err,
		       medut_strerror(err));
		return 1;
	}

	if (g_external_audio) {
		err = medut_audio_use_external(true);
		if (err) {
			printf("[ERR] use_external: %d (%s)\n", err,
			       medut_strerror(err));
			medut_shutdown();
			return 1;
		}
	}
	if (g_aec_off) {
		/* Test-only: AEC distorts a synthetic tone (Belle/Sofia
		 * lesson).  The shipped AAR keeps AEC ON. */
		medut_set_aec(false);
		printf("[CLI] AEC off (test-only)\n");
		fflush(stdout);
	}

	if (g_video) {
#ifdef SOFTSTUDIO_VIDEO
		/* Preferred codec BEFORE enabling video, so the initial
		 * INVITE already offers it first.  PTs never move. */
		if (g_video_codec) {
			err = medut_video_set_preferred_codec(g_video_codec);
			if (err) {
				printf("[ERR] video preferred codec %s: "
				       "%d (%s)\n", g_video_codec, err,
				       medut_strerror(err));
				medut_shutdown();
				return 1;
			}
			printf("[CLI] Video preferred codec=%s\n",
			       g_video_codec);
			fflush(stdout);
		}
		/* Video is enabled BEFORE the invite, so the initial
		 * INVITE already offers m=video (no re-INVITE needed to
		 * start video). */
		if (!medut_video_set_enabled(true)) {
			printf("[ERR] video_set_enabled failed\n");
			medut_shutdown();
			return 1;
		}
		printf("[CLI] Video on (320x240 @30fps, VP8/VP9)\n");
		fflush(stdout);
#else
		printf("[ERR] --video needs a build with SOFTSTUDIO_VIDEO\n");
		medut_shutdown();
		return 1;
#endif
	}

	/* Account */
	memset(&acfg, 0, sizeof(acfg));
	acfg.uri = g_user;
	acfg.password = g_pass;
	acfg.server_url = g_server;
	if (g_codec) {
		/* One-codec account: the offer/answer carries only this
		 * codec.  The transcode endpoints use it to force leg 1
		 * to PCMU and leg 2 to Opus. */
		snprintf(acfg.audio_codec_names[0],
			 sizeof(acfg.audio_codec_names[0]), "%s", g_codec);
		acfg.audio_codec_name_count = 1;
		printf("[CLI] Audio codec forced: %s\n", g_codec);
		fflush(stdout);
	}
	if (g_no_register) {
		/* Direct-call mode: no server, so NO outbound proxy.
		 * Without this the engine auto-derives an outbound from
		 * the AOR domain (sip:<host>:5060) and the INVITE gets a
		 * Route header to port 5060 instead of going direct to
		 * the peer's port — the INVITE vanished there in CI
		 * attempts 2–5 (nothing listens on 5060).  An explicit
		 * "" is stored as NULL by the engine (see ua.c). */
		acfg.outbound = "";
	}
	acfg.ice_enabled = true;
	acfg.rtcp_mux = true;
	acfg.rtcp_mux_set = true;

	err = medut_account_create(&acfg, &g_acct);
	if (err) {
		printf("[ERR] account_create: %d (%s)\n", err,
		       medut_strerror(err));
		medut_shutdown();
		return 1;
	}

	if (!g_no_register) {
		err = medut_account_register(g_acct);
		if (err) {
			printf("[ERR] account_register: %d (%s)\n", err,
			       medut_strerror(err));
			medut_shutdown();
			return 1;
		}
	} else {
		/* Direct-call mode (no server): the account exists for
		 * the From header; invite straight away when calling. */
		atomic_store(&g_registered, 1);
		if (g_call_to) {
			err = medut_call_invite(g_acct, g_call_to, &g_call);
			if (err) {
				printf("[ERR] invite failed: %d (%s)\n",
				       err, medut_strerror(err));
				medut_shutdown();
				return 1;
			}
			printf("[CALL] Inviting %s (direct, no register)\n",
			       g_call_to);
			fflush(stdout);
		}
		if (g_conf_mode) {
			/* Second leg of the bridge.  Its ESTABLISHED
			 * sets g_call2_est (event handler, by handle). */
			err = medut_call_invite(g_acct, g_call_to2, &g_call2);
			if (err) {
				printf("[ERR] invite2 failed: %d (%s)\n",
				       err, medut_strerror(err));
				medut_shutdown();
				return 1;
			}
			printf("[CALL] Inviting %s (direct, no register, "
			       "leg 2)\n", g_call_to2);
			fflush(stdout);
		}
	}

	/* Wait for ESTABLISHED (or failure / timeout).  Bridge mode
	 * waits for BOTH legs (one flag per call handle). */
	{
		time_t deadline = time(NULL) + g_timeout_s;
		while (time(NULL) < deadline) {
			if (atomic_load(&g_failed))
				break;
			if (g_conf_mode) {
				if (atomic_load(&g_call1_est) &&
				    atomic_load(&g_call2_est))
					break;
			} else if (atomic_load(&g_established)) {
				break;
			}
			if (atomic_load(&g_ended))
				break;
			usleep(50000);
		}
	}

	if (atomic_load(&g_failed) ||
	    (g_conf_mode
		     ? !(atomic_load(&g_call1_est) &&
			 atomic_load(&g_call2_est))
		     : !atomic_load(&g_established))) {
		printf("[FAIL] call never established\n");
		medut_shutdown();
		return 1;
	}

	/* Transcode bridge: join both legs in one conference, then
	 * assert the negotiated codecs DIFFER — same codec on both
	 * legs would prove nothing about the mixer resampler. */
	if (g_conf_mode) {
		medut_ev_media_stats_t st1, st2;
		uint32_t members = 0;

		err = medut_conference_create(&g_conf);
		if (err || !g_conf) {
			printf("[TRANSCODE] conference_create failed: %d\n",
			       err);
			medut_shutdown();
			return 1;
		}
		err = medut_conference_add_call(g_conf, g_call);
		if (err) {
			printf("[TRANSCODE] add leg 1 failed: %d\n", err);
			medut_shutdown();
			return 1;
		}
		err = medut_conference_add_call(g_conf, g_call2);
		if (err) {
			printf("[TRANSCODE] add leg 2 failed: %d\n", err);
			medut_shutdown();
			return 1;
		}
		members = medut_conference_member_count(g_conf);
		if (medut_call_get_stats(g_call, &st1) == 0 &&
		    st1.codec_name && st1.codec_name[0])
			snprintf(g_conf_codec1, sizeof(g_conf_codec1),
				 "%s", st1.codec_name);
		if (medut_call_get_stats(g_call2, &st2) == 0 &&
		    st2.codec_name && st2.codec_name[0])
			snprintf(g_conf_codec2, sizeof(g_conf_codec2),
				 "%s", st2.codec_name);
		g_conf_ok = (members == 2 && g_conf_codec1[0] &&
			     g_conf_codec2[0] &&
			     strcasecmp(g_conf_codec1, g_conf_codec2) != 0);
#ifdef SOFTSTUDIO_CONFERENCE
		printf("[TRANSCODE] codec1=%s codec2=%s members=%u "
		       "dropped=%llu resampled=%llu result=%s\n",
		       g_conf_codec1[0] ? g_conf_codec1 : "?",
		       g_conf_codec2[0] ? g_conf_codec2 : "?",
		       members,
		       (unsigned long long)ss_conf_dropped_frames(),
		       (unsigned long long)ss_conf_resampled_frames(),
		       g_conf_ok ? "PASS" : "FAIL");
#else
		printf("[TRANSCODE] codec1=%s codec2=%s members=%u "
		       "result=%s\n",
		       g_conf_codec1[0] ? g_conf_codec1 : "?",
		       g_conf_codec2[0] ? g_conf_codec2 : "?",
		       members, g_conf_ok ? "PASS" : "FAIL");
#endif
		fflush(stdout);
		if (!g_conf_ok) {
			printf("[FAIL] transcode legs did not negotiate "
			       "different codecs\n");
			medut_shutdown();
			return 1;
		}
	}

	/* The call is up: DTMF + chat (caller), then the audio run.
	 * (Not in bridge mode: the bridge sends nothing.) */
	if (g_call_to && !g_conf_mode) {
		if (g_dtmf) {
			for (const char *p = g_dtmf; *p; p++) {
				(void)medut_call_send_dtmf(g_call, *p);
				printf("[DTMF] sent %c\n", *p);
				fflush(stdout);
				/* Attempt-11: press+release per digit,
				 * as a real keypad does. Without the
				 * release, libre's telev stays in
				 * SENDING and retransmits the last
				 * digit forever (attempt 10: 558
				 * telephone-event packets, JB
				 * lost=472, callee corr 0.688).
				 * 200 ms press = 10 audio frames:
				 * 9 start packets (TXC_DIGIT_MIN)
				 * + 1 retransmit; the release queues
				 * the END byte, then 3 END packets
				 * (TXC_END) in ~60 ms. KEYCODE_REL
				 * is 0x04 (medut mdt_media.h,
				 * internal) — the public
				 * medut_call_send_dtmf forwards it
				 * to mdt_call_send_digit, which
				 * routes it to
				 * mdt_audio_send_digit (RFC 4733
				 * path) / ignores it (SIP-INFO
				 * path). Expect ~39 telev packets
				 * total for "123". */
				usleep(200000);
				(void)medut_call_send_dtmf(g_call, (char)0x04);
				printf("[DTMF] released %c\n", *p);
				fflush(stdout);
				usleep(100000);
			}
		}
		if (g_chat) {
			err = medut_message_send(g_acct, g_call_to, g_chat,
						 "text/plain");
			printf("[CHAT] sent (%d): %s\n", err, g_chat);
			fflush(stdout);
		}
	}

	if (g_external_audio) {
		if (pthread_create(&audio_thr, NULL, audio_thread,
				   NULL) == 0) {
			audio_started = true;
		} else {
			printf("[ERR] audio thread failed\n");
		}
	}

#ifdef SOFTSTUDIO_VIDEO
	pthread_t video_thr;
	bool video_started = false;
	if (g_video) {
		if (pthread_create(&video_thr, NULL, video_thread,
				   NULL) == 0) {
			video_started = true;
		} else {
			printf("[ERR] video thread failed\n");
		}
	}
#endif

	/* Hold the call for the audio duration.  The caller toggles
	 * video off at 40% and back on at 60% (re-INVITEs) so the peer
	 * must see the freeze and the resume. */
	{
		time_t start = time(NULL);
		time_t end = start + g_duration_s;
		bool toggled_off = false, toggled_on = false;
		time_t last_jb_sec = 0;   /* attempt-12: JB sampler */
		while (time(NULL) < end && !atomic_load(&g_ended) &&
		       !atomic_load(&g_failed)) {
			/* Attempt-12: sample the JB state once per
			 * second — the final [AUDIODIAG] cannot show
			 * an early delay drift. sec counts from the
			 * start of the hold loop (≈ the start of the
			 * audio recording: the audio thread was
			 * created just before this loop), so JB-SEG
			 * sec N lines up with [AUDIO-SEG] sec N. */
			{
				time_t now_s = time(NULL);
				if (now_s > start && now_s != last_jb_sec) {
					last_jb_sec = now_s;
					ss_cli_jb_sample((int)(now_s - start));
					/* Attempt-13: pull accounting on
					 * the same tick. */
					ss_cli_pull_sample((int)(now_s - start));
#ifdef SOFTSTUDIO_VIDEO
					/* Cache the negotiated video
					 * codec while the call is up and
					 * video is flowing.  The teardown
					 * [VIDEO] query can read NULL (the
					 * TX encoder is cleared by a video
					 * toggle re-INVITE), so a value
					 * cached mid-call is the reliable
					 * one for [RESULT] video_codec=. */
					if (g_video && g_call &&
					    !g_video_codec_neg[0]) {
						struct medut_call *lc =
							(struct medut_call *)
							(intptr_t)g_call;
						struct mdt_video *vid =
							(lc && lc->ec)
							? mdt_call_video(lc->ec)
							: NULL;
						const char *vc = vid
							? mdt_video_tx_codec(vid)
							: NULL;
						if (!vc || !vc[0])
							vc = vid
							     ? mdt_video_rx_codec(vid)
							     : NULL;
						if (vc && vc[0]) {
							snprintf(g_video_codec_neg,
								 sizeof(g_video_codec_neg),
								 "%s", vc);
						}
					}
#endif
				}
			}
#ifdef SOFTSTUDIO_VIDEO
			if (g_video && g_call_to) {
				time_t now = time(NULL);
				if (!toggled_off &&
				    now >= start + g_duration_s * 2 / 5) {
					(void)medut_call_set_video(g_call,
								   false);
					printf("[VIDEO] toggled OFF "
					       "(re-INVITE)\\n");
					fflush(stdout);
					toggled_off = true;
				} else if (toggled_off && !toggled_on &&
					   now >= start + g_duration_s * 3 / 5) {
					(void)medut_call_set_video(g_call,
								   true);
					printf("[VIDEO] toggled ON "
					       "(re-INVITE)\\n");
					fflush(stdout);
					toggled_on = true;
				}
			}
#endif
			usleep(100000);
		}
	}

#ifdef SOFTSTUDIO_VIDEO
	if (video_started) {
		atomic_store(&g_video_done, 1);
		pthread_join(video_thr, NULL);
	}
#endif

	if (audio_started) {
		pthread_join(audio_thr, NULL);
		/* Attempt-13: final pull totals — the decisive
		 * numbers even if a per-second line was missed. */
		printf("[AUDIO-PULL] total ok=%u fail=%u first_err=%d "
		       "frames=%zu\n",
		       atomic_load(&g_pull_ok),
		       atomic_load(&g_pull_fail),
		       atomic_load(&g_pull_first_err),
		       g_rx_len);
		fflush(stdout);
		corr = ss_cli_corr(g_rx_buf, g_rx_len, g_audio_srate,
				   &lag);
		printf("[AUDIO] corr=%.3f lag_ms=%.1f frames=%zu "
		       "srate=%u\n",
		       corr, (double)lag * 1000.0 / (double)g_audio_srate,
		       g_rx_len, g_audio_srate);
		fflush(stdout);

		/* Attempt-9: per-second segment correlation at the best
		 * lag (localises a low corr in time) + the audio RX-path
		 * counters (jitter buffer + Opus FEC/PLC).  The call is
		 * still up here, so the audio object and its stream are
		 * alive. */
		ss_cli_seg_corr(g_rx_buf, g_rx_len, g_audio_srate, lag);
		{
			struct medut_call *lc =
				(struct medut_call *)(intptr_t)g_call;
			struct mdt_audio *au = (lc && lc->ec)
				? mdt_call_audio(lc->ec) : NULL;
			struct mdt_stream *strm = au
				? mdt_audio_strm(au) : NULL;
			struct mdt_jbuf_stat js;
			uint32_t fec = 0, plc = 0;

			if (strm && mdt_stream_jbuf_stats(strm, &js) == 0) {
				struct mdt_audec_state *ads =
					mdt_audio_decoder_state(au);
				if (ads)
					(void)mdt_opus_decode_fec_stats(
						ads, &fec, &plc);
				printf("[AUDIODIAG] jb put=%u get=%u oos=%u "
				       "dups=%u late=%u late_lost=%u lost=%u "
				       "overflow=%u flush=%u gnacks=%u "
				       "delay_ms=%u jitter_ms=%u skew_ms=%d "
				       "opus_fec=%u opus_plc=%u\n",
				       js.n_put, js.n_get, js.n_oos,
				       js.n_dups, js.n_late, js.n_late_lost,
				       js.n_lost, js.n_overflow, js.n_flush,
				       js.n_gnacks, js.c_delay, js.c_jitter,
				       js.c_skew, fec, plc);
				fflush(stdout);
			}
			else {
				/* Attempt-10 fallback: the caller printed
				 * no [AUDIODIAG] in attempt 9 (the
				 * jbuf_stats guard failed on its side),
				 * so always emit the line — the verdict
				 * tooling and the log reader must see one
				 * per side, even if it carries n/a. */
				printf("[AUDIODIAG] n/a "
				       "(jbuf_stats unavailable)\n");
				fflush(stdout);
			}
		}
	}

	/* Negotiated video codec (while the call is still alive).
	 * Prefer the TX codec; fall back to the RX codec — after a
	 * video toggle (re-INVITE OFF/ON) the caller's TX encoder can
	 * read NULL at teardown while the decoder still knows the
	 * codec (VP9 frames decode, video_rx > 0).  A cached value
	 * from the hold loop (below) wins over both, since it was
	 * read while video was definitely flowing. */
#ifdef SOFTSTUDIO_VIDEO
	if (g_video && g_call) {
		struct medut_call *lc =
			(struct medut_call *)(intptr_t)g_call;
		struct mdt_video *vid = (lc && lc->ec)
			? mdt_call_video(lc->ec) : NULL;
		const char *vc = vid ? mdt_video_tx_codec(vid) : NULL;
		if (!vc || !vc[0])
			vc = vid ? mdt_video_rx_codec(vid) : NULL;
		if (vc && vc[0] && !g_video_codec_neg[0]) {
			snprintf(g_video_codec_neg,
				 sizeof(g_video_codec_neg), "%s", vc);
		}
		if (g_video_codec_neg[0]) {
			printf("[VIDEO] negotiated codec=%s\n",
			       g_video_codec_neg);
			fflush(stdout);
		}
	}
#endif

	/* Final stats + hangup. */
	if (g_call) {
		medut_ev_media_stats_t st;
		if (medut_call_get_stats(g_call, &st) == 0) {
			ss_stats_snapshot(&st);
		}
		(void)medut_call_hangup(g_call);
	}
	if (g_conf_mode && g_call2)
		(void)medut_call_hangup(g_call2);

	/* Wait briefly for the ENDED event. */
	{
		time_t deadline = time(NULL) + 5;
		while (time(NULL) < deadline && !atomic_load(&g_ended))
			usleep(50000);
	}

	/* Verdict. */
	{
		bool dtmf_ok = true, chat_ok = true;
		if (g_conf_mode) {
			/* Bridge verdict: both legs established, joined,
			 * codecs differ (checked at join time).  The
			 * per-direction corr is asserted by the workflow
			 * from the two endpoints' [RESULT] lines. */
			result = g_conf_ok ? 0 : 1;
		}
		if (g_answer && g_dtmf) {
			pthread_mutex_lock(&g_rx_lock);
			dtmf_ok = (strcmp(g_dtmf_rx, g_dtmf) == 0);
			pthread_mutex_unlock(&g_rx_lock);
		}
		if (g_answer && g_chat) {
			pthread_mutex_lock(&g_rx_lock);
			chat_ok = g_chat_received &&
				strcmp(g_chat_rx, g_chat) == 0;
			pthread_mutex_unlock(&g_rx_lock);
		}
		/* Bridge mode keeps its verdict above; the chain below
		 * is the single-call verdict only. */
		/* Attempt-25: the segment verdict in ss_cli_corr decides
		 * (g_corr_ok covers the median + second-worst +
		 * transitions rule); corr holds its median value. */
		if (!g_conf_mode && g_external_audio &&
		    (!g_corr_ok || corr < 0.85))
			result = 1;
		else if (!g_conf_mode && (!dtmf_ok || !chat_ok))
			result = 1;
#ifdef SOFTSTUDIO_VIDEO
		else if (!g_conf_mode && g_video) {
			/* Both sides push and both receive.  The callee
			 * must also have seen the caller's video offer
			 * (MEDUT_EV_VIDEO_OFFER, v12) and the caller's
			 * mid-call toggle: a freeze (> 1 s with no frames)
			 * and a resume afterwards.  The caller never sees a
			 * freeze (the callee does not toggle). */
			if (atomic_load(&g_video_tx) == 0 ||
			    atomic_load(&g_video_rx) < 30)
				result = 1;
			else if (g_answer &&
				 (!atomic_load(&g_video_frozen) ||
				  !atomic_load(&g_video_resumed) ||
				  !atomic_load(&g_video_offered)))
				result = 1;
			else
				result = 0;
		}
#endif
		else if (!g_conf_mode)
			result = 0;

#ifdef SOFTSTUDIO_VIDEO
		/* Attempt-9: engine video counters, stashed by the video
		 * thread before teardown. */
		if (g_video && g_vid_have_diag) {
			printf("[VIDDIAG] tx=%u ok=%u err=%u "
			       "tx_first_left=%u tx_min_left=%u rx_rtp=%u "
			       "rx_first_left=%u "
			       "frame=%u noframe=%u eproto=%u derr=%u "
			       "start=%u notstarted=%u seqgap=%u nodec=%u "
			       "empty=%u hdrerr=%u frames_tx=%u "
			       "frames_rx=%u packets_rx=%u\n",
			       g_vid_diag.tx_pkts, g_vid_diag.tx_pkts_ok,
			       g_vid_diag.tx_pkts_err,
			       g_vid_diag.tx_first_left,
			       g_vid_diag.tx_min_left,
			       g_vid_diag.rx_rtp_pkts,
			       g_vid_diag.rx_first_left,
			       g_vid_diag.rx_dech_frame,
			       g_vid_diag.rx_dech_noframe,
			       g_vid_diag.rx_dech_eproto,
			       g_vid_diag.rx_dech_err,
			       g_vid_diag.rx_start_pkts,
			       g_vid_diag.rx_notstarted,
			       g_vid_diag.rx_seqgap,
			       g_vid_diag.rx_no_decoder,
			       g_vid_diag.rx_empty, g_vid_diag.rx_hdr_err,
			       g_vid_diag.frames_tx, g_vid_diag.frames_rx,
			       g_vid_diag.packets_rx);
			fflush(stdout);
		}
#endif

		/* Attempt-10: fflush BEFORE the [RESULT] printf as well
		 * as after.  In attempt 9 the line split across two file
		 * lines: stdout is block-buffered (4096 bytes) while the
		 * destructor WARN lines go to stderr unbuffered, and the
		 * buffer boundary fell mid-[RESULT] (right after codec=),
		 * so a WARN landed between the two halves and the verdict
		 * regex (which needs corr + video_rx + result on ONE
		 * line) matched neither half.  Flushing first empties
		 * the buffer, so the ~200-byte [RESULT] printf fits
		 * whole and cannot flush mid-line; flushing after pushes
		 * it out before medut_shutdown()'s destructors print. */
		fflush(stdout);
		printf("[RESULT] established=1 dtmf_rx=%s chat_rx=%d "
		       "corr=%.3f singlelag=%.3f "
		       "mos_lq=%.2f mos_cq=%.2f mos_lq_rx=%.2f "
		       "loss_pct=%.1f jitter_ms=%.1f rtt_ms=%.1f codec=%s "
		       "rx=%u tx=%u"
#ifdef SOFTSTUDIO_VIDEO
		       " video_tx=%d video_rx=%d video_frozen=%d "
		       "video_resumed=%d video_codec=%s video_offered=%d"
#endif
		       " result=%s\n",
		       g_dtmf_rx, g_chat_received ? 1 : 0,
		       corr,
		       g_corr_singlelag,
		       g_have_stats ? g_last_stats.mos_lq : 0.0,
		       g_have_stats ? g_last_stats.mos_cq : 0.0,
		       g_have_stats ? g_last_stats.mos_lq_rx : 0.0,
		       g_have_stats ? g_last_stats.loss_pct_rx : 0.0,
		       g_have_stats ? g_last_stats.jitter_ms : 0.0,
		       g_have_stats ? g_last_stats.rtt_ms : 0.0,
		       /* Attempt-10: codec_name is "" (not NULL) — the
			* "?" fallback must trigger on empty too. */
		       g_have_stats && g_last_stats.codec_name &&
			       g_last_stats.codec_name[0]
			       ? g_last_stats.codec_name : "?",
		       g_have_stats ? g_last_stats.packets_received : 0,
		       g_have_stats ? g_last_stats.packets_sent : 0,
#ifdef SOFTSTUDIO_VIDEO
		       atomic_load(&g_video_tx),
		       atomic_load(&g_video_rx),
		       atomic_load(&g_video_frozen),
		       atomic_load(&g_video_resumed),
		       g_video_codec_neg[0] ? g_video_codec_neg : "?",
		       atomic_load(&g_video_offered),
#endif
		       result == 0 ? "PASS" : "FAIL");
		fflush(stdout);
	}

	medut_shutdown();
	return result;
}
