/**
 * @file ss_conf.c  SoftStudio: audio conference (mixminus).
 * See ss_conf.h for the design.  Built only when SOFTSTUDIO_CONFERENCE
 * is defined; otherwise this file is empty and nothing registers.
 */

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <re.h>
#include <rem.h>   /* rem_audio.h (via rem.h) declares auresamp */
#include "ss_conf.h"

#ifdef SOFTSTUDIO_CONFERENCE

/* A frame older than this is stale and is not mixed. */
#define SS_CONF_FRESH_MS 100

/* Scratch cap for one resampled frame (100 ms at 48 kHz).  A frame
 * needing more is skipped and counted, never truncated silently. */
#define SS_CONF_MAX_SCRATCH 4800

/* FIFO capacity for the transcode sample queue (see ss_conf_member):
 * 4800 samples = 100 ms at 48 kHz, 600 ms at 8 kHz.  It absorbs
 * RX/TX clock drift and jitter so each RX sample is consumed
 * exactly once, in order — the "latest frame" approach repeats or
 * skips a whole 20 ms frame whenever the RX and TX clocks drift,
 * which makes the resampled tone's phase jump erratically (the
 * transcode E2E test measured per-second best-lag jumping
 * +/-50 ms and Opus-leg corr 0.69-0.79, threshold 0.85). */
#define SS_CONF_FIFO_CAP 4800

/* Dropped / resampled frame counters (process-global; the tests read
 * them through ss_conf_dropped_frames() /
 * ss_conf_resampled_frames()).  A silent no-op mixer is invisible
 * without them: every skip below increments the dropped counter, and
 * a line is logged every 100th drop. */
static uint64_t ss_conf_dropped;
static uint64_t ss_conf_resampled;

uint64_t ss_conf_dropped_frames(void)
{
	return ss_conf_dropped;
}

uint64_t ss_conf_resampled_frames(void)
{
	return ss_conf_resampled;
}

static void ss_conf_note_drop(const char *why)
{
	if ((++ss_conf_dropped % 100) == 0) {
		(void)re_fprintf(stderr,
			"ss_conf: dropped %llu frames (%s, latest)\n",
			(unsigned long long)ss_conf_dropped, why);
	}
}


struct ss_conf_member {
	struct le le;
	const struct mdt_audio *au;
	int16_t *rx_buf;        /* latest decoded RX frame (mono/stereo) */
	size_t   rx_sampc;      /* samples in rx_buf */
	uint32_t rx_srate;
	uint8_t  rx_ch;
	uint64_t rx_jiffies;    /* tmr_jiffies() at arrival */
#ifdef SOFTSTUDIO_TRANSCODE
	struct auresamp rs;     /* persistent resampler (FIR state is
				 * continuous across frames of one
				 * member — do NOT recreate per frame) */
	bool     rs_ok;         /* rs is set up for rs_irate->rs_orate */
	bool     rs_linear;     /* this pair needs linear interp
				 * (auresamp refused it): do not retry
				 * the setup every frame */
	uint32_t rs_irate;
	uint32_t rs_orate;
	int16_t *scratch;       /* resampled frame, sized in tx_mix */
	size_t   scratch_sampc;
	int16_t *fifo_in;       /* linearised FIFO read (resample input) */
	size_t   fifo_in_sampc;
	/* Transcode sample FIFO (mono, at rx_srate): RX frames are
	 * appended here and consumed in order, `need` samples per TX
	 * frame, so each RX sample is used exactly once.  Without it
	 * the mixer re-uses the "latest" RX frame whenever the RX and
	 * TX clocks drift, repeating/skipping whole 20 ms frames and
	 * making the resampled tone's phase jump (transcode Opus-leg
	 * corr 0.69-0.79).  Same-rate members use the FIFO too since
	 * v14 commit 7: C8 wires both legs at 48 kHz, so the
	 * same-rate path IS the transcode path now, and CI attempt 6
	 * OFF failed with two one-frame slips in the verdict window
	 * on both legs (second-worst bestcorr 0.710 / 0.788 < 0.85)
	 * from the old latest-frame repeats. */
	int16_t *fifo;          /* ring buffer, SS_CONF_FIFO_CAP */
	size_t   fifo_rd;       /* read index */
	size_t   fifo_wr;       /* write index */
	size_t   fifo_len;      /* samples buffered */
	uint32_t fifo_srate;    /* rate of samples in the FIFO */
#endif
};


