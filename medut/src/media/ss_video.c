/**
 * @file ss_video.c  SoftStudio: video calling on Medut (VP8/VP9).
 *
 * Design (see DESIGN.md §3.3): a second mdt_stream of type
 * MDT_MEDIA_VIDEO per call, its own RTP/RTCP sockets, ICE and DTLS
 * sessions.  TX: I420 frames from the Java VideoCamera (via JNI) are
 * encoded by the ported baresip VP8/VP9 modules (ss_vp8_*.c, ss_vp9_*.c)
 * and packetized straight onto the stream — no vtx thread, no send
 * queue: the camera thread is already a background thread, and a frame
 * is dropped when the encoder is busy (same effect as baresip's skipc).
 * RX: the stream's rtph depacketizes + decodes; a complete frame goes
 * to the frame handler (JNI → VideoFrameListener / Surface).  RTCP
 * feedback (ss_rtcp_feedback): FIR on packet loss, PLI on decode
 * failure — both rate-limited to one per 500 ms (see
 * ss_video_rtp_handler / video_stream_decode).
 */

#include <string.h>
#include <re.h>
#include <rem.h>
#include "mdt_media.h"
#include "ss_video.h"
#include "ss_vidcodec.h"
#include "ss_vp8.h"
#include "ss_vp9.h"


#ifdef SOFTSTUDIO_VIDEO
/* (whole file is inside the guard; the #else at the bottom leaves a
 * single typedef so the translation unit is never empty) */


/* TX packet handler: the encoder's packetize callback (defined below). */
static int ss_video_packet_handler(bool marker, uint64_t ts,
				   const uint8_t *hdr, size_t hdr_len,
				   const uint8_t *pld, size_t pld_len,
				   const struct video *vid);


/* ── Timestamp helpers (ported from baresip src/vidutil.c) ───────────── */

uint64_t ss_video_calc_rtp_ts(uint64_t timestamp)
{
	return timestamp * SS_VIDEO_SRATE / SS_VIDEO_TIMEBASE;
}


uint64_t ss_video_calc_tb_ts(uint64_t rtp_ts)
{
	return rtp_ts * SS_VIDEO_TIMEBASE / SS_VIDEO_SRATE;
}


/* ── Codec registry ───────────────────────────────────────────────────── */

static struct list ss_vidcodecl_list = LIST_INIT;

struct list *ss_vidcodecl(void)
{
	return &ss_vidcodecl_list;
}


static struct vp8_vidcodec ss_vp8 = {
	.vc = {
		.name       = "VP8",
		.encupdh    = vp8_encode_update,
		.ench       = vp8_encode,
		.decupdh    = vp8_decode_update,
		.dech       = vp8_decode,
		.fmtp_ench  = vp8_fmtp_enc,
		.packetizeh = vp8_encode_packetize,
	},
	.max_fs   = 8100,  /* 1920 x 1080 / (16^2) */
};


static struct vp9_vidcodec ss_vp9 = {
	.vc = {
		.name       = "VP9",
		.encupdh    = vp9_encode_update,
		.ench       = vp9_encode,
		.decupdh    = vp9_decode_update,
		.dech       = vp9_decode,
		.fmtp_ench  = vp9_fmtp_enc,
		.packetizeh = vp9_encode_packetize,
	},
	.max_fs   = 8100,  /* 1920 x 1080 / (16^2) */
};


static bool ss_vidcodecs_registered;

static void ss_video_register_codecs(void)
{
	if (ss_vidcodecs_registered)
		return;

	vidcodec_register(&ss_vidcodecl_list, (struct vidcodec *)&ss_vp8);
	vidcodec_register(&ss_vidcodecl_list, (struct vidcodec *)&ss_vp9);
	ss_vidcodecs_registered = true;
}


/* ── Global enable ────────────────────────────────────────────────────── */

static bool ss_video_global_enabled = true;

