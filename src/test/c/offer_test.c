/* offer_test.c — host proof for C9 (L-2): with the codec lock set to
 * G.711-only, the outgoing offer contains only PCMA/PCMU.
 *
 * Drives the real C9 path (mdt_codec_lock_set -> mdt_codecs_build, the
 * same builder mdt_call_streams_alloc uses to pick the effective list)
 * and then builds the SDP media exactly as the engine does
 * (audio.c add_audio_codec -> sdp_format_add, same arguments) and
 * encodes the offer with sdp_encode.  No network, no SIP stack, no
 * call object (struct mdt_call is opaque — the per-call setter feeds
 * the SAME builder from call->codecs, and the lock is the
 * G.711-only-dial path, so the lock case is the one proven here;
 * a live call proving the lock end-to-end is a phone/CI test).
 *
 * Checks:
 *  - lock "PCMA/8000/1,PCMU/8000/1" resolves to exactly [PCMA, PCMU]
 *    in order (PT 8, 0; srate 8000).
 *  - the encoded offer contains a=rtpmap for PCMA + PCMU and NO opus
 *    rtpmap, and the m=audio line lists only PT 8 and 0.
 *  - an unknown-codec CSV resolves to 0 (the streams_alloc fallback
 *    trigger: a list that resolves to nothing falls back to the UA
 *    list instead of offering zero codecs).
 *  - without the lock the registry DOES contain opus, and the same
 *    builder + encoder fed the default order (opus first) DOES put
 *    opus in the offer — so the lock is what keeps opus out.
 *  - a per-call CSV resolves identically through the same builder
 *    ("PCMU/8000/1" -> [PCMU] only).
 * Exit 0 = ALL PASSED.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <ctype.h>

#include <re.h>
#include "medut.h"
#include "media/mdt_media.h"
#include "core/mdt.h"
#include "sip/mdt_sip.h"

static int passed, failed;

static void check(const char *name, int ok)
{
	if (ok) { passed++; printf("PASS %s\n", name); }
	else    { failed++; printf("FAIL %s\n", name); }
}

/* Case-insensitive substring search (the SDP encoder writes the
 * codec name as registered, lowercase "opus" — check both cases so
 * a future rename cannot hide it). */
static int contains_ci(const char *hay, const char *needle)
{
	size_t nl = strlen(needle);
	size_t i;
	if (!hay || !nl)
		return 0;
	for (i = 0; hay[i]; i++) {
		size_t j;
		for (j = 0; j < nl; j++) {
			if (!hay[i + j] ||
			    tolower((unsigned char)hay[i + j]) !=
			    tolower((unsigned char)needle[j]))
				break;
		}
		if (j == nl)
			return 1;
	}
	return 0;
}

/* Build the SDP offer text for one effective codec list (the list
 * mdt_codecs_build produced).  Mirrors audio.c add_audio_codec
 * argument-for-argument.  Returns a malloc'd NUL-terminated copy
 * (caller frees), or NULL on error. */
static char *offer_for_list(struct list *effl)
{
	struct sdp_session *sess = NULL;
	struct sdp_media *m = NULL;
	struct sa laddr;
	struct mbuf *mb = NULL;
	struct le *le;
	char *out = NULL;
	size_t len;
	int err;

	sa_init(&laddr, AF_INET);
	err = sdp_session_alloc(&sess, &laddr);
	if (err)
		return NULL;
	err = sdp_media_add(&m, sess, "audio", 5000, sdp_proto_rtpavp);
	if (err)
		goto out;
	for (le = list_head(effl); le; le = le->next) {
		const struct mdt_aucodec *ac = le->data;
		err = sdp_format_add(NULL, m, false, ac->pt, ac->name,
				     ac->crate, ac->pch, ac->fmtp_ench,
				     ac->fmtp_cmph, (void *)ac, false,
				     "%s", ac->fmtp);
		if (err)
			goto out;
	}
	err = sdp_encode(&mb, sess, true);
	if (err)
		goto out;
	len = mbuf_get_left(mb);
	out = malloc(len + 1);
	if (out) {
		memcpy(out, mbuf_buf(mb), len);
		out[len] = '\0';
	}
out:
	mem_deref(mb);
	mem_deref(sess);
	return out;
}

/* The payload types on the m=audio line, after "RTP/AVP ".  Returns 1
 * when the line's PT list is exactly "8 0" (G.711-only offer). */
static int mline_is_g711_only(const char *sdp)
{
	const char *m = strstr(sdp, "m=audio ");
	const char *p, *e;
	char pts[32];
	size_t n;
	if (!m)
		return 0;
	p = strstr(m, "RTP/AVP ");
	if (!p)
		return 0;
	p += 8;
	e = strchr(p, '\r');
	if (!e)
		e = strchr(p, '\n');
	if (!e)
		return 0;
	n = (size_t)(e - p);
	if (n >= sizeof(pts))
		return 0;
	memcpy(pts, p, n);
	pts[n] = '\0';
	return strcmp(pts, "8 0") == 0;
}