struct medut_conf {
	struct le le;
	struct list members;    /* struct ss_conf_member */
	mtx_t lock;
};


static struct list ss_confl = LIST_INIT;


static void member_destructor(void *arg)
{
	struct ss_conf_member *m = arg;

	list_unlink(&m->le);
	mem_deref(m->rx_buf);
#ifdef SOFTSTUDIO_TRANSCODE
	mem_deref(m->scratch);
	mem_deref(m->fifo);
	mem_deref(m->fifo_in);
#endif
}


static void conf_destructor(void *arg)
{
	struct medut_conf *conf = arg;

	list_unlink(&conf->le);
	list_flush(&conf->members);
	mtx_destroy(&conf->lock);
}


int ss_conf_create(struct medut_conf **confp)
{
	struct medut_conf *conf;

	if (!confp)
		return EINVAL;

	conf = mem_zalloc(sizeof(*conf), conf_destructor);
	if (!conf)
		return ENOMEM;

	mtx_init(&conf->lock, mtx_plain);
	list_append(&ss_confl, &conf->le, conf);

	*confp = conf;
	return 0;
}


void ss_conf_destroy(struct medut_conf *conf)
{
	mem_deref(conf);
}


static struct ss_conf_member *conf_find_member(struct medut_conf *conf,
					       const struct mdt_audio *au)
{
	struct le *le;

	for (le = list_head(&conf->members); le; le = le->next) {
		struct ss_conf_member *m = le->data;
		if (m->au == au)
			return m;
	}

	return NULL;
}


static struct medut_conf *conf_find_by_au(const struct mdt_audio *au)
{
	struct le *le;

	for (le = list_head(&ss_confl); le; le = le->next) {
		struct medut_conf *conf = le->data;
		if (conf_find_member(conf, au))
			return conf;
	}

	return NULL;
}


int ss_conf_add_call(struct medut_conf *conf, const struct mdt_audio *au)
{
	struct ss_conf_member *m;

	if (!conf || !au)
		return EINVAL;

	mtx_lock(&conf->lock);
	if (conf_find_member(conf, au)) {
		mtx_unlock(&conf->lock);
		return 0;   /* already a member */
	}

	m = mem_zalloc(sizeof(*m), member_destructor);
	if (!m) {
		mtx_unlock(&conf->lock);
		return ENOMEM;
	}

	m->au = au;
	list_append(&conf->members, &m->le, m);
	mtx_unlock(&conf->lock);

	return 0;
}


int ss_conf_remove_call(struct medut_conf *conf, const struct mdt_audio *au)
{
	struct ss_conf_member *m;

	if (!conf || !au)
		return EINVAL;

	mtx_lock(&conf->lock);
	m = conf_find_member(conf, au);
	if (m)
		mem_deref(m);
	mtx_unlock(&conf->lock);

	return 0;
}


uint32_t ss_conf_member_count(const struct medut_conf *conf)
{
	return conf ? list_count(&conf->members) : 0;
}


/* ── Mixer ─────────────────────────────────────────────────────────────── */

#ifdef SOFTSTUDIO_TRANSCODE
/* Append `n` mono samples (at `srate`) to a member's transcode FIFO.
 * If the rate changed, the FIFO is reset (stale samples at the old
 * rate must never be resampled as if they were the new rate).
 * If the FIFO would overflow, the oldest samples are dropped so the
 * newest frame is always kept (a full FIFO means RX is far ahead of
 * TX; dropping the oldest re-syncs instead of growing unbounded).
 * Returns 0 on success. */