void ss_video_set_enabled(bool enabled)
{
	ss_video_global_enabled = enabled;
}


bool ss_video_enabled(void)
{
	return ss_video_global_enabled;
}


/* ── Preferred codec (offer order) ────────────────────────────────────── */

/* Default VP8.  Only "VP8"/"VP9" are accepted; anything else (or NULL)
 * leaves the preference unchanged and returns EINVAL.  The answer
 * path needs no change: mdt_video_update() resolves the encoder and
 * the decoder by the NEGOTIATED codec name (sc->data, via
 * video_encoder_set/video_decoder_set, which fall back to
 * vidcodec_find_encoder/decoder by name) — so a peer that answers
 * VP9 gets a VP9 encoder and a VP9 decoder on both sides, whatever
 * the offer order was. */
static const char *ss_video_preferred = "VP8";

int ss_video_set_preferred_codec(const char *name)
{
	if (!name)
		return EINVAL;

	if (str_casecmp(name, "VP8") == 0) {
		ss_video_preferred = "VP8";
		return 0;
	}
	if (str_casecmp(name, "VP9") == 0) {
		ss_video_preferred = "VP9";
		return 0;
	}

	return EINVAL;
}


const char *ss_video_preferred_codec(void)
{
	return ss_video_preferred;
}


/* ── Video object ─────────────────────────────────────────────────────── */

struct mdt_video {
	MDT_MAGIC_DECL
	struct mdt_stream *strm;      /* borrowed: owned by the stream list */
	const struct vidcodec *vc_tx; /* negotiated TX codec (or NULL) */
	struct videnc_state *enc;
	const struct vidcodec *vc_rx; /* negotiated RX codec (or NULL) */
	struct viddec_state *dec;
	int pt_tx;                    /* payload type we send (-1 none) */
	int pt_rx;                    /* payload type we receive (-1 none) */
	bool enabled;                 /* ldir sendrecv (false = inactive) */
	bool picup;                   /* force keyframe on next encode */
	uint32_t ts_offset;           /* random RTP timestamp offset */
	mtx_t lock_enc;
	struct mdt_timestamp_recv ts_recv; /* RTP timestamp unwrap (RX) */
	uint32_t frames_tx;
	uint32_t frames_rx;
	uint32_t packets_rx;
	uint32_t ssrc_rx;               /* peer's video SSRC (last seen) */
	uint8_t  fir_seq;               /* RFC 5104 FIR sequence number */
	uint32_t fir_count;             /* FIRs sent (RTCP feedback) */
	uint32_t pli_count;             /* PLIs sent (RTCP feedback) */
	uint64_t last_fir_ms;           /* rate-limit: at most one per 500 ms */
	uint64_t last_pli_ms;
	struct mdt_video_diag diag;     /* attempt-9 counters (TX/RX/decode) */
	struct vidsz size_rx;
	mdt_video_frame_h *frameh;
	void *frame_arg;
	void *arg;                    /* call.c arg (struct mdt_call *) */
};


static void video_destructor(void *arg)
{
	struct mdt_video *v = arg;

	/* Attempt-9 diagnostic summary: one WARN line, always in the
	 * engine log (even if the caller never reads the counters via
	 * mdt_video_diag).  Reads: tx = packets handed to the stream
	 * (ok/err = mdt_stream_send result); rx_rtp = packets reaching
	 * the RTP handler; frame/noframe = dech outcomes; eproto/err =
	 * dech errors; start = frame-start packets; notstarted/seqgap =
	 * silent dech drops; nodec/empty/hdrerr = early exits. */
	MDT_WARN("video: diag tx=%u ok=%u err=%u tx_first_left=%u "
		 "tx_min_left=%u rx_rtp=%u rx_first_left=%u frame=%u "
		 "noframe=%u eproto=%u derr=%u start=%u notstarted=%u "
		 "seqgap=%u nodec=%u empty=%u hdrerr=%u frames_tx=%u "
		 "frames_rx=%u packets_rx=%u\n",
		 v->diag.tx_pkts, v->diag.tx_pkts_ok, v->diag.tx_pkts_err,
		 v->diag.tx_first_left, v->diag.tx_min_left,
		 v->diag.rx_rtp_pkts, v->diag.rx_first_left, v->diag.rx_dech_frame,
		 v->diag.rx_dech_noframe, v->diag.rx_dech_eproto,
		 v->diag.rx_dech_err, v->diag.rx_start_pkts,
		 v->diag.rx_notstarted, v->diag.rx_seqgap,
		 v->diag.rx_no_decoder, v->diag.rx_empty,
		 v->diag.rx_hdr_err, v->frames_tx, v->frames_rx,
		 v->packets_rx);

	mem_deref(v->enc);
	mem_deref(v->dec);
}


