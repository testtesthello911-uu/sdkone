/* jbuf_wrap_test.c — host proof that the jitter buffer survives RTP
 * sequence-number and timestamp wrap (T2 / §5.1).
 *
 * 120 packets at 48 kHz, 20 ms frames, fed on the real clock:
 * seq starts at 65476 (wraps 65535 -> 0 after 60 packets) and ts
 * starts at 0xFFFFF000 (wraps 2^32 after 5 packets).  Every played
 * frame must come back in exact sender order with no gap, no duplicate
 * and no late loss — the wrap must be invisible to the playout.
 * Also proves the v14 initial-depth API: with init 100 ms the first
 * played frame's delay is 100 ms, not the 40 ms minimum.
 * Exit 0 = ALL PASSED. No network, no Android. */
#define _POSIX_C_SOURCE 200809L   /* nanosleep() with -std=c11 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <time.h>

#include <re.h>
#include "media/mdt_media.h"

#define SRATE   48000
#define FRAME   960          /* 20 ms @ 48 kHz */
#define NPKT    120
#define SEQ0    65476
#define TS0     0xFFFFF000u

static int fails = 0;

/* usleep() is gone from POSIX.1-2008 (and hidden with -std=c11);
 * nanosleep() is the replacement. */
static void sleep_ms(unsigned ms)
{
	struct timespec ts;
	ts.tv_sec = ms / 1000;
	ts.tv_nsec = (long)(ms % 1000) * 1000000L;
	(void)nanosleep(&ts, NULL);
}

#define CHECK(cond, ...) do { \
	if (!(cond)) { \
		printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); \
		fails++; \
	} \
} while (0)

/* Drain every due frame, recording the played sequence numbers.
 * Returns the number of frames drained this call. */
static int drain(struct mdt_jbuf *jb, uint16_t *played, int *nplayed,
		 uint32_t *played_ts, int max)
{
	int drained = 0;

	for (;;) {
		struct rtp_header h;
		void *mb = NULL;
		int err = mdt_jbuf_get(jb, &h, &mb);
		if (err == EAGAIN || err == 0) {
			if (*nplayed < max) {
				played[*nplayed] = h.seq;
				played_ts[*nplayed] = h.ts;
				(*nplayed)++;
			}
			drained++;
			mem_deref(mb);
			if (err == 0)
				break;
			continue;
		}
		break;
	}
	return drained;
}