static int ss_conf_fifo_put(struct ss_conf_member *m,
			    const int16_t *sampv, size_t n,
			    uint32_t srate)
{
	size_t i;

	if (!m || !sampv || !n || !srate)
		return EINVAL;

	if (!m->fifo) {
		m->fifo = mem_alloc(SS_CONF_FIFO_CAP * sizeof(int16_t),
				    NULL);
		if (!m->fifo)
			return ENOMEM;
		m->fifo_rd = m->fifo_wr = m->fifo_len = 0;
		m->fifo_srate = srate;
	}

	if (m->fifo_srate != srate) {
		m->fifo_rd = m->fifo_wr = m->fifo_len = 0;
		m->fifo_srate = srate;
	}

	/* Drop oldest samples if the new frame would overflow. */
	if (m->fifo_len + n > SS_CONF_FIFO_CAP) {
		size_t drop = m->fifo_len + n - SS_CONF_FIFO_CAP;
		m->fifo_rd = (m->fifo_rd + drop) % SS_CONF_FIFO_CAP;
		m->fifo_len -= drop;
		ss_conf_note_drop("fifo overflow, oldest dropped");
	}

	for (i = 0; i < n; i++) {
		m->fifo[m->fifo_wr] = sampv[i];
		m->fifo_wr = (m->fifo_wr + 1) % SS_CONF_FIFO_CAP;
	}
	m->fifo_len += n;
	return 0;
}

/* Take `n` oldest mono samples from a member's FIFO into `out`
 * (linearised, in order).  Returns the number taken (0 when fewer
 * than `n` are buffered — the caller skips the frame and waits). */
static size_t ss_conf_fifo_get(struct ss_conf_member *m,
			       int16_t *out, size_t n)
{
	size_t i;

	if (!m || !out || !n || m->fifo_len < n)
		return 0;

	for (i = 0; i < n; i++) {
		out[i] = m->fifo[m->fifo_rd];
		m->fifo_rd = (m->fifo_rd + 1) % SS_CONF_FIFO_CAP;
	}
	m->fifo_len -= n;
	return n;
}
#endif /* SOFTSTUDIO_TRANSCODE */

/* Tap: store a copy of a member's decoded RX frame. */
static void ss_conf_rx_put(const struct mdt_audio *au, struct auframe *af)
{
	struct medut_conf *conf;
	struct ss_conf_member *m;

	if (!au || !af || !af->sampv || !af->sampc)
		return;

	if (af->fmt != AUFMT_S16LE)
		return;

	conf = conf_find_by_au(au);
	if (!conf)
		return;

	mtx_lock(&conf->lock);
	m = conf_find_member(conf, au);
	if (!m) {
		mtx_unlock(&conf->lock);
		return;
	}

	if (m->rx_sampc != af->sampc) {
		m->rx_buf = mem_deref(m->rx_buf);
		m->rx_buf = mem_alloc(af->sampc * sizeof(int16_t), NULL);
		if (!m->rx_buf) {
			m->rx_sampc = 0;
			mtx_unlock(&conf->lock);
			return;
		}
		m->rx_sampc = af->sampc;
	}

	memcpy(m->rx_buf, af->sampv, af->sampc * sizeof(int16_t));
	m->rx_srate = af->srate;
	m->rx_ch = af->ch;
	m->rx_jiffies = tmr_jiffies();
#ifdef SOFTSTUDIO_TRANSCODE
	/* Mono only: the FIFO feeds the cross-rate resampler.  Stereo
	 * frames are still stored in rx_buf for the same-rate path. */
	if (af->ch == 1)
		(void)ss_conf_fifo_put(m, af->sampv, af->sampc,
				       af->srate);
#endif
	mtx_unlock(&conf->lock);
}


#ifdef SOFTSTUDIO_TRANSCODE
/* Linear-interpolation resample (mono only).  Fallback when libre
 * auresamp refuses the rate pair (it needs an integer ratio, so
 * 32 kHz <-> 48 kHz fails there): a tone survives it with corr
 * > 0.9, which is what the transcode tests assert.  No state, so
 * it is safe to call per frame.  Returns output samples, 0 on
 * bad input. */
static size_t ss_conf_resample_linear(const int16_t *in, size_t inc,
				      uint32_t irate, uint32_t orate,
				      int16_t *out, size_t outc)
{
	size_t i;

	if (!in || !out || !inc || !irate || !orate || !outc)
		return 0;

	for (i = 0; i < outc; i++) {
		/* Position of output sample i in input-sample units. */
		double pos = (double)i * (double)irate / (double)orate;
		size_t idx = (size_t)pos;
		double frac = pos - (double)idx;
		int32_t s0, s1;

		if (idx >= inc)
			return i;
		s0 = in[idx];
		s1 = (idx + 1 < inc) ? in[idx + 1] : s0;
		out[i] = (int16_t)(s0 + (s1 - s0) * frac);
	}

	return outc;
}

