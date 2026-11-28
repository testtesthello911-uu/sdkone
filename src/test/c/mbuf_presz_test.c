/**
 * @file mbuf_presz_test.c  Regression test for the video SIGTRAP (CI attempt 7).
 *
 * Root cause (proven by gdb in attempt 7, voice-test #1261): the video TX
 * packet handler did `mbuf_set_pos(mb, MDT_STREAM_PRESZ)` on a FRESH
 * mbuf_alloc (pos=0, end=0). mbuf_set_pos runs MBUF_CHECK_POS
 * (re_mbuf.h: `if (mb->pos > mb->end) RE_BREAKPOINT;`) — 16 > 0, so the
 * first video frame trapped (SIGTRAP) in both CLIs. The check is LIVE
 * because Medut's build does NOT define RELEASE (#ifndef RELEASE
 * #define MBUF_DEBUG 1). The fix (ss_video.c, ss_video_packet_handler):
 * `mb->pos = mb->end = MDT_STREAM_PRESZ;` — the audio.c:267 pattern —
 * which makes pos == end, so the check passes and mbuf_write_mem
 * advances end as it writes.
 *
 * This test proves BOTH halves with the REAL libre mbuf code:
 *   (1) the OLD pattern traps on a fresh mbuf (child process, must die
 *       with SIGTRAP — the exact attempt-7 crash);
 *   (2) the NEW pattern leaves the mbuf in exactly the state
 *       mdt_stream_send expects: end == PRESZ + hdr + pld, the payload
 *       sitting right after the reserved RTP-header space, and rewinding
 *       to PRESZ (what the stream send does to prepend the RTP header)
 *       is legal.
 *
 * PRESZ = 16 = MDT_STREAM_PRESZ (4 + 12, medut/src/media/mdt_media.h:38).
 * The header is included only for the value; the test uses the literal
 * so it does not drag in the whole media stack.
 *
 * (3) Attempt 10 (video TX rewind): the handler wrote hdr+pld into the
 * mbuf and handed it to mdt_stream_send WITHOUT rewinding pos to
 * PRESZ (the audio.c encode_rtp_send pattern).  libre's rtp_send
 * backs up RTP_HEADER_SIZE from mb->pos and sends [pos, end) — with
 * pos at the END of the payload it wrote the 12-byte RTP header over
 * the last 12 payload bytes and sent a header-only datagram.  That is
 * the attempt-9 symptom (video tx ok, rx_rtp == tx, empty == rx_rtp,
 * dech never runs).  This part reproduces the OLD shape (12 bytes)
 * and proves the NEW shape (rewind to PRESZ: 12 + hdr + pld bytes,
 * payload intact) with the REAL rtp_encode — no socket, no network.
 */
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <re.h> /* umbrella only: the individual re_*.h files have
		   * no include guards, so mixing them with re.h
		   * double-defines everything. re.h pulls in
		   * re_types/re_mem/re_mbuf/re_rtp. */

#define TEST_PRESZ 16 /* MDT_STREAM_PRESZ = 4 + 12 */

static int failures = 0;

#define CHECK(cond, ...) do { \
	if (!(cond)) { \
		++failures; \
		printf("FAIL: " __VA_ARGS__); \
		printf("\n"); \
	} \
} while (0)

/* Simulate exactly what libre's rtp_send() does to the mbuf
 * (third_party/re/src/rtp/rtp.c — minus the final udp_send, which
 * needs a socket): back up RTP_HEADER_SIZE, encode the header,
 * restore pos.  Returns the datagram length udp_send would send
 * (or (size_t)-1 when rtp_send would EBADMSG). */
static size_t rtp_send_shape(struct rtp_sock *rs, struct mbuf *mb,
			     uint8_t pt, uint32_t ts)
{
	size_t pos;
	int err;

	if (mb->pos < RTP_HEADER_SIZE)
		return (size_t)-1;

	mbuf_advance(mb, -RTP_HEADER_SIZE);
	pos = mb->pos;
	err = rtp_encode(rs, false, true, pt, ts, mb);
	if (err)
		return (size_t)-1;
	mb->pos = pos;
	return mbuf_get_left(mb);
}