struct mdt_stream *mdt_video_strm(const struct mdt_video *v)
{
	return v ? v->strm : NULL;
}


bool mdt_video_enabled(const struct mdt_video *v)
{
	return v ? v->enabled : false;
}


uint32_t mdt_video_frames_tx(const struct mdt_video *v)
{
	return v ? v->frames_tx : 0;
}


uint32_t mdt_video_frames_rx(const struct mdt_video *v)
{
	return v ? v->frames_rx : 0;
}


uint32_t mdt_video_packets_rx(const struct mdt_video *v)
{
	return v ? v->packets_rx : 0;
}


uint32_t mdt_video_fir_count(const struct mdt_video *v)
{
	return v ? v->fir_count : 0;
}


uint32_t mdt_video_pli_count(const struct mdt_video *v)
{
	return v ? v->pli_count : 0;
}


const char *mdt_video_tx_codec(const struct mdt_video *v)
{
	return (v && v->vc_tx) ? v->vc_tx->name : NULL;
}


const char *mdt_video_rx_codec(const struct mdt_video *v)
{
	return (v && v->vc_rx) ? v->vc_rx->name : NULL;
}


void mdt_video_diag(const struct mdt_video *v, struct mdt_video_diag *d)
{
	if (!v || !d)
		return;

	*d = v->diag;
	d->frames_tx = v->frames_tx;
	d->frames_rx = v->frames_rx;
	d->packets_rx = v->packets_rx;
}


/* ── SDP ──────────────────────────────────────────────────────────────── */

static int add_video_codec(struct sdp_media *m, const struct vidcodec *vc,
			   int pt)
{
	char id[8];   /* the PT as a string (libre duplicates it) */

	if (!vc)
		return EINVAL;

	(void)re_snprintf(id, sizeof(id), "%d", pt);

	return sdp_format_add(NULL, m, false, id, vc->name, SS_VIDEO_SRATE,
			      1, vc->fmtp_ench, NULL, (void *)vc, false, "");
}


/* ── Encoder / decoder setup ──────────────────────────────────────────── */

static int video_encoder_set(struct mdt_video *v, struct vidcodec *vc,
			     int pt_tx, const char *params)
{
	struct videnc_param prm;
	int err = 0;

	if (!v || !vc)
		return EINVAL;

	if (!vc->encupdh || !vc->ench) {
		MDT_INFO("video: vidcodec '%s' has no encoder\n", vc->name);
		vc = (struct vidcodec *)
			vidcodec_find_encoder(&ss_vidcodecl_list, vc->name);
		if (!vc) {
			MDT_WARN("video: could not find encoder (%s)\n",
				 vc->name);
			return ENOENT;
		}
	}

	mtx_lock(&v->lock_enc);

	if (vc != v->vc_tx) {
		prm.bitrate = SS_VIDEO_BITRATE;
		prm.pktsize = SS_VIDEO_PKT_SIZE;
		prm.fps     = SS_VIDEO_FPS;
		prm.max_fs  = (uint32_t)-1;

		MDT_INFO("video: encoder %s (%u bit/s, %.2f fps)\n",
			 vc->name, prm.bitrate, prm.fps);

		v->enc = mem_deref(v->enc);
		err = vc->encupdh(&v->enc, vc, &prm, params,
				  ss_video_packet_handler,
				  (const struct video *)v);
		if (err) {
			MDT_WARN("video: encoder alloc: %m\n", err);
			goto out;
		}

		v->vc_tx = vc;
	}

	v->pt_tx = pt_tx;
	mdt_stream_update_encoder(v->strm, pt_tx);

 out:
	mtx_unlock(&v->lock_enc);
	return err;
}


