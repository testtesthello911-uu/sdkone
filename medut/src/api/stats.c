/**
 * @file stats.c  RTCP stats polling timer + MOS calculation
 *
 * A tmr fires on re_main every cfg->stats_interval_ms. For each active call
 * it reads RTCP stats from the audio stream and posts MEDUT_EV_MEDIA_STATS.
 *
 * ── Loss rates are windowed, not cumulative ──────────────────────────────
 * RTCP carries lifetime cumulative counters (RFC 3550 A.3), the same
 * convention as WebRTC getStats() and PJSIP, both of which expect the
 * application to difference consecutive samples to obtain a rate.  We do
 * that differencing here: packets_lost/packets_lost_rx stay cumulative (they
 * are counters and documented as such), while loss_pct/loss_pct_rx are
 * rates.  Feeding a lifetime average into the E-model would let one early
 * burst depress MOS for the rest of the call with no way to recover.
 *
 * Both rates are over the peer's RTCP report interval, not the poll window
 * (stats_loss.h): the stream refreshes its rtcp_stats snapshot only when an
 * RTCP packet arrives — every 5 s on Asterisk against a 2 s poll — so a
 * poll-window rate read 0% on most ticks and the MOS swung between its
 * ceiling and the truth.  The jitter-buffer discard rate is read live and
 * stays on the poll window.
 *
 * ── E-model (ITU-T G.107 narrowband, G.107.1 wideband) ───────────────────
 *   Ie-eff = Ie + (95-Ie)·Ppl/(Ppl+Bpl)      per-codec, ITU-T G.113
 *   R-LQ   = Ro - Ie-eff                     listening quality: no delay term
 *   Id     = 0.024·Ta + 0.11·(Ta-177.3)·[Ta>177.3]
 *   R-CQ   = R-LQ - Id                       conversational: delay included
 *   MOS    = 1 + 0.035·R' + 7e-6·R'·(R'-60)·(100-R'),  R' = R·100/Rmax
 *
 * MOS-LQ excludes delay by definition — it scores the received signal alone.
 * MOS-CQ is the one that carries Id.  Ta is a real one-way delay estimate:
 * network one-way (RTT/2) plus the jitter buffer depth actually in use.
 *
 * Ro/Rmax are 93.2/100 narrowband and 129/129 wideband.  The wideband
 * normalisation is checked against ITU's own reference calculator, which
 * reports R=128.8 -> MOS-CQE-wb=4.50.
 *
 * Ppl is *effective* loss — network loss plus packets the jitter buffer
 * threw away (late/overflow/flush).  A packet discarded by the buffer is as
 * gone as one lost in the network, and omitting it is the single largest
 * source of MOS over-estimation in a jittery call.  This only applies to the
 * RX direction: the peer's jitter buffer is not observable from here.
 *
 * Simplified MOS (Telchemy/Cisco standard form):
 *   MOS-LQ = 4.5 - 0.09·loss_pct - 0.0009·jitter_ms
 *   MOS-CQ = MOS-LQ - 0.0005·RTT     (= 0.001 per ms of one-way delay)
 */

#include <math.h>
#include "bsdk.h"

/* ── MOS calculations ───────────────────────────────────────────────────── */

/** Audio bandwidth class — selects the narrowband or wideband R scale. */
typedef enum {
	BSDK_BW_NARROW,   /**< ITU-T G.107:   Ro = 93.2, R in [0,100] */
	BSDK_BW_WIDE      /**< ITU-T G.107.1: Ro = 129,  R in [0,129] */
} bsdk_bw_class_t;

/* ITU-T G.113 Appendix I codec parameters: Ie (baseline impairment at 0 loss)
 * and Bpl (packet-loss robustness factor). */
typedef struct {
	float           ie;
	float           bpl;
	bsdk_bw_class_t bw;
} codec_params_t;