int main(void)
{
	struct list effl;
	struct le eff_le[16];
	medut_opus_config_t opus_cfg;
	size_t n;
	char *sdp = NULL;

	libre_init();

	memset(&opus_cfg, 0, sizeof(opus_cfg));
	check("offer.g711_init", mdt_g711_init() == 0);
	check("offer.opus_init", mdt_opus_init(&opus_cfg, 0) == 0);

	/* The registry holds opus (so without the lock the offer
	 * would contain it) and both G.711 codecs. */
	check("offer.registry_has_opus",
	      mdt_aucodec_find(mdt_aucodecl(), "opus", 48000, 1) != NULL);
	check("offer.registry_has_pcma",
	      mdt_aucodec_find(mdt_aucodecl(), "PCMA", 8000, 1) != NULL);
	check("offer.registry_has_pcmu",
	      mdt_aucodec_find(mdt_aucodecl(), "PCMU", 8000, 1) != NULL);

	/* 1. The lock resolves to exactly [PCMA, PCMU], in order. */
	check("offer.lock_set",
	      mdt_codec_lock_set("PCMA/8000/1,PCMU/8000/1") == 0);
	check("offer.lock_get",
	      mdt_codec_lock_get() &&
	      strcmp(mdt_codec_lock_get(),
		     "PCMA/8000/1,PCMU/8000/1") == 0);
	list_init(&effl);
	n = mdt_codecs_build(&effl, eff_le, 16, mdt_codec_lock_get());
	check("offer.lock_resolves_2", n == 2);
	if (n == 2) {
		const struct mdt_aucodec *a0 = list_head(&effl)->data;
		const struct mdt_aucodec *a1 =
			list_head(&effl)->next->data;
		check("offer.lock_order_pcma_first",
		      strcmp(a0->name, "PCMA") == 0 &&
		      strcmp(a0->pt, "8") == 0 && a0->srate == 8000);
		check("offer.lock_order_pcmu_second",
		      strcmp(a1->name, "PCMU") == 0 &&
		      strcmp(a1->pt, "0") == 0 && a1->srate == 8000);
	}

	/* 2. The encoded offer from that list: PCMA + PCMU only. */
	sdp = offer_for_list(&effl);
	check("offer.encode_ok", sdp != NULL);
	if (sdp) {
		printf("  locked offer:\n%s", sdp);
		check("offer.has_pcma_rtpmap",
		      strstr(sdp, "a=rtpmap:8 PCMA/8000") != NULL);
		check("offer.has_pcmu_rtpmap",
		      strstr(sdp, "a=rtpmap:0 PCMU/8000") != NULL);
		check("offer.no_opus",
		      !contains_ci(sdp, "opus"));
		check("offer.mline_g711_only",
		      mline_is_g711_only(sdp));
		free(sdp);
		sdp = NULL;
	}
	/* The le storage is reused for the next build: unlink the
	 * nodes first (list_append asserts on an already-linked le). */
	list_clear(&effl);

	/* 3. An unknown-codec CSV resolves to nothing (the
	 * streams_alloc fallback trigger). */
	list_init(&effl);
	n = mdt_codecs_build(&effl, eff_le, 16, "NOPE/8000/1");
	check("offer.unknown_resolves_0", n == 0);
	list_clear(&effl);

	/* 4. A per-call CSV resolves identically through the same
	 * builder (the per-call path feeds this builder from
	 * call->codecs). */
	list_init(&effl);
	n = mdt_codecs_build(&effl, eff_le, 16, "PCMU/8000/1");
	check("offer.percall_pcmu_only", n == 1);
	if (n == 1) {
		const struct mdt_aucodec *a0 = list_head(&effl)->data;
		check("offer.percall_is_pcmu",
		      strcmp(a0->name, "PCMU") == 0);
	}
	list_clear(&effl);

	/* 5. Contrast: the default order (opus first, D30) DOES put
	 * opus in the offer through the same builder + encoder — so
	 * the lock, not the encoder, is what keeps opus out. */
	list_init(&effl);
	n = mdt_codecs_build(&effl, eff_le, 16,
			     "opus/48000/1,PCMA/8000/1,PCMU/8000/1");
	check("offer.default_resolves_3", n == 3);
	sdp = offer_for_list(&effl);
	check("offer.default_encode_ok", sdp != NULL);
	if (sdp) {
		check("offer.default_has_opus",
		      strstr(sdp, "opus/48000") != NULL);
		check("offer.default_has_pcma",
		      strstr(sdp, "PCMA/8000") != NULL);
		check("offer.default_mline_not_g711_only",
		      !mline_is_g711_only(sdp));
		free(sdp);
		sdp = NULL;
	}
	list_clear(&effl);

	check("offer.lock_clear", mdt_codec_lock_set(NULL) == 0);
	check("offer.lock_cleared", mdt_codec_lock_get() == NULL);

	libre_close();

	printf("offer_test: %d passed, %d failed\n", passed, failed);
	return failed ? 1 : 0;
}
