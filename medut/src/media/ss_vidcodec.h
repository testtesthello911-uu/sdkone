/**
 * @file ss_vidcodec.h  SoftStudio: video codec interface + registry
 * (the baresip vidcodec API, re-implemented for Medut).
 *
 * The ported VP8/VP9 codecs (ss_vp8_*.c, ss_vp9_*.c, adapted from
 * baresip 4.13.0 modules/vp8 and modules/vp9, BSD-3-Clause) and
 * ss_video.c use baresip's vidcodec interface — but NEITHER libre
 * NOR Medut provides it.  Verified 2026-11-25: the only "vidcodec"
 * hit in the whole pinned libre tree (fd6c71be) is rem_flv.h
 * (unrelated), and Medut has no vidcodec registry either.  Without
 * this header the video code would not compile at all (undefined
 * `struct vidcodec`, `vidcodec_register`, `videnc_packet_h`, ...).
 *
 * This header defines the interface, modelled on baresip 4.13.0
 * include/baresip.h, and ss_vidcodec.c implements the registry as
 * a plain libre list (ss_video.c owns the list; see ss_video.h
 * ss_vidcodecl()).  The codec files only depend on libre (re.h /
 * rem.h: vidframe, sdp_format, mbuf, rtp_header) and libvpx.
 * `struct video` is the opaque cookie the encoder's packet handler
 * receives back — in SoftStudio it is always the
 * `struct mdt_video *` of ss_video.c, cast to it.
 *
 * Selection rule: the registry is searched by codec NAME, and the
 * FIRST match with an encoder (or decoder) wins.  The software
 * VP8/VP9 are registered first (append); the hardware module
 * (ss_hw_video.c) PREPENDS its codecs, so a hardware codec wins
 * over the software one with the same name when the device reports
 * it — the SDP offer in mdt_video_alloc() looks the codecs up by
 * name instead of using the software statics directly.
 */

#ifndef SS_VIDCODEC_H
#define SS_VIDCODEC_H

#include <re.h>
#include <rem.h>

/* Opaque video cookie (see above) — never dereferenced by the codecs. */
struct video;

/* Opaque encoder/decoder state — each codec module defines its own. */
struct videnc_state;
struct viddec_state;

/* Forward declarations: the typedefs below use these tags before
 * their definitions further down this header — without these the
 * tags would be prototype-scoped and the types would not match
 * (patch #12). */
struct vidcodec;
struct vidpacket;
struct viddec_packet;

/* Encoder packet handler: one RTP packet's worth of payload.
 * marker = last packet of the frame, rtp_ts = RTP timestamp,
 * hdr = codec payload descriptor, pld = bitstream fragment. */
typedef int (videnc_packet_h)(bool marker, uint64_t rtp_ts,
			      const uint8_t *hdr, size_t hdr_len,
			      const uint8_t *pld, size_t pld_len,
			      const struct video *vid);

/* Frame packetizer: split one encoded frame into RTP packets
 * (calls the videnc_packet_h above per packet).  This is the
 * vidcodec's packetizeh — it is a DIFFERENT type from
 * videnc_packet_h (the per-packet callback). */
typedef int (videnc_packetize_h)(struct videnc_state *ves,
				 const struct vidpacket *packet);

/* Encoder parameters (set by ss_video.c per call). */
struct videnc_param {
	uint32_t bitrate;   /* encoder bitrate [bit/s] */
	uint32_t pktsize;   /* max RTP packet size [bytes] */
	double   fps;       /* video framerate */
	uint32_t max_fs;    /* maximum frame size (macroblocks) */
};

/* One encoded packet, handed to the codec's packetize handler. */
struct vidpacket {
	const uint8_t *buf;
	size_t size;
	uint64_t timestamp;  /* timebase units (SS_VIDEO_TIMEBASE) */
};