int main(void)
{
	/* --- (1) the OLD pattern must trap on a fresh mbuf --- */
	pid_t pid = fork();
	if (pid == 0) {
		/* child: reproduce the attempt-7 crash exactly */
		struct mbuf *mb = mbuf_alloc(TEST_PRESZ + 4 + 636);
		if (!mb)
			_exit(2);
		mbuf_set_pos(mb, TEST_PRESZ); /* 16 > end(0) -> RE_BREAKPOINT */
		_exit(0); /* reached only if the check is compiled out */
	}
	else if (pid > 0) {
		int status = 0;
		if (waitpid(pid, &status, 0) < 0) {
			printf("FAIL: waitpid failed\n");
			return 1;
		}
		if (WIFEXITED(status)) {
			printf("FAIL: old pattern did NOT trap "
			       "(child exited %d) — MBUF_DEBUG off?\n",
			       WEXITSTATUS(status));
			++failures;
		}
		else if (WIFSIGNALED(status) && WTERMSIG(status) == SIGTRAP) {
			printf("PASS: old pattern traps with SIGTRAP "
			       "(attempt-7 crash reproduced)\n");
		}
		else {
			printf("FAIL: old pattern died with unexpected "
			       "signal %d\n",
			       WIFSIGNALED(status) ? WTERMSIG(status) : -1);
			++failures;
		}
	}
	else {
		printf("FAIL: fork failed\n");
		return 1;
	}

	/* --- (2) the NEW pattern: fixed handler behaviour --- */
	{
		/* fake VP8 payload descriptor (4 bytes) + first-frame
		 * payload (636 bytes — the exact pld_len of the crashing
		 * frame in attempt 7) */
		uint8_t hdr[4] = { 0x10, 0x00, 0x00, 0x00 };
		uint8_t pld[636];
		struct mbuf *mb;
		int err;

		memset(pld, 0x5a, sizeof(pld));

		mb = mbuf_alloc(TEST_PRESZ + sizeof(hdr) + sizeof(pld));
		CHECK(mb != NULL, "mbuf_alloc failed");
		if (!mb)
			return 1;

		CHECK(mb->pos == 0 && mb->end == 0,
		      "fresh mbuf is not pos=0, end=0 (pos=%zu end=%zu)",
		      mb->pos, mb->end);

		/* THE FIX (ss_video.c): direct assignment of BOTH fields */
		mb->pos = mb->end = TEST_PRESZ;

		err = mbuf_write_mem(mb, hdr, sizeof(hdr));
		CHECK(err == 0, "mbuf_write_mem(hdr) failed: %d", err);
		err = mbuf_write_mem(mb, pld, sizeof(pld));
		CHECK(err == 0, "mbuf_write_mem(pld) failed: %d", err);

		CHECK(mb->end == TEST_PRESZ + sizeof(hdr) + sizeof(pld),
		      "end wrong: %zu, want %zu",
		      mb->end, TEST_PRESZ + sizeof(hdr) + sizeof(pld));
		CHECK(mb->pos == mb->end,
		      "pos != end after writes (pos=%zu end=%zu)",
		      mb->pos, mb->end);
		CHECK(memcmp(mb->buf + TEST_PRESZ, hdr, sizeof(hdr)) == 0,
		      "hdr not at offset PRESZ");
		CHECK(memcmp(mb->buf + TEST_PRESZ + sizeof(hdr),
			     pld, sizeof(pld)) == 0,
		      "pld not right after hdr");
		CHECK(mb->size >= mb->end,
		      "mbuf overflowed (size=%zu end=%zu)",
		      mb->size, mb->end);

		/* rewinding to PRESZ — what the stream send does to
		 * prepend the RTP header into the reserved space —
		 * must now be legal (16 <= end) */
		mbuf_set_pos(mb, TEST_PRESZ);
		CHECK(mb->pos == TEST_PRESZ,
		      "rewind to PRESZ failed (pos=%zu)", mb->pos);

		mem_deref(mb);
		printf("PASS: fixed pattern builds the TX mbuf correctly\n");
	}

	/* --- (3) attempt-10: the video TX rewind (rtp_send shape) --- */
	{
		uint8_t hdr[4] = { 0x10, 0x00, 0x00, 0x00 };
		uint8_t pld[636];
		struct rtp_sock *rs = NULL;
		struct mbuf *mb;
		size_t dlen;
		int err;

		memset(pld, 0x5a, sizeof(pld));

		err = rtp_alloc(&rs);
		CHECK(err == 0 && rs != NULL, "rtp_alloc failed: %d", err);
		if (!rs)
			return 1;

		/* OLD (attempt-9) handler: writes, no rewind.  The
		 * datagram rtp_send ships is header-only (12 bytes);
		 * the payload never leaves the box.  This is the
		 * attempt-9 symptom (rx_rtp == tx, empty == rx_rtp)
		 * reproduced with the real libre code. */
		mb = mbuf_alloc(TEST_PRESZ + sizeof(hdr) + sizeof(pld));
		CHECK(mb != NULL, "mbuf_alloc failed");
		if (!mb)
			return 1;
		mb->pos = mb->end = TEST_PRESZ;
		(void)mbuf_write_mem(mb, hdr, sizeof(hdr));
		(void)mbuf_write_mem(mb, pld, sizeof(pld));
		dlen = rtp_send_shape(rs, mb, 100, 90000);
		CHECK(dlen == 12,
		      "OLD path datagram is %zu bytes, want 12 "
		      "(header-only)", dlen);
		if (dlen == 12)
			printf("PASS: OLD path (no rewind) sends a "
			       "header-only 12-byte datagram — attempt-9 "
			       "video bug reproduced\n");
		mem_deref(mb);

		/* NEW (attempt-10) handler: the fix — rewind to PRESZ
		 * before the stream send (the audio.c
		 * encode_rtp_send pattern). */
		mb = mbuf_alloc(TEST_PRESZ + sizeof(hdr) + sizeof(pld));
		CHECK(mb != NULL, "mbuf_alloc failed");
		if (!mb)
			return 1;
		mb->pos = mb->end = TEST_PRESZ;
		(void)mbuf_write_mem(mb, hdr, sizeof(hdr));
		(void)mbuf_write_mem(mb, pld, sizeof(pld));
		mb->pos = TEST_PRESZ; /* THE FIX (ss_video.c) */
		dlen = rtp_send_shape(rs, mb, 100, 90000);
		CHECK(dlen == 12 + sizeof(hdr) + sizeof(pld),
		      "NEW path datagram is %zu bytes, want %zu",
		      dlen, 12 + sizeof(hdr) + sizeof(pld));
		CHECK(mb->pos == 4,
		      "NEW path datagram does not start at the header "
		      "(pos=%zu)", mb->pos);
		CHECK(memcmp(mb->buf + TEST_PRESZ, hdr, sizeof(hdr)) == 0,
		      "NEW path hdr corrupted by the RTP header write");
		CHECK(memcmp(mb->buf + TEST_PRESZ + sizeof(hdr),
			     pld, sizeof(pld)) == 0,
		      "NEW path payload corrupted by the RTP header "
		      "write");
		CHECK((mb->buf[4] >> 6) == 2, "RTP version != 2");
		CHECK((mb->buf[5] & 0x7f) == 100, "RTP PT != 100");
		CHECK((mb->buf[5] >> 7) == 1, "RTP marker not set");
		if (dlen == 12 + sizeof(hdr) + sizeof(pld))
			printf("PASS: NEW path (rewind) sends %zu bytes, "
			       "payload intact — attempt-10 video fix "
			       "proven\n", dlen);
		mem_deref(mb);
		mem_deref(rs);
	}

	if (failures) {
		printf("mbuf_presz_test: %d FAILURES\n", failures);
		return 1;
	}

	printf("mbuf_presz_test: ALL PASSED\n");
	return 0;
}