static int video_decoder_set(struct mdt_video *v, struct vidcodec *vc,
			     int pt_rx, const char *fmtp)
{
	int err = 0;

	if (!v || !vc)
		return EINVAL;

	if (!vc->decupdh || !vc->dech) {
		MDT_INFO("video: vidcodec '%s' has no decoder\n", vc->name);
		vc = (struct vidcodec *)
			vidcodec_find_decoder(&ss_vidcodecl_list, vc->name);
		if (!vc) {
			MDT_WARN("video: could not find decoder (%s)\n",
				 vc->name);
			return ENOENT;
		}
	}

	v->pt_rx = pt_rx;

	if (vc != v->vc_rx) {
		MDT_INFO("video: decoder %s\n", vc->name);

		v->dec = mem_deref(v->dec);
		err = vc->decupdh(&v->dec, vc, fmtp,
				  (const struct video *)v);
		if (err) {
			MDT_WARN("video: decoder alloc: %m\n", err);
			return err;
		}

		v->vc_rx = vc;
	}

	return err;
}


/* ── TX packet handler (encoder → RTP) ────────────────────────────────── */

static int ss_video_packet_handler(bool marker, uint64_t ts,
				   const uint8_t *hdr, size_t hdr_len,
				   const uint8_t *pld, size_t pld_len,
				   const struct video *vid)
{
	struct mdt_video *v = (struct mdt_video *)vid;
	struct mbuf *mb;
	uint32_t rtp_ts;
	int pt;
	int err;

	if (!v || !v->strm)
		return EINVAL;

	/* add random timestamp offset (baresip video.c packet_handler) */
	rtp_ts = v->ts_offset + (uint32_t)(ts & 0xffffffff);
	pt = v->pt_tx;

	mb = mbuf_alloc(MDT_STREAM_PRESZ + hdr_len + pld_len);
	if (!mb)
		return ENOMEM;

	/* NOTE (attempt 8): do NOT use mbuf_set_pos() here — a fresh
	 * mbuf_alloc returns pos=0, end=0, and mbuf_set_pos runs
	 * MBUF_CHECK_POS (pos > end → RE_BREAKPOINT → SIGTRAP) because
	 * Medut's build does not define RELEASE. Direct assignment of
	 * BOTH fields (the audio.c:267 pattern) makes pos == end, so
	 * the check passes and mbuf_write_mem advances end as it
	 * writes. */
	mb->pos = mb->end = MDT_STREAM_PRESZ;
	(void)mbuf_write_mem(mb, hdr, hdr_len);
	(void)mbuf_write_mem(mb, pld, pld_len);

	/* Attempt-10 FIX (root cause of attempt-9 video_rx=0, proven
	 * by code reading against libre's rtp_send + the audio TX
	 * path): rewind mb->pos to the payload start (the audio.c
	 * encode_rtp_send pattern: pos = PRESZ, end = PRESZ + len).
	 * rtp_send() backs up RTP_HEADER_SIZE from mb->pos and sends
	 * [pos, end); after the writes above pos sits at the END of
	 * the payload, so rtp_send wrote the 12-byte RTP header over
	 * the last 12 payload bytes and sent a header-only (12-byte)
	 * datagram — the peer's rtp_hdr_decode then left an empty
	 * payload, video_stream_decode early-returned (attempt-9
	 * empty=518/531) and the dech never ran.  Audio rewinds;
	 * video did not.  (The attempt-8 SIGTRAP fix only made the
	 * mbuf construction not trap; the missing rewind remained.) */
	mb->pos = MDT_STREAM_PRESZ;

	/* Attempt-10 size probe: payload bytes at send time.  First /
	 * minimum, so one WARN line + [VIDDIAG] carry the layer
	 * evidence: TX 0 here + RX 0 downstream = stripped on TX;
	 * TX > 0 + RX 0 = stripped in transit (ICE / rtprecv). */
	{
		size_t left = mbuf_get_left(mb);
		if (v->diag.tx_pkts == 0) {
			v->diag.tx_first_left = (uint32_t)left;
			v->diag.tx_min_left = (uint32_t)left;
		}
		else if (left < v->diag.tx_min_left)
			v->diag.tx_min_left = (uint32_t)left;
	}

	++v->diag.tx_pkts;
	err = mdt_stream_send(v->strm, false, marker, pt, rtp_ts, mb);
	if (err)
		++v->diag.tx_pkts_err;
	else
		++v->diag.tx_pkts_ok;
	mem_deref(mb);

	return err;
}