/* One received RTP packet, handed to the codec's decode handler. */
struct viddec_packet {
	struct mbuf *mb;
	const struct rtp_header *hdr;
	uint64_t timestamp;  /* timebase units (SS_VIDEO_TIMEBASE) */
	bool intra;          /* set by the decoder: this packet starts
			      * a keyframe (baresip field; the video
			      * layer does not read it) */
	/* Attempt-9 diagnostics (filled by dech on every call; the
	 * video layer counts them — the dech's silent drops (return 0
	 * with no frame) are otherwise indistinguishable from
	 * "accumulating a multi-packet frame"). */
	bool diag_start;     /* this packet starts a frame
			      * (hdr.start && partid==0 for VP8,
			      * hdr.b for VP9) */
	bool diag_started;   /* decoder has a started frame after
			      * this packet (vds->started) */
	int  diag_drop;      /* 0 = accepted; else VIDDEC_DIAG_* */
};

/* Why a packet was dropped inside dech (viddec_packet.diag_drop). */
enum viddec_diag {
	VIDDEC_DIAG_NONE = 0,        /* accepted (accumulating / frame) */
	VIDDEC_DIAG_NOT_STARTED,     /* dropped: no keyframe start seen */
	VIDDEC_DIAG_SEQ_GAP,         /* dropped: sequence gap, resync */
	VIDDEC_DIAG_HDR_ERR,         /* hdr_decode failed (EBADMSG) */
	VIDDEC_DIAG_EPROTO,          /* vpx decode error (EPROTO) */
};

typedef int (videnc_update_h)(struct videnc_state **vesp,
			      const struct vidcodec *vc,
			      struct videnc_param *prm, const char *fmtp,
			      videnc_packet_h *pkth,
			      const struct video *vid);
typedef int (videnc_h)(struct videnc_state *ves, bool update,
		       const struct vidframe *frame, uint64_t timestamp);
typedef int (viddec_update_h)(struct viddec_state **vdsp,
			      const struct vidcodec *vc, const char *fmtp,
			      const struct video *vid);
typedef int (viddec_h)(struct viddec_state *vds, struct vidframe *frame,
		       struct viddec_packet *pkt);

/* A video codec: one entry in the registry.  `le` is the list
 * element (set by vidcodec_register); `variant` is unused by
 * SoftStudio (NULL).  A codec with encupdh == NULL is decode-only
 * (offered recvonly); with decupdh == NULL it is encode-only. */
struct vidcodec {
	struct le le;
	const char *name;             /* e.g. "VP8", "H264", "AV1" */
	const char *variant;
	videnc_update_h *encupdh;
	videnc_h *ench;
	viddec_update_h *decupdh;
	viddec_h *dech;
	sdp_fmtp_enc_h *fmtp_ench;
	videnc_packetize_h *packetizeh;
};

/* Registry (ss_vidcodec.c): append, find by name, find the first
 * entry with that name that has an encoder / decoder.  Prepend
 * (for the hardware codecs — the first entry wins). */
void vidcodec_register(struct list *vidcodecl, struct vidcodec *vc);
void vidcodec_register_first(struct list *vidcodecl, struct vidcodec *vc);
struct vidcodec *vidcodec_find(const struct list *vidcodecl,
			       const char *name, const char *variant);
struct vidcodec *vidcodec_find_encoder(const struct list *vidcodecl,
				       const char *name);
struct vidcodec *vidcodec_find_decoder(const struct list *vidcodecl,
				       const char *name);

/* Timestamp helpers (ported from baresip src/vidutil.c). */
uint64_t ss_video_calc_rtp_ts(uint64_t timestamp);
uint64_t ss_video_calc_tb_ts(uint64_t rtp_ts);

/* Video clock: RTP 90000 Hz, timebase 1 000 000 (microseconds). */
enum {
	SS_VIDEO_TIMEBASE = 1000000U,
	SS_VIDEO_SRATE    = 90000U,
	SS_VIDEO_PKT_SIZE = 1280,     /* max RTP packet size [bytes] */
	SS_VIDEO_BITRATE  = 512000,   /* default encoder bitrate [bit/s] */
	SS_VIDEO_FPS      = 30,       /* default encoder framerate */
	SS_VIDEO_PT_VP8   = 96,       /* payload type: VP8  */
	SS_VIDEO_PT_VP9   = 97,       /* payload type: VP9  */
	SS_VIDEO_PT_H264  = 98,       /* payload type: H.264 (hardware) */
	SS_VIDEO_PT_AV1   = 99,       /* payload type: AV1 (hardware) */
};

#endif
