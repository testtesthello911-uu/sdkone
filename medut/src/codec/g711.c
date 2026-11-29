/**
 * @file g711.c G.711 Audio Codec
 *
 * Copyright (C) 2010 - 2015 Alfred E. Heggestad
 *
 * Adapted from baresip's modules/g711/g711.c (BSD-3-Clause); see THIRD_PARTY_NOTICES.
 */

#include <re.h>
#include <rem.h>
#include "../media/mdt_media.h"


/**
 * @defgroup g711 g711
 *
 * The G.711 audio codec
 */


/**
 * G.711 packet-loss concealment (v5.18, SoftStudio).
 *
 * BareSip ships SpanDSP PLC for G.711; SDK One never had any — a lost
 * G.711 frame reached the receiver as silence (aureceiver.c skips the
 * plch call when it is NULL), so a lossy G.711 call sounded broken
 * while the Opus path concealed the same loss.  This is a simple
 * last-good-frame repeat with a decaying gain (0.9 for the first three
 * concealed frames, 0.5 after that), the same shape the SDK Five
 * receiver uses — no codec state is needed, G.711 is stateless, so the
 * last decoded frame is all the history there is.  At most 160 samples
 * (one 20 ms frame) are kept; a longer loss run keeps repeating the
 * same frame at 0.5 gain rather than fading to silence, which the
 * receiver's own burst-concealment already bounds.
 */
/*
 * Per-codec decoder state (this file defines the layout, as opus_dec.c
 * defines its own — mdt_media.h only forward-declares the struct and
 * the receiver treats it as opaque).  G.711 is stateless, so the state
 * is only the PLC history: the last good frame, repeated with a
 * decaying gain while packets are lost.
 */
struct mdt_audec_state {
	int16_t last_good[160];
	size_t last_len;              /* samples in last_good (0 = none yet) */
	unsigned plc_count;          /* consecutive concealed frames */
};

static int g711_decode_update(struct mdt_audec_state **adsp,
			      const struct mdt_aucodec *ac,
			      const char *fmtp)
{
	struct mdt_audec_state *st;
	(void)ac;
	(void)fmtp;

	if (!adsp)
		return EINVAL;

	if (*adsp)
		return 0;

	/* Mirror mdt_opus_decode_update (opus_dec.c): mem_zalloc with the
	 * default destructor, so the receiver owns the state lifetime. */
	st = mem_zalloc(sizeof(*st), NULL);
	if (!st)
		return ENOMEM;

	*adsp = st;
	return 0;
}

static int g711_plc(struct mdt_audec_state *ads,
		    int fmt, void *sampv, size_t *sampc,
		    const uint8_t *buf, size_t len)
{
	int16_t *p = sampv;
	size_t i;
	int gain;  /* Q8: 230 = 0.9, 128 = 0.5 */

	(void)buf;
	(void)len;

	if (!ads || !sampv || !sampc)
		return EINVAL;

	if (fmt != AUFMT_S16LE)
		return ENOTSUP;

	/* No good frame yet: nothing to repeat — silence, honestly. */
	if (!ads->last_len) {
		*sampc = 0;
		return 0;
	}

	if (*sampc < ads->last_len)
		return ENOMEM;

	gain = ads->plc_count < 3 ? 230 : 128;
	for (i = 0; i < ads->last_len; i++) {
		int32_t v = ((int32_t)ads->last_good[i] * gain) >> 8;
		if (v > 32767) v = 32767;
		if (v < -32768) v = -32768;
		p[i] = (int16_t)v;
	}
	*sampc = ads->last_len;
	ads->plc_count++;
	return 0;
}

static int pcmu_encode(struct mdt_auenc_state *aes, bool *marker, uint8_t *buf,
		       size_t *len, int fmt, const void *sampv, size_t sampc)
{
	const int16_t *p = sampv;

	(void)aes;
	(void)marker;

	if (!buf || !len || !sampv)
		return EINVAL;

	if (*len < sampc)
		return ENOMEM;

	if (fmt != AUFMT_S16LE)
		return ENOTSUP;

	*len = sampc;

	while (sampc--)
		*buf++ = g711_pcm2ulaw(*p++);

	return 0;
}