static codec_params_t codec_emodel_params(const char *name, uint32_t srate,
                                          uint32_t bitrate_kbps)
{
	/* G.711 is the narrowband reference codec: Ie = 0 by definition. */
	if (!name)
		return (codec_params_t){0.f, 4.3f, BSDK_BW_NARROW};
	if (!str_casecmp(name, "PCMU") || !str_casecmp(name, "PCMA"))
		return (codec_params_t){0.f, 4.3f, BSDK_BW_NARROW};
	if (!str_casecmp(name, "G729"))
		return (codec_params_t){11.f, 19.0f, BSDK_BW_NARROW};
	if (!str_casecmp(name, "G723"))
		return (codec_params_t){15.f, 16.0f, BSDK_BW_NARROW};

	/* G.722 is the *wideband* reference codec, exactly as G.711 is the
	 * narrowband one: Ie,wb = 0 on the G.107.1 scale.  Scoring it as a
	 * narrowband codec with an invented Ie penalty (as this used to) both
	 * penalises it for nothing and caps it at the narrowband ceiling. */
	if (!str_casecmp(name, "G722"))
		return (codec_params_t){0.f, 4.3f, BSDK_BW_WIDE};

	if (!str_casecmp(name, "opus")) {
		/* Opus Ie/Bpl are approximations from the published instrumental
		 * derivations (Voznak et al.); ITU-T G.113 does not tabulate
		 * Opus.  Treat as indicative, not normative. */
		bsdk_bw_class_t bw = (srate >= 16000) ? BSDK_BW_WIDE
		                                      : BSDK_BW_NARROW;
		/* 0 = Opus picks its own rate (~50 kbps mono): full rate. */
		if (bitrate_kbps && bitrate_kbps <= 8)
			return (codec_params_t){14.f, 12.0f, bw};
		if (bitrate_kbps && bitrate_kbps <= 12)
			return (codec_params_t){11.f, 14.0f, bw};
		return (codec_params_t){7.f, 14.0f, bw};
	}

	return (codec_params_t){0.f, 4.3f, (srate >= 16000) ? BSDK_BW_WIDE
	                                                    : BSDK_BW_NARROW};
}

/** Listening- and conversational-quality scores from one sample. */
typedef struct {
	float lq;   /**< MOS-LQ (1.0 .. 4.5) */
	float cq;   /**< MOS-CQ (1.0 .. 4.5) */
	float q;    /**< quantity to average over the session (see stats_q_sum) */
} mos_pair_t;

/* Convert an R factor to MOS.  The G.107 polynomial is defined on a 0..100
 * scale, so the wideband R (0..129) is normalised onto it first. */
static float r_to_mos(float R, bsdk_bw_class_t bw)
{
	float rmax = (bw == BSDK_BW_WIDE) ? 129.f : 100.f;
	float r    = R * 100.f / rmax;

	if (r <= 0.f)   return 1.0f;
	if (r >= 100.f) return 4.5f;

	return 1.0f + 0.035f * r + 7e-6f * r * (r - 60.f) * (100.f - r);
}

/**
 * E-model score.
 *
 * @param loss_pct  effective loss % over the poll window (network +, for the
 *                  RX direction, jitter buffer discards)
 * @param jb_ms     jitter buffer depth in ms on the path being scored
 * @param rtt_ms    round-trip time in ms
 */
static mos_pair_t mos_emodel(float loss_pct, float jb_ms, float rtt_ms,
                             codec_params_t cp)
{
	float Ro = (cp.bw == BSDK_BW_WIDE) ? 129.f : 93.2f;
	mos_pair_t out;

	/* ITU-T G.107: Ie-eff = Ie + (95-Ie) * Ppl / (Ppl + Bpl) */
	float Ie_eff = cp.ie
	             + (95.f - cp.ie) * loss_pct / (loss_pct + cp.bpl);

	/* Listening quality carries no delay impairment. */
	float R_lq = Ro - Ie_eff;

	/* Conversational quality adds Id from the one-way delay Ta. */
	float Ta = rtt_ms * 0.5f + jb_ms;
	float Id = 0.024f * Ta
	         + 0.11f * (Ta - 177.3f) * (Ta > 177.3f ? 1.f : 0.f);
	if (Id < 0.f)
		Id = 0.f;

	out.lq = r_to_mos(R_lq, cp.bw);
	out.cq = r_to_mos(R_lq - Id, cp.bw);
	out.q  = R_lq;   /* average in the R domain — MOS is non-linear in R */
	return out;
}

static mos_pair_t mos_simplified(float loss_pct, float jitter_ms, float rtt_ms)
{
	/* Telchemy/Cisco simplified VoIP MOS:
	 *   -0.09   per 1% packet loss
	 *   -0.0009 per ms jitter
	 *   -0.0005 per ms RTT  (= -0.001 per ms one-way delay, RTT/2)
	 * The RTT term is a delay impairment, so it belongs to CQ only. */
	mos_pair_t out;
	float lq = 4.5f - 0.09f * loss_pct - 0.0009f * jitter_ms;
	float cq = lq - 0.0005f * rtt_ms;

	if (lq < 1.0f) lq = 1.0f;
	if (lq > 4.5f) lq = 4.5f;
	if (cq < 1.0f) cq = 1.0f;
	if (cq > 4.5f) cq = 4.5f;

	out.lq = lq;
	out.cq = cq;
	out.q  = lq;   /* no R factor — average in the MOS domain */
	return out;
}

