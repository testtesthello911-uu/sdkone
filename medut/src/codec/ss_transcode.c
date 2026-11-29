/**
 * @file ss_transcode.c
 *
 * In-engine transcode (v14, SoftDial v5.19) — G.711 <-> 48 kHz PCM.
 *
 * See ss_transcode.h.  The G.711 conversions are the classic Sun
 * algorithms (linear2ulaw / ulaw2linear / linear2alaw / alaw2linear):
 * segment search over seg_end, 0x84 bias for µ-law, 0x55 xor for
 * A-law.  The resampling is libre auresamp at the integer ratios
 * 6 (8k -> 48k) and 1/6 (48k -> 8k), the same FIR the RNNoise 8 kHz
 * path uses — no new DSP code, and the FIR state is per-object so
 * consecutive frames of one call resample continuously.
 *
 * Quality note: G.711 quantises to 8 bits, so a G.711 -> 48k -> G.711
 * round trip is lossy by construction (the second encode re-quantises
 * the FIR-smoothed signal).  The host test asserts correlation >= 0.85
 * on a sine + speech-shaped signal, which the FIR + quantiser clear
 * with margin; it is not a bit-exact loopback and must never be
 * asserted as one.
 */

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <re.h>
#include <rem.h>
#include "ss_transcode.h"

/* ── G.711 (Sun algorithms) ─────────────────────────────────────────────── */

static const int16_t seg_end[8] = {
	0xFF, 0x1FF, 0x3FF, 0x7FF, 0xFFF, 0x1FFF, 0x3FFF, 0x7FFF
};


static int seg_search(int val, const int16_t *table, int size)
{
	int i;

	for (i = 0; i < size; i++) {
		if (val <= table[i])
			return i;
	}
	return size;
}


static int16_t ulaw_decode(uint8_t u)
{
	int sign, exp, mant, sample;

	u = (uint8_t)~u;
	sign = u & 0x80;
	exp  = (u >> 4) & 0x07;
	mant = u & 0x0F;

	sample = ((mant << 3) + 0x84) << exp;
	sample -= 0x84;

	return (int16_t)(sign ? -sample : sample);
}


static uint8_t ulaw_encode(int16_t s)
{
	int pcm_val = s;
	int mask, seg, uval;

	if (pcm_val < 0) {
		pcm_val = 0x84 - pcm_val;
		mask = 0x7F;
	}
	else {
		pcm_val += 0x84;
		mask = 0xFF;
	}

	seg = seg_search(pcm_val, seg_end, 8);
	if (seg >= 8)
		return (uint8_t)(0x7F ^ mask);

	uval = (seg << 4) | ((pcm_val >> (seg + 3)) & 0x0F);
	return (uint8_t)(uval ^ mask);
}


static int16_t alaw_decode(uint8_t a)
{
	int t, seg;

	a ^= 0x55;
	t = (a & 0x0F) << 4;
	seg = ((unsigned)a & 0x70) >> 4;

	switch (seg) {
	case 0:
		t += 8;
		break;
	case 1:
		t += 0x108;
		break;
	default:
		t += 0x108;
		t <<= seg - 1;
		break;
	}

	return (int16_t)((a & 0x80) ? t : -t);
}


static uint8_t alaw_encode(int16_t s)
{
	int pcm_val = s;
	int mask, seg, aval;

	if (pcm_val >= 0) {
		mask = 0xD5;  /* sign (7th bit) = 1 */
	}
	else {
		mask = 0x55;  /* sign bit = 0 */
		pcm_val = -pcm_val - 8;
		if (pcm_val < 0)
			pcm_val = 0;
	}

	seg = seg_search(pcm_val, seg_end, 8);

	if (seg >= 8)  /* out of range, return maximum value */
		return (uint8_t)(0xD5 ^ mask);

	aval = seg << 4;
	if (seg < 2)
		aval |= (pcm_val >> 4) & 0x0F;
	else
		aval |= (pcm_val >> (seg + 3)) & 0x0F;

	return (uint8_t)(aval ^ mask);
}


/* ── Transcode object ───────────────────────────────────────────────────── */

struct medut_transcode {
	struct auresamp up;    /* 8 kHz -> 48 kHz */
	struct auresamp down;  /* 48 kHz -> 8 kHz */
	bool up_ok;
	bool down_ok;
};


int medut_transcode_create(struct medut_transcode **tpp)
{
	struct medut_transcode *t;

	if (!tpp)
		return EINVAL;

	t = mem_zalloc(sizeof(*t), NULL);
	if (!t)
		return ENOMEM;

	auresamp_init(&t->up);
	auresamp_init(&t->down);
	if (auresamp_setup(&t->up, 8000, 1, 48000, 1) == 0)
		t->up_ok = true;
	if (auresamp_setup(&t->down, 48000, 1, 8000, 1) == 0)
		t->down_ok = true;

	*tpp = t;
	return 0;
}


