/**
 * @file ss_video.h  SoftStudio: video calling on Medut (VP8/VP9).
 *
 * A second mdt_stream of type MDT_MEDIA_VIDEO is allocated per call
 * (see mdt_call_streams_alloc), with its own RTP/RTCP sockets, ICE and
 * DTLS sessions — exactly like the audio stream.  The video codecs are
 * the ported baresip VP8/VP9 modules (ss_vp8_*.c, ss_vp9_*.c) registered
 * on libre's vidcodec registry; the TX path pushes I420 frames from the
 * Java VideoCamera through JNI, the RX path delivers decoded vidframes
 * to the frame handler (JNI → VideoFrameListener / Surface).
 *
 * The video stream is found from a call via mdt_call_video() (call.c);
 * this header only declares the video object and its operations.
 */

#ifndef SS_VIDEO_H
#define SS_VIDEO_H

#include <re.h>
#include <rem.h>
#include "mdt_media.h"

struct mdt_video;

/** A decoded video frame, delivered while the callback runs (the
 *  vidframe points at the decoder's internal buffers — copy it if it
 *  must outlive the call). */
typedef void (mdt_video_frame_h)(const struct vidframe *frame,
				 uint64_t ts_us, void *arg);

/* Global switch: false = no video stream is ever allocated (OFF build
 * and the ss_video=off workflow).  Default true. */
void ss_video_set_enabled(bool enabled);
bool ss_video_enabled(void);

/* Preferred video codec for the SDP offer ORDER ("VP8" default, or
 * "VP9").  Only the order changes: both codecs stay offered, PT96=VP8
 * / PT97=VP9 never move, and the peer's answer still decides the
 * negotiated codec (mdt_video_update resolves enc/dec by negotiated
 * name, so a peer that answers VP9 gets VP9 both ways).  Set before
 * the first call; calls already placed keep their offer. */
int  ss_video_set_preferred_codec(const char *name);
const char *ss_video_preferred_codec(void);

/* SoftStudio vidcodec registry for VP8/VP9 (+ H.264/AV1 when the
 * hardware module registers them) — ss_vidcodec.{c,h}; ss_video.c
 * owns the list. */
struct list *ss_vidcodecl(void);

/* Allocate the video stream for a call (mirrors mdt_audio_alloc).
 * Returns 0 with *vp == NULL when video is disabled — the caller
 * treats that as "no video", not an error. */
int mdt_video_alloc(struct mdt_video **vp, struct list *streaml,
		    const struct mdt_stream_param *prm,
		    const struct mdt_config *cfg,
		    struct sdp_session *sdp_sess,
		    const struct mdt_mnat *mnat,
		    struct mdt_mnat_sess *mnats,
		    const struct mdt_menc *menc,
		    struct mdt_menc_sess *mencs,
		    bool offerer, void *arg);

/* Negotiate the video codec from the remote SDP (called on every SDP
 * update: answer, re-INVITE, DTLS-secure, MNAT-connected). */
int mdt_video_update(struct mdt_video *v);

/* Tear down encoder/decoder (keeps the stream). */
int mdt_video_stop(struct mdt_video *v);

/* Mid-call toggle: sendrecv <-> inactive (takes effect on the next
 * re-INVITE — call mdt_call_set_video() for the full toggle). */
int mdt_video_set_enabled(struct mdt_video *v, bool enabled);
bool mdt_video_enabled(const struct mdt_video *v);

/* The RTP stream of a video object (NULL when no video). */
struct mdt_stream *mdt_video_strm(const struct mdt_video *v);

/* Push one I420 frame (planes y/u/v, strides, w x h, timestamp in
 * microseconds).  Drops the frame when no encoder is set or the
 * encoder is busy.  Called from the camera thread. */
int mdt_video_push_frame(struct mdt_video *v,
			 const uint8_t *y, const uint8_t *u, const uint8_t *vv,
			 uint32_t stride_y, uint32_t stride_u,
			 uint32_t stride_v,
			 uint32_t w, uint32_t h, uint64_t ts_us);

/* Force a keyframe on the next encoded frame. */
int mdt_video_request_keyframe(struct mdt_video *v);

/* Frame delivery (JNI video display). */
void mdt_video_set_frame_handler(struct mdt_video *v,
				 mdt_video_frame_h *frameh, void *arg);

/* Counters for tests / diagnostics. */
uint32_t mdt_video_frames_tx(const struct mdt_video *v);
uint32_t mdt_video_frames_rx(const struct mdt_video *v);
uint32_t mdt_video_packets_rx(const struct mdt_video *v);
uint32_t mdt_video_fir_count(const struct mdt_video *v);
uint32_t mdt_video_pli_count(const struct mdt_video *v);

/* Negotiated TX codec name ("VP8"/"VP9"/...), or NULL when no encoder
 * is set yet.  For tests / diagnostics (the CLI logs it). */
const char *mdt_video_tx_codec(const struct mdt_video *v);

/* Negotiated RX codec name, or NULL when no decoder is set yet.
 * Fallback for the CLI: after a video toggle (re-INVITE) the TX
 * encoder can read NULL at teardown while the decoder still knows
 * the codec (the peer's stream is VP9 and frames decode). */
const char *mdt_video_rx_codec(const struct mdt_video *v);

/* Attempt-9 diagnostic counters (TX path, RX path, decoder drops).
 * Filled by mdt_video_diag(); the video object also prints the same
 * numbers as one WARN line when it is destroyed, so they survive in
 * the engine log even if the caller never reads them. */
struct mdt_video_diag {
	uint32_t tx_pkts;        /* packets handed to mdt_stream_send */
	uint32_t tx_pkts_ok;     /* mdt_stream_send returned 0 */
	uint32_t tx_pkts_err;    /* mdt_stream_send returned an error */
	uint32_t tx_first_left;  /* attempt-10: payload bytes of the
				  * first TX packet (mbuf_get_left at
				  * send time — 0 means the payload
				  * never made it into the mbuf) */
	uint32_t tx_min_left;    /* attempt-10: minimum payload bytes
				  * over all TX packets */
	uint32_t rx_rtp_pkts;    /* packets reaching ss_video_rtp_handler */
	uint32_t rx_first_left;  /* attempt-10: payload bytes of the
				  * first packet reaching the RTP
				  * handler (0 = stripped in transit) */
	uint32_t rx_dech_frame;  /* dech returned a valid frame */
	uint32_t rx_dech_noframe;/* dech accepted the packet, no frame yet */
	uint32_t rx_dech_eproto; /* dech returned EPROTO (silent in log) */
	uint32_t rx_dech_err;    /* dech returned another error */
	uint32_t rx_start_pkts;  /* packets starting a frame */
	uint32_t rx_notstarted;  /* dropped: decoder not started */
	uint32_t rx_seqgap;      /* dropped: sequence gap, resync */
	uint32_t rx_no_decoder;  /* decode called with no decoder set */
	uint32_t rx_empty;       /* decode called with an empty mbuf */
	uint32_t rx_hdr_err;     /* hdr_decode failed (EBADMSG) */
	uint32_t frames_tx;
	uint32_t frames_rx;
	uint32_t packets_rx;
};
void mdt_video_diag(const struct mdt_video *v, struct mdt_video_diag *d);

#endif