static mos_pair_t calc_mos(float loss_pct, float jitter_ms, float jb_ms,
                           float rtt_ms, medut_mos_method_t method,
                           codec_params_t cp)
{
	if (method == MEDUT_MOS_SIMPLIFIED)
		return mos_simplified(loss_pct, jitter_ms, rtt_ms);
	return mos_emodel(loss_pct, jb_ms, rtt_ms, cp);
}

/* ── Counter differencing ────────────────────────────────────────────────── */

/* Delta between two cumulative counters, clamped at zero.  A negative delta
 * means the counters were reset under us (SSRC change, stream restart after
 * an ICE restart or re-INVITE); report nothing rather than a wild value and
 * let the next window re-establish the baseline. */
static uint32_t counter_delta(uint32_t now, uint32_t prev)
{
	return (now >= prev) ? (now - prev) : 0u;
}


/* ── Shared stats population ──────────────────────────────────── */

/* The bitrate our Opus encoder is set to, in kbps: the adaptive controller's
 * level once it has stepped, else the lower of the peer's maxaveragebitrate
 * and our configured target — the choice modules/opus/encode.c makes.
 * 0 = Opus picks (OPUS_AUTO).
 *
 * Not the measured average bitrate, which this used to key the Ie table
 * on: VBR codes silence in a few kbps, so a quiet microphone pulled the
 * session average under 12 kbps, the Ie bucket down a step and the MOS
 * ceiling from 4.43 to 4.37 with no loss on the link at all. */
static uint32_t opus_encoder_kbps(const struct medut_call *lc)
{
	uint32_t bps = lc->adapt_bitrate;

	if (!bps) {
		struct mdt_rfmt rf;
		struct pl params, v;

		bps = g_bsdk.cfg.opus.bitrate > 0
		    ? (uint32_t)g_bsdk.cfg.opus.bitrate : 0;
		if (!mdt_call_rfmt(lc->ec, &rf) && rf.params) {
			pl_set_str(&params, rf.params);
			if (fmt_param_get(&params, "maxaveragebitrate", &v)) {
				uint32_t peer = pl_u32(&v);
				if (peer && (!bps || peer < bps))
					bps = peer;
			}
		}
	}
	return bps / 1000;
}

/* Fill all numeric/address fields of *s from a snapshot of the live audio
 * stream (mdt_call_media_snap()).
 * Does NOT set s->codec_name (pointer lifetime differs per caller).
 *
 * @param advance  true on the polling tick, which owns the loss window and
 *                 rolls it forward; false for the sync getter, which reads
 *                 the same window without consuming it.
 *
 * Returns the TX codec name so the caller can set codec_name appropriately;
 * it points into the engine's registered-codec list, which is stable. */
/* Whether our encoder is coding FEC right now.  bsdk_adapt_fec_status()
 * answers what it is sized for, which the bitrate controller needs as is;
 * a pinned level survives congestion there, but below the FEC floor the
 * encoder codes none, so it is not "active". */
static void fill_fec_stats(medut_ev_media_stats_t *s,
                           const struct medut_call *lc)
{
	s->fec_active = bsdk_adapt_fec_status(lc, &s->fec_level_pct) &&
	                !lc->adapt_congested;
}