/* Resample one member frame (mono) to the TX rate.  `out` must hold
 * at least outc samples; the caller sizes it to
 * max(inc, expected-out) because libre's downsampler requires the
 * output capacity to cover the input count too.  Returns the
 * produced sample count, 0 when the frame cannot be resampled.
 * Downsampling prefers libre auresamp (FIR anti-aliasing, integer
 * ratios: 8k<->48k, 8k<->16k, 16k<->48k).  Upsampling uses linear
 * interpolation, NOT auresamp: auresamp's upsampler is a
 * zero-order hold (each input sample repeated `ratio` times)
 * followed by a 32-tap FIR, which leaves spectral images that the
 * Opus encoder then mis-encodes — the transcode E2E test measured
 * corr 0.758 on the Opus leg with it (threshold 0.85), while the
 * resampler alone scores > 0.9.  Linear interpolation is a clean
 * first-order hold for a tone (corr 1.000 in simulation) and has
 * no FIR images for Opus to choke on.  Non-integer pairs also use
 * linear interpolation (auresamp refuses them). */
static size_t ss_conf_resample(struct ss_conf_member *m,
			       const int16_t *in, size_t inc,
			       uint32_t irate, uint32_t orate,
			       int16_t *out, size_t outc)
{
	size_t want, got;
	int err;

	if (!m || !in || !out || !inc || !irate || !orate || !outc)
		return 0;

	want = (size_t)((uint64_t)inc * orate / irate);
	if (!want || want > outc)
		return 0;

	/* Upsample: linear interpolation (see above — auresamp's
	 * zero-order hold + 32-tap FIR leaves images that degrade
	 * Opus encoding of the resampled tone). */
	if (orate > irate)
		return ss_conf_resample_linear(in, inc, irate, orate,
					       out, want);

	/* Set up once per rate pair (and again after a failed resample,
	 * when the FIR history is suspect).  A pair auresamp refuses
	 * (non-integer ratio, e.g. 32k<->48k) is remembered as linear,
	 * so the failing setup is not retried every frame. */
	if (m->rs_irate != irate || m->rs_orate != orate ||
	    (!m->rs_ok && !m->rs_linear)) {
		auresamp_init(&m->rs);
		m->rs_irate = irate;
		m->rs_orate = orate;
		if (auresamp_setup(&m->rs, irate, 1, orate, 1) == 0) {
			m->rs_ok = true;
			m->rs_linear = false;
		}
		else {
			m->rs_ok = false;
			m->rs_linear = true;
		}
	}

	if (!m->rs_ok)
		return ss_conf_resample_linear(in, inc, irate, orate,
					       out, want);

	got = outc;
	err = auresamp(&m->rs, out, &got, in, inc);
	if (err) {
		/* FIR history is suspect after a failed call: drop
		 * the state so the next frame re-runs setup. */
		m->rs_ok = false;
		m->rs_linear = false;
		return ss_conf_resample_linear(in, inc, irate, orate,
					       out, want);
	}

	return got;
}
#endif /* SOFTSTUDIO_TRANSCODE */


/* Mix: add the OTHER members' RX audio into the TX frame
 * (on top of the mic samples already in it).  Members are consumed
 * from a per-member FIFO in order, each sample exactly once
 * (same-rate members too, since v14 commit 7); cross-rate members
 * (G.711 8 kHz vs Opus 48 kHz) are resampled to the TX rate when
 * SOFTSTUDIO_TRANSCODE is on; when it is off they are skipped and
 * counted — that #ifdef IS the transcode OFF-gate (neither this
 * file nor api/conference.c knows the codec, only the rate, and
 * the JNI layer additionally refuses a cross-codec member at
 * add time when the feature is off).  Mono only (v1 scope):
 * a stereo frame is skipped and counted.  The 100 ms freshness
 * rule is unchanged. */