/* ── RX: decode one RTP packet ────────────────────────────────────────── */

static int video_stream_decode(struct mdt_video *v,
			       const struct rtp_header *hdr, struct mbuf *mb)
{
	struct vidframe frame_store = { .data[0] = NULL };
	struct vidframe *frame = &frame_store;
	struct viddec_packet pkt = { .mb = mb, .hdr = hdr };
	uint64_t ts_ext;
	int err = 0;

	if (!hdr || !mbuf_get_left(mb)) {
		++v->diag.rx_empty;
		return 0;
	}

	if (!v->dec) {
		++v->diag.rx_no_decoder;
		MDT_WARN("video: no video decoder\n");
		return 0;
	}

	mdt_timestamp_set(&v->ts_recv, hdr->ts);
	ts_ext = mdt_timestamp_calc_extended(v->ts_recv.num_wraps,
					     v->ts_recv.last);
	pkt.timestamp = ss_video_calc_tb_ts(ts_ext);

	err = v->vc_rx->dech(v->dec, frame, &pkt);

	/* Attempt-9 diagnostics: the dech reports why a packet was
	 * dropped (its silent return-0 paths are otherwise invisible). */
	if (pkt.diag_start)
		++v->diag.rx_start_pkts;
	switch (pkt.diag_drop) {
	case VIDDEC_DIAG_NOT_STARTED:
		++v->diag.rx_notstarted;
		break;
	case VIDDEC_DIAG_SEQ_GAP:
		++v->diag.rx_seqgap;
		break;
	case VIDDEC_DIAG_HDR_ERR:
		++v->diag.rx_hdr_err;
		break;
	case VIDDEC_DIAG_EPROTO:
		++v->diag.rx_dech_eproto;
		break;
	default:
		break;
	}

	if (err) {
		/* Only count errors the decoder did not already classify
		 * (hdr_err/eproto above); anything else is a genuine
		 * unexpected dech failure. */
		if (err != EPROTO) {
			if (pkt.diag_drop == VIDDEC_DIAG_NONE)
				++v->diag.rx_dech_err;
			MDT_WARN("video: %s decode error (seq=%u, %zu bytes):"
				 " %m\n", v->vc_rx->name, hdr->seq,
				 mbuf_get_left(mb), err);
		}
#ifdef SOFTSTUDIO_RTCP_FEEDBACK
		/* Decode failure: ask the peer for a keyframe (PLI),
		 * rate-limited to one per 500 ms so a broken stream does
		 * not turn into a feedback storm. */
		if (v->ssrc_rx) {
			uint64_t now = tmr_jiffies();
			if (now - v->last_pli_ms >= 500) {
				v->last_pli_ms = now;
				if (mdt_stream_send_pli(v->strm, v->ssrc_rx)
				    == 0)
					++v->pli_count;
			}
		}
#endif
		return err;
	}

	/* Got a full picture-frame? */
	if (!vidframe_isvalid(frame)) {
		++v->diag.rx_dech_noframe;
		return 0;
	}

	++v->diag.rx_dech_frame;

	if (!v->size_rx.w)
		MDT_INFO("video: receiving %u x %u '%s'\n",
			 frame->size.w, frame->size.h,
			 vidfmt_name(frame->fmt));

	v->size_rx = frame->size;
	++v->frames_rx;

	if (v->frameh)
		v->frameh(frame, pkt.timestamp, v->frame_arg);

	return 0;
}


