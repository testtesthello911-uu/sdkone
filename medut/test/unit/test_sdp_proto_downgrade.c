/**
 * @file test_sdp_proto_downgrade.c  SDES offer vs plain-RTP answer
 *
 * Pins the Soft Call One v1.0 no-audio defect (2026-11-29): our SDES
 * offer is RTP/SAVP ("srtp-mand").  A peer that does not do SRTP
 * (amarip's 123 IVR) answers RTP/AVP.  libre's sdp_decode() compares
 * the answer proto against the offer proto AND the media line's alt
 * protos (sdp_media_proto_cmp, re/src/sdp/media.c); on a mismatch it
 * stores the answer proto in m->uproto and zeroes the remote port
 * (re/src/sdp/msg.c: sa_set_port(&m->raddr, m->uproto ? 0 : port)).
 * sdp_media_align_formats() then early-returns, no format gets
 * sup=true, and sdp_media_rformat() returns NULL (its own port-0
 * check) — so the audio never starts, the SDP event reports
 * codec=—, no RTP flows, and the call sits ESTABLISHED in total
 * silence while the Report shows a vacuous MOS 4.41.
 *
 * The fix (medut/src/menc/sdes_srtp.c media_alloc) sets the alt
 * protos unconditionally for ALL SDES modes, not only when our proto
 * is RTP/AVP — the exact call this test makes in the "fixed" half.
 *
 * Two halves, same answer each time:
 *   trap  — no alt protos (the v1.0 bug): rport 0, rformat NULL.
 *   fixed — alt protos set (the fix):    rport 5004, rformat PCMU/PCMA.
 * Controls: an RTP/SAVP answer and a best-effort RTP/AVP offer both
 * work in either half.
 *
 * Links libre only, from the host sysroot.
 * Build: make -C test/unit test_sdp_proto_downgrade && ./test/unit/test_sdp_proto_downgrade
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <re.h>

static int g_pass, g_fail;

#define CHECK(cond) do { if (cond) g_pass++; else { g_fail++; \
	fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)


/* One offer/answer pair.  Returns 0 on success. */
static int run_case(const char *offer_proto, const char *answer_proto,
		    bool set_alt, const char *codec, const char *codec_id,
		    uint16_t expect_port, bool expect_fmt)
{
	struct sdp_session *sess = NULL;
	struct sdp_media *m = NULL;
	struct sa laddr;
	struct mbuf *mb = NULL;
	int err = 0;

	sa_set_str(&laddr, "127.0.0.1", 5004);

	err = sdp_session_alloc(&sess, &laddr);
	if (err || !sess)
		return -1;

	err = sdp_media_add(&m, sess, "audio", 5004, offer_proto);
	if (err || !m)
		goto out;

	/* A real offer carries its formats; the remote format list is
	 * what the answer populates, and rformat() reads that. */
	err = sdp_format_add(NULL, m, false, codec_id, codec,
			     8000, 1, NULL, NULL, NULL, false, NULL);
	if (err)
		goto out;

	/* The SDES fix, verbatim: alt protos for ALL SDES modes. */
	if (set_alt) {
		err = sdp_media_set_alt_protos(m, 4,
					       "RTP/AVP",
					       "RTP/AVPF",
					       "RTP/SAVP",
					       "RTP/SAVPF");
		if (err)
			goto out;
	}

	/* Encode the offer first: sdp_encode(offer=true) moves the
	 * local media from lmedial to medial — exactly the outgoing
	 * call flow (sipsess_offer_handler).  Only then does the
	 * answer decode find the media line to compare protos on. */
	{
		struct mbuf *offer = NULL;
		err = sdp_encode(&offer, sess, true);
		mem_deref(offer);
		if (err)
			goto out;
	}

	/* The peer's answer: plain RTP, same port, same codec. */
	mb = mbuf_alloc(512);
	if (!mb) {
		err = ENOMEM;
		goto out;
	}
	err = mbuf_printf(mb,
		"v=0\r\n"
		"o=- 0 0 IN IP4 127.0.0.1\r\n"
		"s=-\r\n"
		"c=IN IP4 127.0.0.1\r\n"
		"t=0 0\r\n"
		"m=audio 5004 %s %s\r\n"
		"a=rtpmap:%s %s/8000\r\n",
		answer_proto, codec_id, codec_id, codec);
	if (err)
		goto out;
	mbuf_set_pos(mb, 0);

	err = sdp_decode(sess, mb, false);
	if (err)
		goto out;

	CHECK(sdp_media_rport(m) == expect_port);
	CHECK((sdp_media_rformat(m, codec) != NULL) == expect_fmt);

	/* The offer proto is preserved: the answer proto is accepted
	 * through the alt-proto list, not by rewriting the offer. */
	if (set_alt)
		CHECK(0 == str_cmp(sdp_media_proto(m), offer_proto));

 out:
	mem_deref(mb);
	mem_deref(sess);
	return err;
}


int main(void)
{
	int err = libre_init();
	if (err) {
		fprintf(stderr, "libre_init: %s\n", strerror(err));
		return 1;
	}

	/* ── The defect: SDES offer (RTP/SAVP), plain answer (RTP/AVP) ── */
	/* Trap: no alt protos — remote port zeroed, no remote format. */
	run_case("RTP/SAVP", "RTP/AVP", false, "PCMU", "0", 0, false);
	run_case("RTP/SAVP", "RTP/AVP", false, "PCMA", "8", 0, false);
	run_case("RTP/SAVP", "RTP/AVPF", false, "PCMU", "0", 0, false);
	/* Fixed: the SDES alt protos — port kept, format found. */
	run_case("RTP/SAVP", "RTP/AVP", true, "PCMU", "0", 5004, true);
	run_case("RTP/SAVP", "RTP/AVP", true, "PCMA", "8", 5004, true);
	run_case("RTP/SAVP", "RTP/AVPF", true, "PCMU", "0", 5004, true);

	/* ── Controls: these worked before the fix and must keep working ── */
	/* SRTP peer answers in kind. */
	run_case("RTP/SAVP", "RTP/SAVP", false, "PCMU", "0", 5004, true);
	run_case("RTP/SAVP", "RTP/SAVP", true, "PCMU", "0", 5004, true);
	/* Best-effort "srtp" offer (RTP/AVP) — the only mode the old
	 * code set alt protos for. */
	run_case("RTP/AVP", "RTP/AVP", false, "PCMU", "0", 5004, true);
	run_case("RTP/AVP", "RTP/AVP", true, "PCMU", "0", 5004, true);

	libre_close();

	printf("test_sdp_proto_downgrade: %d passed, %d failed\n",
	       g_pass, g_fail);
	return g_fail ? 1 : 0;
}