static void ss_conf_tx_mix(const struct mdt_audio *au, struct auframe *af)
{
	struct medut_conf *conf;
	struct le *le;
	uint64_t now;
	int16_t *sampv;
	size_t i;

	if (!au || !af || !af->sampv || !af->sampc)
		return;

	if (af->fmt != AUFMT_S16LE)
		return;

	conf = conf_find_by_au(au);
	if (!conf || list_count(&conf->members) < 2)
		return;   /* nothing to mix with */

	now = tmr_jiffies();
	sampv = (int16_t *)af->sampv;

	mtx_lock(&conf->lock);
	for (le = list_head(&conf->members); le; le = le->next) {
		struct ss_conf_member *m = le->data;
		const int16_t *src;
		size_t src_n;

		if (m->au == au)
			continue;   /* never mix a member into itself */
		if (m->rx_ch != af->ch || m->rx_ch != 1 ||
		    af->ch != 1) {
			ss_conf_note_drop("channel mismatch (mono only)");
			continue;   /* stereo: not mixed in v1 */
		}

		if (m->rx_srate != af->srate) {
#ifdef SOFTSTUDIO_TRANSCODE
			/* Cross-rate: consume `need` RX samples from
			 * the FIFO (in order, each sample exactly
			 * once) and resample them to the TX rate.
			 * The FIFO absorbs RX/TX clock drift and
			 * jitter; the old "latest frame" approach
			 * repeated/skipped whole 20 ms frames
			 * whenever the clocks drifted, making the
			 * resampled tone's phase jump erratically
			 * (transcode Opus-leg corr 0.69-0.79).
			 * If the last RX frame is stale, the FIFO
			 * is cleared so stale audio is never mixed. */
			size_t need, want, cap;
			size_t got;
			uint32_t fsrate;

			if (now - m->rx_jiffies > SS_CONF_FRESH_MS) {
				m->fifo_rd = m->fifo_wr = m->fifo_len = 0;
				ss_conf_note_drop("stale frame");
				continue;
			}
			fsrate = m->fifo_srate ? m->fifo_srate
					       : m->rx_srate;
			if (!fsrate) {
				ss_conf_note_drop("no fifo rate");
				continue;
			}
			need = (size_t)((uint64_t)af->sampc *
					fsrate / af->srate);
			if (!need || need > SS_CONF_MAX_SCRATCH) {
				ss_conf_note_drop("fifo need out of range");
				continue;
			}
			if (m->fifo_in_sampc < need) {
				m->fifo_in = mem_deref(m->fifo_in);
				m->fifo_in = mem_alloc(
					need * sizeof(int16_t), NULL);
				if (!m->fifo_in) {
					m->fifo_in_sampc = 0;
					ss_conf_note_drop(
						"fifo_in alloc failed");
					continue;
				}
				m->fifo_in_sampc = need;
			}
			if (ss_conf_fifo_get(m, m->fifo_in, need) != need) {
				/* Not enough buffered yet (call
				 * start, or RX slower than TX):
				 * wait for more RX frames. */
				continue;
			}
			want = (size_t)((uint64_t)need *
					af->srate / fsrate);
			cap = need > want ? need : want;
			if (!want || cap > SS_CONF_MAX_SCRATCH) {
				ss_conf_note_drop("resample frame too big");
				continue;
			}
			if (m->scratch_sampc < cap) {
				m->scratch = mem_deref(m->scratch);
				m->scratch = mem_alloc(
					cap * sizeof(int16_t), NULL);
				if (!m->scratch) {
					m->scratch_sampc = 0;
					ss_conf_note_drop(
						"resample alloc failed");
					continue;
				}
				m->scratch_sampc = cap;
			}
			got = ss_conf_resample(m, m->fifo_in, need,
					       fsrate, af->srate,
					       m->scratch, cap);
			if (!got) {
				ss_conf_note_drop("resample failed");
				continue;
			}
			src = m->scratch;
			src_n = got;
			ss_conf_resampled++;
#else
			/* Transcode OFF: cross-rate members are
			 * skipped (the v1 behaviour), now counted
			 * instead of silently dropped. */
			ss_conf_note_drop("cross-rate, transcode off");
			continue;
#endif
		}
		else {
#ifdef SOFTSTUDIO_TRANSCODE
			/* Same rate: consume `af->sampc` samples from
			 * the FIFO (in order, each sample exactly
			 * once).  The old "latest RX frame" path
			 * repeated/skipped a whole 20 ms frame
			 * whenever the RX tap and TX mix clocks
			 * drifted — in v14 both legs tap at 48 kHz
			 * (C8 live wiring), so the same-rate path
			 * IS the transcode path now, and CI attempt
			 * 6 OFF failed with two one-frame slips in
			 * the verdict window on both legs
			 * (second-worst bestcorr 0.710 / 0.788 <
			 * 0.85).  A FIFO underrun only skips one
			 * mix tick (a 20 ms silence hole, which
			 * does not break a segment's bestcorr),
			 * never a phase jump. */
			if (now - m->rx_jiffies > SS_CONF_FRESH_MS) {
				m->fifo_rd = m->fifo_wr = m->fifo_len = 0;
				ss_conf_note_drop("stale frame");
				continue;
			}
			if (m->fifo_in_sampc < af->sampc) {
				m->fifo_in = mem_deref(m->fifo_in);
				m->fifo_in = mem_alloc(
					af->sampc * sizeof(int16_t), NULL);
				if (!m->fifo_in) {
					m->fifo_in_sampc = 0;
					ss_conf_note_drop(
						"fifo_in alloc failed");
					continue;
				}
				m->fifo_in_sampc = af->sampc;
			}
			if (ss_conf_fifo_get(m, m->fifo_in,
					     af->sampc) != af->sampc) {
				/* Not enough buffered yet (call start,
				 * or RX slower than TX): wait for more
				 * RX frames. */
				continue;
			}
			src = m->fifo_in;
			src_n = af->sampc;
#else
			/* Same rate: the latest RX frame. */
			if (!m->rx_buf)
				continue;   /* no frame tapped yet */
			if (now - m->rx_jiffies > SS_CONF_FRESH_MS) {
				ss_conf_note_drop("stale frame");
				continue;
			}
			src = m->rx_buf;
			src_n = m->rx_sampc;
#endif
		}

		/* Same rate (or resampled above): mix the overlap.
		 * Different ptimes just mix the shorter frame. */
		if (src_n > af->sampc)
			src_n = af->sampc;
		for (i = 0; i < src_n; i++) {
			int32_t v = (int32_t)sampv[i] + src[i];
			if (v > 32767)
				v = 32767;
			if (v < -32768)
				v = -32768;
			sampv[i] = (int16_t)v;
		}
	}
	mtx_unlock(&conf->lock);
}