/* Handle incoming stream data from the network (mdt_stream_rtp_h). */
static void ss_video_rtp_handler(const struct rtp_header *hdr,
				 struct rtpext *extv, size_t extc,
				 struct mbuf *mb, unsigned lostc,
				 bool new_source, void *arg)
{
	struct mdt_video *v = arg;
	(void)extv;
	(void)extc;
	(void)new_source;

	if (!v)
		return;

	/* Attempt-10 size probe: payload bytes arriving at the video
	 * handler.  Together with tx_first_left (TX side) and the
	 * rtprecv/ICE entry sizes it pins the stripping layer: if
	 * this is 0 while TX was > 0, the payload died in transit
	 * (ICE recv / rtp_hdr_decode / rtprecv); if this is > 0 the
	 * video_stream_decode empty-check itself is the mystery. */
	if (v->diag.rx_rtp_pkts == 0)
		v->diag.rx_first_left = (uint32_t)mbuf_get_left(mb);

	++v->diag.rx_rtp_pkts;
	++v->packets_rx;
	if (hdr)
		v->ssrc_rx = hdr->ssrc;

#ifdef SOFTSTUDIO_RTCP_FEEDBACK
	/* Packet loss: ask the peer for a keyframe (FIR, RFC 5104),
	 * rate-limited to one per 500 ms.  Without this the decoder
	 * only recovers at the next periodic keyframe (libvpx
	 * kf_max_dist). */
	if (lostc && v->ssrc_rx) {
		uint64_t now = tmr_jiffies();
		if (now - v->last_fir_ms >= 500) {
			v->last_fir_ms = now;
			if (mdt_stream_send_fir(v->strm, v->ssrc_rx,
						v->fir_seq++) == 0)
				++v->fir_count;
		}
	}
#else
	if (lostc)
		MDT_DBG("video: lost %u packet(s)\n", lostc);
#endif

	(void)video_stream_decode(v, hdr, mb);
}


/* Payload-type change (mdt_stream_pt_h): set the decoder. */
static int ss_video_pt_handler(uint8_t pt, struct mbuf *mb, void *arg)
{
	struct mdt_video *v = arg;
	const struct sdp_format *lc;
	(void)mb;

	if (!v)
		return EINVAL;

	if (v->pt_rx == pt)
		return 0;

	MDT_INFO("video: decoder payload %d -> %u\n", v->pt_rx, pt);

	lc = sdp_media_lformat(mdt_stream_sdpmedia(v->strm), pt);
	if (!lc)
		return ENOENT;

	v->pt_rx = pt;
	return video_decoder_set(v, lc->data, lc->pt, lc->rparams);
}


/* ── Allocation / update / teardown ────────────────────────────────────── */