static const char *fill_audio_stats(medut_ev_media_stats_t *s,
                                    struct medut_call *lc,
                                    const struct mdt_media_snap *ms,
                                    bool advance)
{
	s->call = lc;

	/* ── Packet counters ─────────────────────────────────────── */
	s->packets_sent      = ms->tx_packets;
	s->packets_received  = ms->rx_packets;
	s->bytes_sent        = ms->tx_bytes;
	s->bytes_received    = ms->rx_bytes;
	s->tx_errors         = ms->tx_err;
	s->rx_errors         = ms->rx_err;

	/* ── Bandwidth ─────────────────────────────────────────── */
	s->bandwidth_kbps_tx     = ms->tx_bitrate / 1000;
	s->bandwidth_kbps_rx     = ms->rx_bitrate / 1000;
	s->avg_bandwidth_kbps_tx = (uint32_t)(ms->tx_avg_bitrate / 1000.0);
	s->avg_bandwidth_kbps_rx = (uint32_t)(ms->rx_avg_bitrate / 1000.0);

	/* ── Codec ───────────────────────────────────────────── */
	const char *codec = ms->codec;
	if (codec) {
		s->codec_clock_rate  = ms->codec_crate;
		s->codec_sample_rate = ms->codec_srate;
		s->codec_channels    = ms->codec_ch;
	}

	/* ── Jitter buffer (read before RTCP: its discard count feeds Ppl) ── */
	uint32_t jb_discard_total = 0;
	uint32_t jb_get_total     = 0;
	if (ms->jb_valid) {
		s->jitter_buffer_ms        = ms->jb_delay_ms;
		s->jitter_buffer_load      = ms->jb_packets;
		s->late_packets            = ms->jb_late;
		s->discarded_packets       = ms->jb_overflow + ms->jb_flush;
		s->jitter_buffer_target_ms = ms->jb_jitter_ms;
		s->jitter_buffer_adaptive  = ms->jb_adaptive;
		s->plc_frames = ms->jb_lost;
		s->plc_ratio  = ms->jb_get > 0
		              ? (float)ms->jb_lost / (float)ms->jb_get : 0.f;

		/* Frames the buffer threw away rather than played out.  These
		 * never reach the ear, so to the E-model they are loss.  Not
		 * jb_flush: it counts flushes, not frames, and a flush is the
		 * buffer reset on purpose (hold, resume, a new source). */
		jb_discard_total = ms->jb_late + ms->jb_overflow;
		jb_get_total     = ms->jb_get;
	}

	/* ── How the lost frames were filled in (Opus only) ───────── */
	/* Summed into the call from the decoder's own count, which starts
	 * over with the decoder — on a codec change, and before the final
	 * tick, when it is already gone. */
	{
		uint32_t fec = ms->fec_frames, plc = ms->plc_frames;

		if (ms->fec_valid) {
			if (fec < lc->stats_fec_prev || plc < lc->stats_plc_prev) {
				lc->stats_fec_prev = 0;   /* a new decoder */
				lc->stats_plc_prev = 0;
			}
			lc->stats_fec_total += fec - lc->stats_fec_prev;
			lc->stats_plc_total += plc - lc->stats_plc_prev;
			lc->stats_fec_prev = fec;
			lc->stats_plc_prev = plc;
		}
		s->fec_recovered = lc->stats_fec_total;
		s->plc_concealed = lc->stats_plc_total;
	}

	/* ── RTCP (may be absent early in a call; leave zeros if so) ─── */
	s->mos_method = g_bsdk.cfg.mos_method;

	if (ms->rtcp_valid) {
		/* rtt and jit are both in microseconds.  libre has already done
		 * the RTP-timestamp-to-time conversion using the codec clock
		 * rate the engine handed it (re/src/rtp/sess.c: rtcp_stats() and
		 * handle_rr_block(), both `1000000 * jitter / srate`), so the
		 * only thing left to do is us -> ms.  Dividing by the clock
		 * rate a second time inflated jitter by 1e6/crate — 125x at
		 * 8 kHz — which pinned MOS at 1.0 and made the jitter alert
		 * fire permanently. */
		s->rtt_ms       = (float)ms->rtt_us / 1000.f;
		s->jitter_ms    = (float)ms->rx_jit_us / 1000.f;
		s->tx_jitter_ms = (float)ms->tx_jit_us / 1000.f;

		/* Cumulative counters stay cumulative — same convention as
		 * WebRTC getStats() and PJSIP. */
		/* What the peer has received of us at all: its loss count cannot
		 * show an uplink that delivers nothing (adapt.c). */
		lc->rtcp_ehsn = ms->tx_ehsn;

		int32_t cum_tx_lost = ms->tx_lost;
		int32_t cum_rx_lost = ms->rx_lost;
		s->packets_lost    = cum_tx_lost > 0 ? (uint32_t)cum_tx_lost : 0u;
		s->packets_lost_rx = cum_rx_lost > 0 ? (uint32_t)cum_rx_lost : 0u;

		/* ── TX loss rate, per receiver report ─────────────── */
		/* Lost over the sequence range the report covers, held until
		 * the next one (stats_loss.h).  Folded on every read, not only
		 * the tick: a report folds once, whoever sees it first, and
		 * both then read the same figure. */
		bsdk_tx_loss_fold(&lc->stats_tx_loss, ms->tx_ehsn,
		                  cum_tx_lost, ms->tx_sent);
		s->loss_pct = lc->stats_tx_loss.pct;

		/* ── RX loss rate, per RTCP snapshot ───────────────── */
		/* rx_sent is the RTCP source's own received count — the
		 * very counter rtp_source_calc_lost() differences against, so
		 * received + lost is exactly `expected`.  Both are frozen in
		 * the engine's snapshot between RTCP packets, hence the same
		 * windowing as TX. */
		bsdk_rx_loss_fold(&lc->stats_rx_loss, ms->rx_sent, cum_rx_lost);
		s->loss_pct_rx = lc->stats_rx_loss.pct;

		/* ── Jitter buffer discard rate over the window ───────── */
		/* A flush zeroes the buffer's counters: in a window with one,
		 * what they hold now is what happened since it.  Differenced
		 * against the old totals instead, the frames played read 0
		 * and the first tick after a hold or resume scored 1.81. */
		const bool jb_flushed = ms->jb_valid &&
		                        ms->jb_flush != lc->stats_prev_jb_flush;
		uint32_t d_jb_disc = jb_flushed ? jb_discard_total
		                   : counter_delta(jb_discard_total,
		                                   lc->stats_prev_jb_discard);
		uint32_t d_jb_get  = jb_flushed ? jb_get_total
		                   : counter_delta(jb_get_total,
		                                   lc->stats_prev_jb_get);
		uint32_t d_jb_total = d_jb_get + d_jb_disc;
		float discard_pct = d_jb_total > 0
		                  ? (float)d_jb_disc * 100.f / (float)d_jb_total
		                  : 0.f;

		/* Effective loss drives Ppl on the RX path only — our jitter
		 * buffer is ours; the peer's is not observable from here. */
		float eff_loss_rx = s->loss_pct_rx + discard_pct;
		if (eff_loss_rx > 100.f)
			eff_loss_rx = 100.f;

		codec_params_t cp = codec_emodel_params(codec,
		                                        s->codec_sample_rate,
		                                        opus_encoder_kbps(lc));

		/* Each direction is scored from its own loss and its own jitter.
		 * Pairing TX loss with RX jitter (as this used to) described a
		 * path that does not exist. */

		/* Far end: what the peer hears.  Their buffer depth is not
		 * reported, so estimate it from the jitter they report — an
		 * adaptive buffer tracks roughly twice the jitter estimate. */
		float peer_jb_ms = 2.0f * s->tx_jitter_ms;
		mos_pair_t tx = calc_mos(s->loss_pct, s->tx_jitter_ms,
		                         peer_jb_ms, s->rtt_ms,
		                         g_bsdk.cfg.mos_method, cp);
		s->mos_lq = tx.lq;
		s->mos_cq = tx.cq;

		/* Near end: what we hear.  Real measured buffer depth. */
		mos_pair_t rx = calc_mos(eff_loss_rx, s->jitter_ms,
		                         (float)s->jitter_buffer_ms, s->rtt_ms,
		                         g_bsdk.cfg.mos_method, cp);
		s->mos_lq_rx = rx.lq;
		s->mos_cq_rx = rx.cq;

		/* No RTP at all, no MOS: with zero packets the E-model /
		 * simplified formula reads its vacuous ceiling (4.41 for
		 * Opus) from zero loss and zero jitter — a call that never
		 * carried audio reports a perfect score (Soft Call One
		 * v1.0, test number 123: MOS 4.41 with Jitter —, Loss —,
		 * RTT —).  0 means "not measured"; the Report shows —. */
		if (s->packets_sent == 0 && s->packets_received == 0) {
			s->mos_lq = 0.f;
			s->mos_cq = 0.f;
			s->mos_lq_rx = 0.f;
			s->mos_cq_rx = 0.f;
		}

		if (advance) {
			lc->stats_prev_jb_discard = jb_discard_total;
			lc->stats_prev_jb_get     = jb_get_total;
			if (ms->jb_valid)
				lc->stats_prev_jb_flush = ms->jb_flush;

			/* Same no-RTP rule as the MOS above: a silent tick
			 * must not fold a vacuous perfect R factor into the
			 * session average.  A tick that carried audio folds
			 * in the R factor, not the MOS: MOS is a non-linear
			 * function of R, so averaging MOS across ticks is
			 * not statistically meaningful. */
			if (s->packets_sent != 0 || s->packets_received != 0) {
				lc->stats_q_sum += tx.q;
				lc->stats_mos_n++;
				if (lc->stats_mos_min == 0.f || tx.lq < lc->stats_mos_min)
					lc->stats_mos_min = tx.lq;
			}
		}
	}

	/* ── Audio levels (dBov) — computed from PCM in media_tap.c ──── */
	uint32_t rx_bits = re_atomic_rlx(&lc->rx_level_bits);
	memcpy(&s->audio_level_dbov, &rx_bits, 4);
	uint32_t tx_bits = re_atomic_rlx(&lc->tx_level_bits);
	memcpy(&s->mic_level_dbov, &tx_bits, 4);

	/* ── Stream identity ───────────────────────────────────── */
	s->ssrc_tx      = ms->ssrc_tx;
	s->ssrc_rx      = ms->ssrc_rx;
	s->payload_type = ms->pt;

	fill_fec_stats(s, lc);

	/* ── ICE ───────────────────────────────────────────────────────
	 *
	 * Ask the agent, not the stream.  Everything above ICE talks to one
	 * constant virtual peer address so that a pair switch or an ICE
	 * restart cannot re-key the media encryption (src/ice/ice_mod.c), so
	 * the stream's remote address on an ICE call is that placeholder and
	 * never a routable address.  `remote_addr` has always meant "where is the
	 * audio going", and for an ICE call that is the selected pair. */
	{
		struct sa ice_l, ice_r;
		int ltype = 0, rtype = 0;
		uint32_t rtt = 0, gen = 0;

		s->ice_state       = (medut_ice_state_t)
		                     bsdk_ice_call_state(lc->ec);
		s->ice_local_type  = MEDUT_ICE_CAND_NONE;
		s->ice_remote_type = MEDUT_ICE_CAND_NONE;

		if (bsdk_ice_call_selected(lc->ec, &ice_l, &ice_r, &ltype,
		                           &rtype, &rtt, &gen)) {
			s->ice_local_type  = (medut_ice_cand_type_t)ltype;
			s->ice_remote_type = (medut_ice_cand_type_t)rtype;
			s->ice_rtt_ms      = (float)rtt;
			s->ice_generation  = gen;
			re_snprintf(s->ice_local_addr,
			            sizeof(s->ice_local_addr), "%J", &ice_l);
			re_snprintf(s->ice_remote_addr,
			            sizeof(s->ice_remote_addr), "%J", &ice_r);
			re_snprintf(s->remote_addr, sizeof(s->remote_addr),
			            "%J", &ice_r);
			return codec;
		}
	}

	if (ms->raddr_valid)
		re_snprintf(s->remote_addr, sizeof(s->remote_addr),
		            "%J", &ms->raddr);

	return codec;
}