static int run_wrap(void)
{
	struct mdt_jbuf *jb = NULL;
	struct mbuf *mb;
	uint16_t played[NPKT + 8];
	uint32_t played_ts[NPKT + 8];
	int nplayed = 0;
	int err, i;

	err = mdt_jbuf_alloc(&jb, 40, 400, 50);
	CHECK(err == 0, "alloc err %d", err);
	if (!jb)
		return 1;
	err = mdt_jbuf_set_type(jb, MDT_JBUF_ADAPTIVE);
	CHECK(err == 0, "set_type err %d", err);
	mdt_jbuf_set_srate(jb, SRATE);

	mb = mbuf_alloc(8);
	CHECK(mb != NULL, "mbuf alloc failed");
	if (!mb) {
		mem_deref(jb);
		return 1;
	}

	for (i = 0; i < NPKT; i++) {
		struct rtp_header h;
		memset(&h, 0, sizeof(h));
		h.seq = (uint16_t)(SEQ0 + i);
		h.ts = TS0 + (uint32_t)i * FRAME;
		h.ssrc = 1234;
		/* Arrival: now, in ts units.  The transit (arrival - ts)
		 * stays near-constant, so no jitter growth and no
		 * discontinuity — only the wrap is exercised. */
		h.ts_arrive = (uint32_t)tmr_jiffies() * (SRATE / 1000);

		err = mdt_jbuf_put(jb, &h, mb);
		if (err) {
			CHECK(0, "put %d (seq %u) err %d", i, h.seq, err);
			break;
		}

		/* 20 ms between arrivals, draining what is due. */
		sleep_ms(20);
		(void)drain(jb, played, &nplayed, played_ts, NPKT + 8);
	}

	/* Drain the tail (up to 5 s). */
	for (i = 0; i < 500 && nplayed < NPKT; i++) {
		sleep_ms(10);
		(void)drain(jb, played, &nplayed, played_ts, NPKT + 8);
	}

	CHECK(nplayed == NPKT, "played %d frames, want %d", nplayed, NPKT);

	if (nplayed == NPKT) {
		int bad = 0;
		for (i = 0; i < NPKT; i++) {
			uint16_t want = (uint16_t)(SEQ0 + i);
			if (played[i] != want) {
				if (bad < 5)
					printf("FAIL: played[%d] seq %u, want %u\n",
					       i, played[i], want);
				bad++;
			}
		}
		CHECK(bad == 0, "%d frames out of order / missing", bad);

		/* ts advances exactly one frame per packet, across the
		 * 2^32 wrap (signed 32-bit difference, so the wrap is
		 * invisible). */
		bad = 0;
		for (i = 0; i + 1 < NPKT; i++) {
			int32_t d = (int32_t)(played_ts[i + 1] - played_ts[i]);
			if (d != FRAME) {
				if (bad < 5)
					printf("FAIL: ts step %d -> %d = %d, want %d\n",
					       i, i + 1, d, FRAME);
				bad++;
			}
		}
		CHECK(bad == 0, "%d ts steps wrong", bad);

		/* The wrap really happened in this run. */
		CHECK(played_ts[0] == TS0 && played_ts[NPKT - 1] < TS0,
		      "ts did not wrap (first %u last %u)",
		      played_ts[0], played_ts[NPKT - 1]);
		CHECK(played[0] == SEQ0 && played[NPKT - 1] == (uint16_t)(SEQ0 + NPKT - 1),
		      "seq did not wrap (first %u last %u)",
		      played[0], played[NPKT - 1]);
	}

	{
		struct mdt_jbuf_stat st;
		if (mdt_jbuf_stats(jb, &st) == 0)
			CHECK(st.n_late_lost == 0, "late_lost %u, want 0",
			      st.n_late_lost);
	}

	mem_deref(mb);
	mem_deref(jb);
	return 0;
}

static int run_init_depth(void)
{
	struct mdt_jbuf *jb = NULL;
	struct mbuf *mb;
	struct rtp_header h;
	int err;

	err = mdt_jbuf_alloc(&jb, 40, 400, 50);
	CHECK(err == 0, "init: alloc err %d", err);
	if (!jb)
		return 1;
	err = mdt_jbuf_set_type(jb, MDT_JBUF_ADAPTIVE);
	CHECK(err == 0, "init: set_type err %d", err);

	/* v14: initial depth 100 ms, applied when the rate is known. */
	mdt_jbuf_set_init(jb, 100);
	mdt_jbuf_set_srate(jb, SRATE);

	mb = mbuf_alloc(8);
	memset(&h, 0, sizeof(h));
	h.seq = 1;
	h.ts = 100000;
	h.ssrc = 99;
	h.ts_arrive = (uint32_t)tmr_jiffies() * (SRATE / 1000);

	err = mdt_jbuf_put(jb, &h, mb);
	CHECK(err == 0, "init: put err %d", err);

	{
		struct mdt_jbuf_stat st;
		if (mdt_jbuf_stats(jb, &st) == 0)
			CHECK(st.c_delay == 100,
			      "init: first-frame delay %u ms, want 100",
			      st.c_delay);
	}

	mem_deref(mb);
	mem_deref(jb);
	return 0;
}

int main(void)
{
	libre_init();

	run_wrap();
	run_init_depth();

	libre_close();

	if (fails) {
		printf("jbuf_wrap_test: %d FAILURES\n", fails);
		return 1;
	}
	printf("jbuf_wrap_test: ALL PASSED\n");
	return 0;
}