int mdt_video_alloc(struct mdt_video **vp, struct list *streaml,
		    const struct mdt_stream_param *prm,
		    const struct mdt_config *cfg,
		    struct sdp_session *sdp_sess,
		    const struct mdt_mnat *mnat,
		    struct mdt_mnat_sess *mnats,
		    const struct mdt_menc *menc,
		    struct mdt_menc_sess *mencs,
		    bool offerer, void *arg)
{
	struct mdt_video *v;
	struct sdp_media *m;
	int err;

	if (!vp || !streaml || !prm || !cfg || !sdp_sess)
		return EINVAL;

	*vp = NULL;

	/* Video disabled (OFF build / ss_video=off): no stream, no error. */
	if (!ss_video_global_enabled)
		return 0;

	ss_video_register_codecs();

	v = mem_zalloc(sizeof(*v), video_destructor);
	if (!v)
		return ENOMEM;

	MDT_MAGIC_INIT(v);

	v->enabled  = true;
	v->pt_tx    = -1;
	v->pt_rx    = -1;
	v->ts_offset = rand_u32();
	v->arg      = arg;
	mtx_init(&v->lock_enc, mtx_plain);

	err = mdt_stream_alloc(&v->strm, streaml, prm, &cfg->avt, sdp_sess,
			       MDT_MEDIA_VIDEO,
			       mnat, mnats, menc, mencs, offerer,
			       ss_video_rtp_handler, NULL,
			       ss_video_pt_handler, v);
	if (err)
		goto out;

	m = mdt_stream_sdpmedia(v->strm);

	/* The codecs are looked up by NAME, not taken from the
	 * software statics directly: a hardware codec prepended by
	 * ss_hw_video.c (ss_hw_video_register) wins over the software
	 * one with the same name, and H.264 / AV1 are offered only
	 * when the hardware module registered them.  The fallback to
	 * the software statics is for a build without the registry
	 * (never in practice — ss_video_register_codecs runs above). */
	{
		const struct vidcodec *vc8 =
			vidcodec_find_encoder(&ss_vidcodecl_list, "VP8");
		const struct vidcodec *vc9 =
			vidcodec_find_encoder(&ss_vidcodecl_list, "VP9");
		const struct vidcodec *vc264 =
			vidcodec_find_encoder(&ss_vidcodecl_list, "H264");
		const struct vidcodec *vcav1 =
			vidcodec_find_encoder(&ss_vidcodecl_list, "AV1");

		if (!vc8)
			vc8 = (const struct vidcodec *)&ss_vp8;
		if (!vc9)
			vc9 = (const struct vidcodec *)&ss_vp9;

		/* Offer order follows the preferred codec (VP8 default,
		 * VP9 when medut_video_set_preferred_codec("VP9") was
		 * called before the call).  The payload types NEVER
		 * move: PT96 is always VP8, PT97 always VP9; both
		 * codecs stay offered either way. */
		if (str_casecmp(ss_video_preferred, "VP9") == 0) {
			err = add_video_codec(m, vc9, SS_VIDEO_PT_VP9);
			if (err)
				goto out;

			err = add_video_codec(m, vc8, SS_VIDEO_PT_VP8);
			if (err)
				goto out;
		}
		else {
			err = add_video_codec(m, vc8, SS_VIDEO_PT_VP8);
			if (err)
				goto out;

			err = add_video_codec(m, vc9, SS_VIDEO_PT_VP9);
			if (err)
				goto out;
		}

		if (vc264) {
			err = add_video_codec(m, vc264,
					      SS_VIDEO_PT_H264);
			if (err)
				goto out;
		}

		if (vcav1) {
			err = add_video_codec(m, vcav1,
					      SS_VIDEO_PT_AV1);
			if (err)
				goto out;
		}
	}

	if (cfg->avt.rtp_bw.max) {
		(void)sdp_media_set_lbandwidth(m, SDP_BANDWIDTH_AS,
					       SS_VIDEO_BITRATE / 1000);
	}

	/* Video RTP clock is 90000 Hz both ways (drives the receiver
	 * jitter-buffer timing). */
	mdt_stream_set_srate(v->strm, SS_VIDEO_SRATE, SS_VIDEO_SRATE);

	*vp = v;
	return 0;

 out:
	mem_deref(v);
	return err;
}