/* Session-average MOS.  The running sum is in the R domain for the E-model,
 * so the conversion to MOS happens once, on the mean — not per tick. */
static float session_mos_avg(const struct medut_call *lc,
                             const medut_ev_media_stats_t *s)
{
	if (!lc->stats_mos_n)
		return 0.f;

	float mean = lc->stats_q_sum / (float)lc->stats_mos_n;

	if (g_bsdk.cfg.mos_method == MEDUT_MOS_SIMPLIFIED)
		return mean;   /* already a MOS */

	codec_params_t cp = codec_emodel_params(s->codec_name,
	                                        s->codec_sample_rate,
	                                        s->avg_bandwidth_kbps_tx);
	return r_to_mos(mean, cp.bw);
}

/* ── Quality alert helper ────────────────────────────────────────────────── */

static const char *quality_issue_str(medut_quality_issue_t issue)
{
	switch (issue) {
	case MEDUT_QUALITY_MOS:         return "mos";
	case MEDUT_QUALITY_LOSS:        return "loss";
	case MEDUT_QUALITY_JITTER:      return "jitter";
	case MEDUT_QUALITY_RTT:         return "rtt";
	case MEDUT_QUALITY_MEDIA_STALL: return "media-stall";
	default:                          return "?";
	}
}

void bsdk_post_quality_alert(struct medut_call *lc,
                             medut_quality_issue_t issue,
                             float value, float threshold, bool recovering)
{
	struct medut_queued_event *qev;

	/* Logged as well as posted.  An alert only reaches the app as an event,
	 * and an app is free to route it somewhere that is not the log — this
	 * example app puts it in a snackbar and a Diagnostics list, neither of
	 * which survives into a device log.  MEDIA_STALL on a call with no audio
	 * is then the one thing a capture of a broken call most needs and least
	 * often has: chasing a silent 36 s call on 2026-08-31 meant proving from
	 * SDP and ICE state that media never came up, while the SDK had known it
	 * for 32 of those seconds. */
	MDT_INFO("Medut: quality %s %s: %.1f (threshold %.1f)\n",
	     quality_issue_str(issue), recovering ? "recovered" : "alert",
	     value, threshold);

	qev = bsdk_qev_alloc();
	if (!qev) return;
	qev->ev.type = MEDUT_EV_QUALITY_ALERT;
	medut_ev_quality_alert_t *a = &qev->ev.u.quality_alert;
	a->call       = lc;
	a->issue      = issue;
	a->value      = value;
	a->threshold  = threshold;
	a->recovering = recovering;
	bsdk_event_post_qev(qev);
}