static int pcmu_decode(struct mdt_audec_state *ads, int fmt, void *sampv,
		       size_t *sampc, bool marker,
		       const uint8_t *buf, size_t len)
{
	int16_t *p = sampv;

	(void)marker;

	if (!sampv || !sampc || !buf)
		return EINVAL;

	if (*sampc < len)
		return ENOMEM;

	if (fmt != AUFMT_S16LE)
		return ENOTSUP;

	*sampc = len;

	while (len--)
		*p++ = g711_ulaw2pcm(*buf++);

	/* v5.18 PLC: remember the good frame for concealment.  Cap at one
	 * 20 ms frame (160 samples); a longer packet only refreshes the
	 * newest 160. */
	if (ads && *sampc) {
		size_t n = *sampc > 160 ? 160 : *sampc;
		const int16_t *src = (const int16_t *)sampv + (*sampc - n);
		size_t i;
		for (i = 0; i < n; i++)
			ads->last_good[i] = src[i];
		ads->last_len = n;
		ads->plc_count = 0;
	}

	return 0;
}


static int pcma_encode(struct mdt_auenc_state *aes, bool *marker, uint8_t *buf,
		       size_t *len, int fmt, const void *sampv, size_t sampc)
{
	const int16_t *p = sampv;

	(void)aes;
	(void)marker;

	if (!buf || !len || !sampv)
		return EINVAL;

	if (*len < sampc)
		return ENOMEM;

	if (fmt != AUFMT_S16LE)
		return ENOTSUP;

	*len = sampc;

	while (sampc--)
		*buf++ = g711_pcm2alaw(*p++);

	return 0;
}


static int pcma_decode(struct mdt_audec_state *ads, int fmt, void *sampv,
		       size_t *sampc, bool marker,
		       const uint8_t *buf, size_t len)
{
	int16_t *p = sampv;

	(void)marker;

	if (!sampv || !sampc || !buf)
		return EINVAL;

	if (*sampc < len)
		return ENOMEM;

	if (fmt != AUFMT_S16LE)
		return ENOTSUP;

	*sampc = len;

	while (len--)
		*p++ = g711_alaw2pcm(*buf++);

	/* v5.18 PLC: same history update as pcmu_decode. */
	if (ads && *sampc) {
		size_t n = *sampc > 160 ? 160 : *sampc;
		const int16_t *src = (const int16_t *)sampv + (*sampc - n);
		size_t i;
		for (i = 0; i < n; i++)
			ads->last_good[i] = src[i];
		ads->last_len = n;
		ads->plc_count = 0;
	}

	return 0;
}


static struct mdt_aucodec pcmu = {
	.pt    = "0",
	.name  = "PCMU",
	.srate = 8000,
	.crate = 8000,
	.ch    = 1,
	.pch   = 1,
	.ench  = pcmu_encode,
	.decupdh = g711_decode_update,
	.dech  = pcmu_decode,
	.plch  = g711_plc,
};

static struct mdt_aucodec pcma = {
	.pt    = "8",
	.name  = "PCMA",
	.srate = 8000,
	.crate = 8000,
	.ch    = 1,
	.pch   = 1,
	.ench  = pcma_encode,
	.decupdh = g711_decode_update,
	.dech  = pcma_decode,
	.plch  = g711_plc,
};


int mdt_g711_init(void)
{
	mdt_aucodec_register(mdt_aucodecl(), &pcmu);
	mdt_aucodec_register(mdt_aucodecl(), &pcma);

	return 0;
}


void mdt_g711_close(void)
{
	mdt_aucodec_unregister(&pcma);
	mdt_aucodec_unregister(&pcmu);
}