int mdt_video_update(struct mdt_video *v)
{
	struct sdp_media *m;
	enum sdp_dir dir = SDP_INACTIVE;
	const struct sdp_format *sc = NULL;
	int err = 0;

	if (!v)
		return EINVAL;

	MDT_DBG("video: update\n");
	m = mdt_stream_sdpmedia(v->strm);

	if (!sdp_media_disabled(m)) {
		dir = sdp_media_dir(m);
		sc = sdp_media_rformat(m, NULL);
	}

	if (!sc || !sc->data) {
		MDT_INFO("video: stream is disabled\n");
		(void)mdt_video_stop(v);
		return 0;
	}

	if (dir & SDP_RECVONLY)
		err |= video_decoder_set(v, sc->data, sc->pt, sc->rparams);

	if (dir & SDP_SENDONLY)
		err |= video_encoder_set(v, sc->data, sc->pt, sc->params);

	if (err) {
		MDT_WARN("video: start error (%m)\n", err);
		return err;
	}

	if (dir & SDP_RECVONLY)
		mdt_stream_enable_rx(v->strm, true);
	else
		mdt_stream_enable_rx(v->strm, false);

	if (dir & SDP_SENDONLY)
		mdt_stream_enable_tx(v->strm, true);
	else
		mdt_stream_enable_tx(v->strm, false);

	return 0;
}


int mdt_video_stop(struct mdt_video *v)
{
	if (!v)
		return EINVAL;

	mtx_lock(&v->lock_enc);
	v->enc = mem_deref(v->enc);
	v->vc_tx = NULL;
	v->pt_tx = -1;
	mtx_unlock(&v->lock_enc);

	v->dec = mem_deref(v->dec);
	v->vc_rx = NULL;
	v->pt_rx = -1;

	return 0;
}


int mdt_video_set_enabled(struct mdt_video *v, bool enabled)
{
	if (!v)
		return EINVAL;

	v->enabled = enabled;
	mdt_stream_set_ldir(v->strm, enabled ? SDP_SENDRECV : SDP_INACTIVE);

	if (!enabled)
		(void)mdt_video_stop(v);

	return 0;
}


/* ── Frame push (camera thread) / keyframe / frame handler ────────────── */

int mdt_video_push_frame(struct mdt_video *v,
			 const uint8_t *y, const uint8_t *u, const uint8_t *vv,
			 uint32_t stride_y, uint32_t stride_u,
			 uint32_t stride_v,
			 uint32_t w, uint32_t h, uint64_t ts_us)
{
	struct vidframe frame;
	int err;

	if (!v || !y || !u || !vv || !w || !h)
		return EINVAL;

	/* not ready (no encoder yet, or video off): drop the frame */
	if (!v->enabled || !v->enc || !v->vc_tx)
		return 0;

	memset(&frame, 0, sizeof(frame));
	frame.fmt         = VID_FMT_YUV420P;
	frame.size.w      = w;
	frame.size.h      = h;
	frame.data[0]     = (uint8_t *)y;
	frame.data[1]     = (uint8_t *)u;
	frame.data[2]     = (uint8_t *)vv;
	frame.linesize[0] = stride_y;
	frame.linesize[1] = stride_u;
	frame.linesize[2] = stride_v;

	mtx_lock(&v->lock_enc);
	err = v->vc_tx->ench(v->enc, v->picup, &frame, ts_us);
	v->picup = false;
	if (!err)
		++v->frames_tx;
	mtx_unlock(&v->lock_enc);

	return err;
}


int mdt_video_request_keyframe(struct mdt_video *v)
{
	if (!v)
		return EINVAL;

	v->picup = true;
	return 0;
}


void mdt_video_set_frame_handler(struct mdt_video *v,
				 mdt_video_frame_h *frameh, void *arg)
{
	if (!v)
		return;

	v->frameh = frameh;
	v->frame_arg = arg;
}


#else /* !SOFTSTUDIO_VIDEO */

typedef int ss_video_disabled;  /* keep the TU non-empty when video is off */

#endif /* SOFTSTUDIO_VIDEO */