/* ── Per-call stats collection (timer path) ──────────────────────────────── */

static void collect_call_stats(struct medut_call *lc)
{
	struct mdt_media_snap ms;

	if (!lc->ec || mdt_call_media_snap(lc->ec, &ms))
		return;

	struct medut_queued_event *qev = bsdk_qev_alloc();
	if (!qev)
		return;

	qev->ev.type = MEDUT_EV_MEDIA_STATS;
	medut_ev_media_stats_t *s = &qev->ev.u.stats;

	/* advance=true: this is the tick that owns the loss window. */
	const char *codec = fill_audio_stats(s, lc, &ms, true);
	if (codec) {
		str_ncpy(qev->buf, codec, sizeof(qev->buf));
		s->codec_name = qev->buf;
	}

	/* Session history — min/sum are folded in by fill_audio_stats(), which
	 * is where the R factor behind the score is still in scope. */
	lc->stats_tick++;
	s->mos_lq_min      = lc->stats_mos_min;
	s->mos_lq_avg      = session_mos_avg(lc, s);
	s->stats_tick      = lc->stats_tick;
	s->call_duration_ms = lc->stats_call_start
	                    ? (tmr_jiffies() - lc->stats_call_start) : 0u;
	s->is_final        = false;

	/* Quality alert threshold crossing detection */
	const medut_config_t *cfg = &g_bsdk.cfg;
	if (cfg->mos_alert_threshold > 0.f && s->mos_lq > 0.f) {
		bool was_bad = lc->last_mos_lq > 0.f
		            && lc->last_mos_lq < cfg->mos_alert_threshold;
		bool is_bad  = s->mos_lq < cfg->mos_alert_threshold;
		if (is_bad != was_bad)
			bsdk_post_quality_alert(lc, MEDUT_QUALITY_MOS, s->mos_lq,
			                   cfg->mos_alert_threshold, was_bad);
	}
	if (cfg->loss_alert_threshold > 0.f) {
		bool was_bad = lc->last_loss_pct > cfg->loss_alert_threshold;
		bool is_bad  = s->loss_pct      > cfg->loss_alert_threshold;
		if (is_bad != was_bad)
			bsdk_post_quality_alert(lc, MEDUT_QUALITY_LOSS, s->loss_pct,
			                   cfg->loss_alert_threshold, was_bad);
	}
	if (cfg->jitter_alert_threshold > 0.f) {
		bool was_bad = lc->last_jitter_ms > cfg->jitter_alert_threshold;
		bool is_bad  = s->jitter_ms       > cfg->jitter_alert_threshold;
		if (is_bad != was_bad)
			bsdk_post_quality_alert(lc, MEDUT_QUALITY_JITTER, s->jitter_ms,
			                   cfg->jitter_alert_threshold, was_bad);
	}
	lc->last_mos_lq    = s->mos_lq;
	lc->last_loss_pct  = s->loss_pct;
	lc->last_jitter_ms = s->jitter_ms;

	/* Stall detection and bitrate adaptation read the same sample.  Run
	 * them before the event is posted so the app cannot observe a stats
	 * tick whose consequences have not been applied yet. */
	bsdk_adapt_tick(lc, s);
	/* ...and report the FEC state that tick left, not the one before it. */
	fill_fec_stats(s, lc);

	bsdk_event_post_qev(qev);
}