void medut_transcode_destroy(struct medut_transcode *t)
{
	mem_deref(t);
}


int medut_transcode_g711_to_pcm48(struct medut_transcode *t,
				  int16_t *pcm48, size_t *pcm48c,
				  const uint8_t *g711, size_t g711c,
				  int alaw)
{
	size_t nchunks, c, i;
	int16_t pcm8[80];
	int16_t up[480];

	if (!t || !t->up_ok || !pcm48 || !pcm48c || !g711 || g711c == 0 ||
	    g711c % 80 != 0)
		return EINVAL;

	nchunks = g711c / 80;
	if (*pcm48c < nchunks * 480)
		return ENOMEM;

	for (c = 0; c < nchunks; c++) {
		size_t upc = 480;

		for (i = 0; i < 80; i++) {
			pcm8[i] = alaw ? alaw_decode(g711[c * 80 + i])
				       : ulaw_decode(g711[c * 80 + i]);
		}

		if (auresamp(&t->up, up, &upc, pcm8, 80) != 0 ||
		    upc != 480)
			return EIO;

		memcpy(pcm48 + c * 480, up, sizeof(up));
	}

	*pcm48c = nchunks * 480;
	return 0;
}


int medut_transcode_pcm48_to_g711(struct medut_transcode *t,
				  uint8_t *g711, size_t *g711c,
				  const int16_t *pcm48, size_t pcm48c,
				  int alaw)
{
	size_t nchunks, c, i;

	if (!t || !t->down_ok || !g711 || !g711c || !pcm48 || pcm48c == 0 ||
	    pcm48c % 480 != 0)
		return EINVAL;

	nchunks = pcm48c / 480;
	if (*g711c < nchunks * 80)
		return ENOMEM;

	for (c = 0; c < nchunks; c++) {
		/* Downsampling FIR-filters in place at the INPUT length
		 * first (resamp.c): the scratch buffer must hold 480
		 * samples, not the 80 the decimation produces.  Passing
		 * 80 returns ENOMEM — and the v5.18 RNNoise 8k path had
		 * exactly this bug (it silently skipped every frame). */
		int16_t tmp[480];
		size_t dnc = 480;

		if (auresamp(&t->down, tmp, &dnc, pcm48 + c * 480, 480) != 0 ||
		    dnc != 80)
			return EIO;

		for (i = 0; i < 80; i++) {
			g711[c * 80 + i] = alaw ? alaw_encode(tmp[i])
						: ulaw_encode(tmp[i]);
		}
	}

	*g711c = nchunks * 80;
	return 0;
}


int medut_transcode_pcm8_to_pcm48(struct medut_transcode *t,
				 int16_t *pcm48, size_t *pcm48c,
				 const int16_t *pcm8, size_t pcm8c)
{
	size_t nchunks, c;

	if (!t || !t->up_ok || !pcm48 || !pcm48c || !pcm8 || pcm8c == 0 ||
	    pcm8c % 80 != 0)
		return EINVAL;

	nchunks = pcm8c / 80;
	if (*pcm48c < nchunks * 480)
		return ENOMEM;

	for (c = 0; c < nchunks; c++) {
		size_t upc = 480;

		if (auresamp(&t->up, pcm48 + c * 480, &upc,
			     pcm8 + c * 80, 80) != 0 || upc != 480)
			return EIO;
	}

	*pcm48c = nchunks * 480;
	return 0;
}


int medut_transcode_pcm48_to_pcm8(struct medut_transcode *t,
				 int16_t *pcm8, size_t *pcm8c,
				 const int16_t *pcm48, size_t pcm48c)
{
	size_t nchunks, c;

	if (!t || !t->down_ok || !pcm8 || !pcm8c || !pcm48 || pcm48c == 0 ||
	    pcm48c % 480 != 0)
		return EINVAL;

	nchunks = pcm48c / 480;
	if (*pcm8c < nchunks * 80)
		return ENOMEM;

	for (c = 0; c < nchunks; c++) {
		/* Same scratch rule as pcm48_to_g711: the FIR filters
		 * in place at the INPUT length first, so the scratch
		 * must hold 480 samples, not the 80 the decimation
		 * produces. */
		int16_t tmp[480];
		size_t dnc = 480;

		if (auresamp(&t->down, tmp, &dnc, pcm48 + c * 480, 480) != 0 ||
		    dnc != 80)
			return EIO;

		memcpy(pcm8 + c * 80, tmp, sizeof(int16_t) * 80);
	}

	*pcm8c = nchunks * 80;
	return 0;
}