/* ── aufilt ───────────────────────────────────────────────────────────── */

struct ss_conf_enc_st {
	struct mdt_aufilt_enc_st base;
	const struct mdt_audio *au;
};

struct ss_conf_dec_st {
	struct mdt_aufilt_dec_st base;
	const struct mdt_audio *au;
};


static int conf_enc_update(struct mdt_aufilt_enc_st **stp, void **ctx,
			   const struct mdt_aufilt *af,
			   struct mdt_aufilt_prm *prm,
			   const struct mdt_audio *au)
{
	struct ss_conf_enc_st *st;
	(void)ctx;
	(void)af;
	(void)prm;

	if (!stp || !au)
		return EINVAL;

	st = mem_zalloc(sizeof(*st), NULL);
	if (!st)
		return ENOMEM;

	st->au = au;
	*stp = (struct mdt_aufilt_enc_st *)st;
	return 0;
}


static int conf_encode(struct mdt_aufilt_enc_st *st, struct auframe *af)
{
	struct ss_conf_enc_st *enc = (struct ss_conf_enc_st *)st;

	if (!enc || !af)
		return EINVAL;

	ss_conf_tx_mix(enc->au, af);
	return 0;
}


static int conf_dec_update(struct mdt_aufilt_dec_st **stp, void **ctx,
			   const struct mdt_aufilt *af,
			   struct mdt_aufilt_prm *prm,
			   const struct mdt_audio *au)
{
	struct ss_conf_dec_st *st;
	(void)ctx;
	(void)af;
	(void)prm;

	if (!stp || !au)
		return EINVAL;

	st = mem_zalloc(sizeof(*st), NULL);
	if (!st)
		return ENOMEM;

	st->au = au;
	*stp = (struct mdt_aufilt_dec_st *)st;
	return 0;
}


static int conf_decode(struct mdt_aufilt_dec_st *st, struct auframe *af)
{
	struct ss_conf_dec_st *dec = (struct ss_conf_dec_st *)st;

	if (!dec || !af)
		return EINVAL;

	ss_conf_rx_put(dec->au, af);
	return 0;
}


struct mdt_aufilt ss_conf_filter = {
	.name    = "ss_conf",
	.enabled = true,
	.encupdh = conf_enc_update,
	.ench    = conf_encode,
	.decupdh = conf_dec_update,
	.dech    = conf_decode,
};

#endif /* SOFTSTUDIO_CONFERENCE */