/* ── Final stats snapshot on call teardown ───────────────────────────────── */

void bsdk_stats_collect_final(struct medut_call *lc)
{
	struct mdt_media_snap ms;

	if (!lc || !lc->ec || mdt_call_media_snap(lc->ec, &ms))
		return;

	struct medut_queued_event *qev = bsdk_qev_alloc();
	if (!qev)
		return;

	qev->ev.type = MEDUT_EV_MEDIA_STATS;
	medut_ev_media_stats_t *s = &qev->ev.u.stats;

	/* advance=false: the teardown snapshot reports the window since the
	 * last tick but must not fold itself into the session average, which
	 * belongs to the polling cadence. */
	const char *codec = fill_audio_stats(s, lc, &ms, false);
	if (codec) {
		str_ncpy(qev->buf, codec, sizeof(qev->buf));
		s->codec_name = qev->buf;
	}

	s->is_final        = true;
	s->mos_lq_min      = lc->stats_mos_min;
	s->mos_lq_avg      = session_mos_avg(lc, s);
	s->stats_tick      = lc->stats_tick;
	s->call_duration_ms = lc->stats_call_start
	                    ? (tmr_jiffies() - lc->stats_call_start) : 0u;

	bsdk_event_post_qev(qev);
}

/* ── Timer handler (re_main thread) ─────────────────────────────────────── */

static void stats_visit(struct medut_call *lc, void *arg)
{
	(void)arg;
	if (lc->state == MEDUT_CALL_ESTABLISHED)
		collect_call_stats(lc);
}

static void stats_timer_handler(void *arg)
{
	(void)arg;
	bsdk_call_foreach(stats_visit, NULL);
	tmr_start(&g_bsdk.stats_tmr, g_bsdk.cfg.stats_interval_ms,
	          stats_timer_handler, NULL);
}

/* ── Lifecycle ───────────────────────────────────────────────────────────── */

int bsdk_stats_init(void)
{
	if (!g_bsdk.cfg.stats_interval_ms)
		return 0;

	tmr_init(&g_bsdk.stats_tmr);
	tmr_start(&g_bsdk.stats_tmr, g_bsdk.cfg.stats_interval_ms,
	          stats_timer_handler, NULL);
	return 0;
}

void bsdk_stats_close(void)
{
	tmr_cancel(&g_bsdk.stats_tmr);
}

/* ── Public API ──────────────────────────────────────────────────────────── */

typedef struct {
	struct medut_call      *lc;
	medut_ev_media_stats_t *out;
	int                       result;
} getstats_ctx_t;

static void getstats_fn(void *arg)
{
	getstats_ctx_t *ctx = arg;
	struct medut_call *lc = ctx->lc;
	struct mdt_media_snap ms;
	if (!lc->ec) { ctx->result = ENOENT; return; }

	if (mdt_call_media_snap(lc->ec, &ms)) { ctx->result = ENOENT; return; }

	medut_ev_media_stats_t *s = ctx->out;

	/* advance=false: a getter must not consume the polling tick's loss
	 * window, or an app that polls between ticks would zero the rates the
	 * next MEDIA_STATS event is meant to report. */
	/* codec_name points directly into the engine's stable registered-codec
	 * list */
	s->codec_name = fill_audio_stats(s, lc, &ms, false);

	/* Session history.  Read from the call, never advanced here: these
	 * counters belong to the polling tick, and a getter that bumped
	 * stats_tick or folded its own sample into the average would skew the
	 * very numbers the app polled for.  Filling them matters because they
	 * are the only per-call history the SDK keeps — without this the sync
	 * getter reported 0 for all of them at every point in a call, however
	 * many ticks had already run. */
	s->mos_lq_min       = lc->stats_mos_min;
	s->mos_lq_avg       = session_mos_avg(lc, s);
	s->stats_tick       = lc->stats_tick;
	s->call_duration_ms = lc->stats_call_start
	                    ? (tmr_jiffies() - lc->stats_call_start) : 0u;
	s->is_final         = false;

	ctx->result = 0;
}

int medut_call_get_stats(medut_call_handle_t call,
                            medut_ev_media_stats_t *out)
{
	if (!call || !out) return MEDUT_ERR_INVAL;

	/* Zero before anything can fail.  Every early return below — no call
	 * object, no audio, no stream, or a dispatch that never runs — used to
	 * leave *out exactly as the caller passed it, so a caller with a stack
	 * struct that skips the return code read uninitialised memory: floats
	 * come back as garbage or NaN, not as the documented zeros. */
	memset(out, 0, sizeof(*out));

	getstats_ctx_t ctx = {.lc = call, .out = out, .result = 0};
	int err = bsdk_dispatch_sync(getstats_fn, &ctx);
	return err ? err : ctx.result;
}
