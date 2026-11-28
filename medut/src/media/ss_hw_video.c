/**
 * @file ss_hw_video.c  SoftStudio: hardware video encode/decode
 * (Android MediaCodec, AMediaCodec NDK API 21+).  See ss_hw_video.h.
 *
 * One vidcodec per hardware codec (VP8/VP9/H.264/AV1), registered
 * only for the codecs the device reports.  The encoder takes I420
 * frames (the same frames the software encoder takes), the decoder
 * delivers I420 vidframes (the same the software decoder delivers)
 * — so the rest of the video layer (ss_video.c, the JNI, the
 * camera) does not know or care which backend encoded a frame.
 *
 * Packetization (TX): VP8/VP9 reuse the software modules' payload
 * descriptors (mirrored here, not shared — the software files are
 * static); H.264 uses FU-A (RFC 6184); AV1 uses OBU aggregation
 * with fragmentation (RFC 8785 §4.2/§4.4).  Depacketization (RX)
 * is the mirror image, reassembling a frame before it is queued
 * to the decoder.
 *
 * H.264 SPS/PPS: the SDP fmtp carries only profile-level-id (the
 * SPS/PPS do not exist yet at offer time); the encoder stores the
 * codec-config buffer's SPS/PPS and prepends them as single NALs
 * to the first keyframe, and the decoder accepts them in-band
 * (or from the peer's sprop-parameter-sets fmtp, parsed into
 * csd-0/csd-1 at configure time).
 *
 * Built only when SOFTSTUDIO_HW_VIDEO is defined; each codec is
 * additionally gated by its own define (SOFTSTUDIO_VIDEO_VP8 /
 * VIDEO_VP9 / H264 / AV1).  On a device with no hardware codec
 * the probe returns 0 and nothing registers — the software
 * VP8/VP9 are used instead.
 */

#include <stdlib.h>
#include <string.h>
#include <re.h>
#include <rem.h>
#include "ss_vidcodec.h"
#include "ss_video.h"
#include "ss_hw_video.h"

#ifdef SOFTSTUDIO_HW_VIDEO
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>

/* Color formats (Android framework constants — the NDK headers do
 * not define them; these values are stable since API 16). */
#define SS_HW_YUV420_PLANAR     19   /* COLOR_FormatYUV420Planar */
#define SS_HW_YUV420_SEMIPLANAR 21   /* COLOR_FormatYUV420SemiPlanar */
#define SS_HW_YUV420_FLEXIBLE   0x7F420888

/* AMediaCodec buffer flags. */
#define SS_HW_FLAG_KEY_FRAME    1
#define SS_HW_FLAG_CODEC_CONFIG 2

enum ss_hw_codec {
	SS_HW_CODEC_VP8 = 0,
	SS_HW_CODEC_VP9,
	SS_HW_CODEC_H264,
	SS_HW_CODEC_AV1,
	SS_HW_CODEC_N
};

static const struct {
	const char *name;   /* SDP name */
	const char *mime;
	uint32_t mask;
} ss_hw_codecs[SS_HW_CODEC_N] = {
	[SS_HW_CODEC_VP8]  = { "VP8",  "video/x-vnd.on2.vp8", SS_HW_VP8 },
	[SS_HW_CODEC_VP9]  = { "VP9",  "video/x-vnd.on2.vp9", SS_HW_VP9 },
	[SS_HW_CODEC_H264] = { "H264", "video/avc",           SS_HW_H264 },
	[SS_HW_CODEC_AV1]  = { "AV1",  "video/av01",          SS_HW_AV1 },
};

static uint32_t s_registered;   /* mask of the codecs registered */
static bool s_registered_done;


/* ── Probe + register ─────────────────────────────────────────────────── */

/* Probe one codec: it counts only when BOTH an encoder and a
 * decoder exist for its MIME type. */
static uint32_t ss_hw_probe_one(int codec_id)
{
	AMediaCodec *enc, *dec;

	enc = AMediaCodec_createEncoderByType(ss_hw_codecs[codec_id].mime);
	if (!enc)
		return 0;
	AMediaCodec_delete(enc);

	dec = AMediaCodec_createDecoderByType(ss_hw_codecs[codec_id].mime);
	if (!dec)
		return 0;
	AMediaCodec_delete(dec);

	return ss_hw_codecs[codec_id].mask;
}


uint32_t ss_hw_video_probe(void)
{
	uint32_t mask = 0;

	/* Each codec is probed only when it is in the build (its
	 * SOFTSTUDIO_* define) — a codec that is off must never be
	 * reported or registered. */
#ifdef SOFTSTUDIO_VIDEO_VP8
	mask |= ss_hw_probe_one(SS_HW_CODEC_VP8);
#endif
#ifdef SOFTSTUDIO_VIDEO_VP9
	mask |= ss_hw_probe_one(SS_HW_CODEC_VP9);
#endif
#ifdef SOFTSTUDIO_H264
	mask |= ss_hw_probe_one(SS_HW_CODEC_H264);
#endif
#ifdef SOFTSTUDIO_AV1
	mask |= ss_hw_probe_one(SS_HW_CODEC_AV1);
#endif

	return mask;
}


uint32_t ss_hw_video_registered(void)
{
	return s_registered;
}


/* ── Encoder state ────────────────────────────────────────────────────── */

struct videnc_state {
	AMediaCodec *codec;
	videnc_packet_h *pkth;
	const struct video *vid;
	uint32_t pktsize;
	uint32_t bitrate;
	uint32_t fps;
	uint32_t w, h;
	int32_t stride;             /* input buffer stride (0 = w) */
	int32_t slice_h;            /* input buffer slice height (0 = h) */
	uint16_t picid;
	bool started;
	int codec_id;
	/* H.264: SPS/PPS from the codec-config buffer, prepended to
	 * the first keyframe as single NALs. */
	uint8_t *sps, *pps;
	size_t sps_len, pps_len;
	bool sps_pps_sent;
};


static void enc_destructor(void *arg)
{
	struct videnc_state *enc = arg;

	if (enc->codec) {
		AMediaCodec_stop(enc->codec);
		AMediaCodec_delete(enc->codec);
	}
	mem_deref(enc->sps);
	mem_deref(enc->pps);
}


static int enc_open(struct videnc_state *enc, const struct vidsz *size)
{
	AMediaFormat *fmt;
	media_status_t st;
	int32_t stride = 0, slice_h = 0;

	if (enc->codec) {
		AMediaCodec_stop(enc->codec);
		AMediaCodec_delete(enc->codec);
		enc->codec = NULL;
	}

	enc->codec = AMediaCodec_createEncoderByType(
		ss_hw_codecs[enc->codec_id].mime);
	if (!enc->codec)
		return ENODEV;

	fmt = AMediaFormat_new();
	if (!fmt) {
		AMediaCodec_delete(enc->codec);
		enc->codec = NULL;
		return ENOMEM;
	}

	AMediaFormat_setString(fmt, "mime",
			       ss_hw_codecs[enc->codec_id].mime);
	AMediaFormat_setInt32(fmt, "width", (int32_t)size->w);
	AMediaFormat_setInt32(fmt, "height", (int32_t)size->h);
	AMediaFormat_setInt32(fmt, "color-format", SS_HW_YUV420_PLANAR);
	AMediaFormat_setInt32(fmt, "bitrate", (int32_t)enc->bitrate);
	AMediaFormat_setInt32(fmt, "frame-rate", (int32_t)enc->fps);
	AMediaFormat_setInt32(fmt, "i-frame-interval", 2);

	st = AMediaCodec_configure(enc->codec, fmt, NULL, NULL,
				   AMEDIACODEC_CONFIGURE_FLAG_ENCODE);
	AMediaFormat_delete(fmt);
	if (st != AMEDIA_OK) {
		AMediaCodec_delete(enc->codec);
		enc->codec = NULL;
		return EINVAL;
	}

	st = AMediaCodec_start(enc->codec);
	if (st != AMEDIA_OK) {
		AMediaCodec_delete(enc->codec);
		enc->codec = NULL;
		return EINVAL;
	}

	/* The encoder's output format carries the input buffer's
	 * stride / slice-height (documented NDK behaviour); fall
	 * back to w/h when the keys are absent. */
	fmt = AMediaCodec_getOutputFormat(enc->codec);
	if (fmt) {
		(void)AMediaFormat_getInt32(fmt, "stride", &stride);
		(void)AMediaFormat_getInt32(fmt, "slice-height", &slice_h);
		AMediaFormat_delete(fmt);
	}
	enc->stride  = stride  > 0 ? stride  : (int32_t)size->w;
	enc->slice_h = slice_h > 0 ? slice_h : (int32_t)size->h;
	enc->w = size->w;
	enc->h = size->h;
	enc->started = true;

	return 0;
}


/* ── Packetizers (TX) ─────────────────────────────────────────────────── */

/* VP8 payload descriptor (mirrors ss_vp8_encode.c hdr_encode):
 * 4 bytes: X=1, N=noref, S=start, PartID=0; 15-bit PictureID. */
static int pkt_vp8(struct videnc_state *enc, bool marker, const uint8_t *buf,
		   size_t len, uint64_t rtp_ts)
{
	uint8_t hdr[4];
	bool start = true;
	size_t maxlen = enc->pktsize - sizeof(hdr);
	int err = 0;
	bool key = false;

	/* The first byte of a VP8 frame: bit 0 = keyframe. */
	if (len > 0)
		key = (buf[0] & 1) == 0;

	while (len > maxlen) {
		hdr[0] = 1 << 7 | (key ? 0 : 1) << 5 | (start ? 1 : 0) << 4;
		hdr[1] = 1 << 7;
		hdr[2] = 1 << 7 | (uint8_t)(enc->picid >> 8 & 0x7f);
		hdr[3] = (uint8_t)(enc->picid & 0xff);
		err |= enc->pkth(false, rtp_ts, hdr, sizeof(hdr),
				 buf, maxlen, enc->vid);
		buf += maxlen;
		len -= maxlen;
		start = false;
	}

	hdr[0] = 1 << 7 | (key ? 0 : 1) << 5 | (start ? 1 : 0) << 4;
	hdr[1] = 1 << 7;
	hdr[2] = 1 << 7 | (uint8_t)(enc->picid >> 8 & 0x7f);
	hdr[3] = (uint8_t)(enc->picid & 0xff);
	err |= enc->pkth(marker, rtp_ts, hdr, sizeof(hdr), buf, len,
			 enc->vid);
	++enc->picid;

	return err;
}


/* VP9 payload descriptor (mirrors ss_vp9_encode.c hdr_encode):
 * 3 bytes: I=1, P=start, B=end; 15-bit PictureID. */
static int pkt_vp9(struct videnc_state *enc, bool marker, const uint8_t *buf,
		   size_t len, uint64_t rtp_ts)
{
	uint8_t hdr[3];
	bool start = true;
	size_t maxlen = enc->pktsize - sizeof(hdr);
	int err = 0;

	while (len > maxlen) {
		hdr[0] = 1 << 7 | (start ? 1 : 0) << 3;
		hdr[1] = 1 << 7 | (uint8_t)(enc->picid >> 8 & 0x7f);
		hdr[2] = (uint8_t)(enc->picid & 0xff);
		err |= enc->pkth(false, rtp_ts, hdr, sizeof(hdr),
				 buf, maxlen, enc->vid);
		buf += maxlen;
		len -= maxlen;
		start = false;
	}

	hdr[0] = 1 << 7 | (start ? 1 : 0) << 3 | 1 << 2;
	hdr[1] = 1 << 7 | (uint8_t)(enc->picid >> 8 & 0x7f);
	hdr[2] = (uint8_t)(enc->picid & 0xff);
	err |= enc->pkth(marker, rtp_ts, hdr, sizeof(hdr), buf, len,
			 enc->vid);
	++enc->picid;

	return err;
}


/* H.264 (RFC 6184): one NAL per packet when it fits; FU-A
 * fragmentation otherwise.  `buf` holds one or more Annex B NALs
 * (00 00 00 01 + NAL); each NAL is packetized in turn. */
static int pkt_h264_nal(struct videnc_state *enc, bool marker,
			const uint8_t *nal, size_t len, uint64_t rtp_ts)
{
	uint8_t nal_hdr = nal[0];
	uint8_t nal_type = nal_hdr & 0x1f;
	size_t maxlen = enc->pktsize;
	int err = 0;

	if (len <= maxlen) {
		return enc->pkth(marker, rtp_ts, NULL, 0, nal, len,
				 enc->vid);
	}

	/* FU-A: indicator (F + NRI + type 28) + header (S/E/R + type). */
	{
		uint8_t fu[2];
		const uint8_t *p = nal + 1;
		size_t left = len - 1;
		bool start = true;
		size_t chunk = maxlen - sizeof(fu);

		while (left > chunk) {
			fu[0] = (nal_hdr & 0xe0) | 28;
			fu[1] = (start ? 0x80 : 0x00) | nal_type;
			err |= enc->pkth(false, rtp_ts, fu, sizeof(fu),
					 p, chunk, enc->vid);
			p += chunk;
			left -= chunk;
			start = false;
		}

		fu[0] = (nal_hdr & 0xe0) | 28;
		fu[1] = 0x40 | (start ? 0x80 : 0x00) | nal_type;
		err |= enc->pkth(marker, rtp_ts, fu, sizeof(fu),
				 p, left, enc->vid);
	}

	return err;
}


static int pkt_h264(struct videnc_state *enc, bool marker, const uint8_t *buf,
		    size_t len, uint64_t rtp_ts)
{
	size_t off = 0;
	int err = 0;

	/* Split the Annex B stream into NALs. */
	while (off + 4 <= len) {
		size_t sc = 4;   /* start-code length */
		size_t next;
		size_t nal_len;

		if (buf[off] != 0 || buf[off + 1] != 0 ||
		    buf[off + 2] != 0 || buf[off + 3] != 1) {
			/* No start code at this offset — treat the rest
			 * as one NAL (some encoders omit the first one). */
			if (off == 0)
				return pkt_h264_nal(enc, marker, buf, len,
						    rtp_ts);
			break;
		}

		/* Find the next start code. */
		next = off + 4;
		while (next + 4 <= len &&
		       !(buf[next] == 0 && buf[next + 1] == 0 &&
			 buf[next + 2] == 0 && buf[next + 3] == 1))
			++next;
		nal_len = (next + 4 <= len ? next : len) - (off + 4);

		/* The marker bit belongs to the last NAL of the frame. */
		err |= pkt_h264_nal(enc,
				    marker && (next + 4 > len),
				    buf + off + 4, nal_len, rtp_ts);
		off = next;
		(void)sc;
	}

	return err;
}


/* AV1 (RFC 8785): OBU aggregation.  `buf` holds one or more OBUs
 * in low-overhead bitstream format (OBU header + LEB128 size +
 * payload).  One OBU per packet when it fits; a large OBU is
 * fragmented (first fragment Z=0/W=1, middle Z=1/W=1, last
 * Z=1/W=0). */
static size_t av1_leb128(const uint8_t *p, size_t max, uint64_t *val)
{
	size_t i = 0;
	uint64_t v = 0;
	unsigned shift = 0;

	while (i < max) {
		uint8_t b = p[i++];
		v |= (uint64_t)(b & 0x7f) << shift;
		if (!(b & 0x80))
			break;
		shift += 7;
		if (shift > 56)
			return 0;
	}
	if (val)
		*val = v;
	return i;
}


static int pkt_av1_obu(struct videnc_state *enc, bool marker,
		       const uint8_t *obu, size_t len, uint64_t rtp_ts)
{
	size_t maxlen = enc->pktsize - 1;   /* 1 byte aggregation header */
	uint8_t aggr;
	int err = 0;

	if (len <= maxlen) {
		/* One OBU: Z=0, W=0, N=0, w=1 (OBU count, libre re_av1.h:
		 * w is the NUMBER of OBU elements, not count-1). */
		aggr = 1 << 4;
		return enc->pkth(marker, rtp_ts, &aggr, 1, obu, len,
				 enc->vid);
	}

	/* Fragmented OBU: the first fragment carries the OBU header
	 * (it is part of `obu`); continuation fragments carry payload
	 * only.  The OBU header is the first byte + the LEB128 size,
	 * so the first fragment must include at least those. */
	{
		size_t hdr_len = 1 + av1_leb128(obu + 1, len - 1, NULL);
		const uint8_t *p = obu + hdr_len;
		size_t left = len - hdr_len;
		size_t chunk = maxlen - hdr_len;
		bool first = true;

		while (left > chunk) {
			/* W=1 (+Z when continuing), w=1. */
			aggr = first ? (1 << 6 | 1 << 4)
				     : (1 << 7 | 1 << 6 | 1 << 4);
			if (first) {
				err |= enc->pkth(false, rtp_ts, &aggr, 1,
						 obu, hdr_len + chunk,
						 enc->vid);
			} else {
				err |= enc->pkth(false, rtp_ts, &aggr, 1,
						 p, chunk, enc->vid);
			}
			p += chunk;
			left -= chunk;
			first = false;
			chunk = maxlen;
		}

		aggr = 1 << 7 | 1 << 4;   /* Z=1, W=0, w=1: last fragment */
		err |= enc->pkth(marker, rtp_ts, &aggr, 1, p, left,
				 enc->vid);
	}

	return err;
}


static int pkt_av1(struct videnc_state *enc, bool marker, const uint8_t *buf,
		   size_t len, uint64_t rtp_ts)
{
	size_t off = 0;
	int err = 0;

	while (off < len) {
		uint64_t obu_len = 0;
		size_t leb;
		size_t total;

		if (off + 2 > len)
			return EPROTO;
		leb = av1_leb128(buf + off + 1, len - off - 1, &obu_len);
		if (!leb || obu_len > len - off - 1 - leb)
			return EPROTO;
		total = 1 + leb + (size_t)obu_len;

		/* The marker bit belongs to the last OBU of the frame. */
		err |= pkt_av1_obu(enc,
				   marker && (off + total >= len),
				   buf + off, total, rtp_ts);
		off += total;
	}

	return err;
}


/* Drain the encoder's output buffers and packetize each frame. */
static int enc_drain(struct videnc_state *enc, uint64_t rtp_ts)
{
	int err = 0;

	for (;;) {
		AMediaCodecBufferInfo info;
		ssize_t idx = AMediaCodec_dequeueOutputBuffer(enc->codec,
							      &info, 0);
		uint8_t *out;
		size_t out_size;

		if (idx < 0)
			break;   /* TRY_AGAIN_LATER or config change */

		out = AMediaCodec_getOutputBuffer(enc->codec, (size_t)idx,
						 &out_size);
		if (!out || info.size <= 0) {
			AMediaCodec_releaseOutputBuffer(enc->codec,
						       (size_t)idx, false);
			continue;
		}

		if (info.flags & SS_HW_FLAG_CODEC_CONFIG) {
			/* H.264 SPS/PPS (Annex B): store for the first
			 * keyframe; do not packetize as a frame. */
			if (enc->codec_id == SS_HW_CODEC_H264) {
				/* Split the config buffer into NALs. */
				size_t off = 0;
				while (off + 4 <= (size_t)info.size) {
					size_t next = off + 4;
					uint8_t type;
					if (out[off] != 0 || out[off + 1] != 0 ||
					    out[off + 2] != 0 || out[off + 3] != 1)
						break;
					while (next + 4 <= (size_t)info.size &&
					       !(out[next] == 0 && out[next + 1] == 0 &&
						 out[next + 2] == 0 && out[next + 3] == 1))
						++next;
					type = out[off + 4] & 0x1f;
					if (type == 7 && !enc->sps) {
						enc->sps_len = (next + 4 <= (size_t)info.size ? next : (size_t)info.size) - (off + 4);
						enc->sps = mem_alloc(enc->sps_len, NULL);
						if (enc->sps)
							memcpy(enc->sps, out + off + 4, enc->sps_len);
					} else if (type == 8 && !enc->pps) {
						enc->pps_len = (next + 4 <= (size_t)info.size ? next : (size_t)info.size) - (off + 4);
						enc->pps = mem_alloc(enc->pps_len, NULL);
						if (enc->pps)
							memcpy(enc->pps, out + off + 4, enc->pps_len);
					}
					off = next;
				}
			}
			AMediaCodec_releaseOutputBuffer(enc->codec,
						       (size_t)idx, false);
			continue;
		}

		/* First keyframe: prepend SPS/PPS (H.264) so a peer
		 * whose decoder has no sprop-parameter-sets still
		 * decodes the first frame. */
		if ((info.flags & SS_HW_FLAG_KEY_FRAME) &&
		    enc->codec_id == SS_HW_CODEC_H264 &&
		    !enc->sps_pps_sent && enc->sps && enc->pps) {
			err |= pkt_h264_nal(enc, false, enc->sps,
					    enc->sps_len, rtp_ts);
			err |= pkt_h264_nal(enc, false, enc->pps,
					    enc->pps_len, rtp_ts);
			enc->sps_pps_sent = true;
		}

		switch (enc->codec_id) {
		case SS_HW_CODEC_VP8:
			err |= pkt_vp8(enc, true, out, (size_t)info.size,
				       rtp_ts);
			break;
		case SS_HW_CODEC_VP9:
			err |= pkt_vp9(enc, true, out, (size_t)info.size,
				       rtp_ts);
			break;
		case SS_HW_CODEC_H264:
			err |= pkt_h264(enc, true, out, (size_t)info.size,
					rtp_ts);
			break;
		case SS_HW_CODEC_AV1:
			err |= pkt_av1(enc, true, out, (size_t)info.size,
				       rtp_ts);
			break;
		default:
			err = ENOTSUP;
			break;
		}

		AMediaCodec_releaseOutputBuffer(enc->codec, (size_t)idx,
					       false);
		if (err)
			break;
	}

	return err;
}


/* ── Encoder vidcodec callbacks ───────────────────────────────────────── */

static int hw_encode_update_id(struct videnc_state **vesp,
			       const struct vidcodec *vc,
			       struct videnc_param *prm, const char *fmtp,
			       videnc_packet_h *pkth, const struct video *vid,
			       int codec_id)
{
	struct videnc_state *enc;
	(void)vc;
	(void)fmtp;

	if (!vesp || !prm || !pkth)
		return EINVAL;
	if (prm->pktsize < 64)
		return EINVAL;

	enc = mem_zalloc(sizeof(*enc), enc_destructor);
	if (!enc)
		return ENOMEM;

	enc->pkth = pkth;
	enc->vid = vid;
	enc->pktsize = prm->pktsize;
	enc->bitrate = prm->bitrate;
	enc->fps = prm->fps > 0 ? (uint32_t)prm->fps : SS_VIDEO_FPS;
	enc->codec_id = codec_id;
	*vesp = (struct videnc_state *)enc;

	return 0;
}


static int hw_encode(struct videnc_state *ves, bool update,
		     const struct vidframe *frame, uint64_t timestamp)
{
	struct videnc_state *enc = ves;
	uint64_t rtp_ts;
	ssize_t idx;
	uint8_t *in;
	size_t in_size;
	int err = 0;

	if (!enc || !frame || frame->fmt != VID_FMT_YUV420P)
		return EINVAL;
	if (enc->codec_id < 0)
		return ENOTSUP;

	if (!enc->started || enc->w != frame->size.w ||
	    enc->h != frame->size.h) {
		err = enc_open(enc, &frame->size);
		if (err)
			return err;
	}

	/* update (forced keyframe): AMediaCodec_setParameters is
	 * API 26+ and minSdk is 24 — and __builtin_available does
	 * NOT suppress the NDK 25 availability error (proven with a
	 * minimal test), so the HW backend has no forced-keyframe
	 * call.  The encoder's i-frame-interval=2 produces a
	 * keyframe at most 2 s away, which is the forced-keyframe
	 * path here (a mid-call video toggle waits <= 2 s for the
	 * peer's decoder to resync). */
	(void)update;

	/* Feed the I420 frame to the encoder (drop it when no input
	 * buffer is free — the camera thread is already background,
	 * same effect as the software encoder's skipc). */
	idx = AMediaCodec_dequeueInputBuffer(enc->codec, 1000);
	if (idx < 0)
		return 0;

	in = AMediaCodec_getInputBuffer(enc->codec, (size_t)idx, &in_size);
	if (!in)
		return 0;

	{
		/* Copy Y/U/V row by row with the encoder's stride. */
		uint32_t w = frame->size.w, h = frame->size.h;
		uint32_t cw = w / 2, ch = h / 2;
		uint8_t *dst = in;
		const uint8_t *src;
		uint32_t y;
		size_t need = (size_t)enc->stride * enc->slice_h * 3 / 2;

		if (in_size < need)
			return 0;   /* input buffer too small: drop */

		src = frame->data[0];
		for (y = 0; y < h; y++) {
			memcpy(dst, src, w);
			dst += enc->stride;
			src += frame->linesize[0];
		}
		dst = in + (size_t)enc->stride * enc->slice_h;
		src = frame->data[1];
		for (y = 0; y < ch; y++) {
			memcpy(dst, src, cw);
			dst += enc->stride / 2;
			src += frame->linesize[1];
		}
		dst = in + (size_t)enc->stride * enc->slice_h +
			(size_t)(enc->stride / 2) * (enc->slice_h / 2);
		src = frame->data[2];
		for (y = 0; y < ch; y++) {
			memcpy(dst, src, cw);
			dst += enc->stride / 2;
			src += frame->linesize[2];
		}
	}

	(void)AMediaCodec_queueInputBuffer(enc->codec, (size_t)idx, 0,
					   (size_t)enc->stride * enc->slice_h * 3 / 2,
					   timestamp, 0);

	rtp_ts = ss_video_calc_rtp_ts(timestamp);
	err = enc_drain(enc, rtp_ts);

	return err;
}


/* ── Decoder state ────────────────────────────────────────────────────── */

struct viddec_state {
	AMediaCodec *codec;
	const struct video *vid;
	struct mbuf *acc;           /* accumulated bitstream, this frame */
	uint8_t *frame_buf;         /* decoded I420, owned by this state */
	size_t frame_cap;
	struct vidsz size;
	int codec_id;
	bool started;
	/* H.264: csd-0/csd-1 from the peer's sprop-parameter-sets. */
	uint8_t *csd0, *csd1;
	size_t csd0_len, csd1_len;
	/* AV1: the OBU fragment open across packets. */
	struct mbuf *frag;
	bool frag_open;
};


static void dec_destructor(void *arg)
{
	struct viddec_state *dec = arg;

	if (dec->codec) {
		AMediaCodec_stop(dec->codec);
		AMediaCodec_delete(dec->codec);
	}
	mem_deref(dec->acc);
	mem_deref(dec->frame_buf);
	mem_deref(dec->csd0);
	mem_deref(dec->csd1);
	mem_deref(dec->frag);
}


/* Tiny base64 decoder (for the H.264 sprop-parameter-sets fmtp). */
static int b64_val(int c)
{
	if (c >= 'A' && c <= 'Z') return c - 'A';
	if (c >= 'a' && c <= 'z') return c - 'a' + 26;
	if (c >= '0' && c <= '9') return c - '0' + 52;
	if (c == '+') return 62;
	if (c == '/') return 63;
	return -1;
}


static int b64_decode(const char *s, size_t len, uint8_t *out, size_t *outlen)
{
	size_t i = 0, o = 0;
	int v, n = 0;
	uint32_t acc = 0;

	for (i = 0; i < len; i++) {
		if (s[i] == '=')
			break;
		v = b64_val((unsigned char)s[i]);
		if (v < 0)
			continue;
		acc = (acc << 6) | (uint32_t)v;
		if (++n == 4) {
			out[o++] = (uint8_t)(acc >> 16);
			out[o++] = (uint8_t)(acc >> 8);
			out[o++] = (uint8_t)acc;
			n = 0;
			acc = 0;
		}
	}
	if (n == 2) {
		out[o++] = (uint8_t)(acc >> 4);
	} else if (n == 3) {
		out[o++] = (uint8_t)(acc >> 10);
		out[o++] = (uint8_t)(acc >> 2);
	}
	*outlen = o;
	return 0;
}


static int dec_open(struct viddec_state *dec, uint32_t w, uint32_t h)
{
	AMediaFormat *fmt;
	media_status_t st;

	if (dec->codec) {
		AMediaCodec_stop(dec->codec);
		AMediaCodec_delete(dec->codec);
		dec->codec = NULL;
	}

	dec->codec = AMediaCodec_createDecoderByType(
		ss_hw_codecs[dec->codec_id].mime);
	if (!dec->codec)
		return ENODEV;

	fmt = AMediaFormat_new();
	if (!fmt) {
		AMediaCodec_delete(dec->codec);
		dec->codec = NULL;
		return ENOMEM;
	}

	AMediaFormat_setString(fmt, "mime",
			       ss_hw_codecs[dec->codec_id].mime);
	AMediaFormat_setInt32(fmt, "width", (int32_t)w);
	AMediaFormat_setInt32(fmt, "height", (int32_t)h);
	AMediaFormat_setInt32(fmt, "color-format", SS_HW_YUV420_PLANAR);
	if (dec->csd0) {
		AMediaFormat_setBuffer(fmt, "csd-0", dec->csd0,
				       dec->csd0_len);
	}
	if (dec->csd1) {
		AMediaFormat_setBuffer(fmt, "csd-1", dec->csd1,
				       dec->csd1_len);
	}

	st = AMediaCodec_configure(dec->codec, fmt, NULL, NULL, 0);
	AMediaFormat_delete(fmt);
	if (st != AMEDIA_OK) {
		AMediaCodec_delete(dec->codec);
		dec->codec = NULL;
		return EINVAL;
	}

	st = AMediaCodec_start(dec->codec);
	if (st != AMEDIA_OK) {
		AMediaCodec_delete(dec->codec);
		dec->codec = NULL;
		return EINVAL;
	}

	dec->started = true;
	return 0;
}


/* Queue one complete frame (Annex B NALs / low-overhead OBUs /
 * raw VPx bitstream) to the decoder. */
static int dec_queue(struct viddec_state *dec, const uint8_t *buf, size_t len,
		     uint64_t pts_us)
{
	size_t off = 0;

	if (!dec->started)
		return 0;   /* not configured yet: drop */

	while (off < len) {
		ssize_t idx = AMediaCodec_dequeueInputBuffer(dec->codec,
							     1000);
		uint8_t *in;
		size_t in_size, chunk;

		if (idx < 0)
			return 0;   /* no input buffer: drop the frame */
		in = AMediaCodec_getInputBuffer(dec->codec, (size_t)idx,
						&in_size);
		if (!in)
			return 0;
		chunk = len - off;
		if (chunk > in_size)
			chunk = in_size;
		memcpy(in, buf + off, chunk);
		(void)AMediaCodec_queueInputBuffer(dec->codec, (size_t)idx,
						   0, chunk, pts_us, 0);
		off += chunk;
	}

	return 0;
}


/* Drain one decoded frame into `frame` (I420).  Returns 0 with
 * frame->data[0] == NULL when no frame is ready yet. */
static int dec_drain(struct viddec_state *dec, struct vidframe *frame)
{
	AMediaCodecBufferInfo info;
	ssize_t idx;

	frame->data[0] = NULL;
	if (!dec->started)
		return 0;

	idx = AMediaCodec_dequeueOutputBuffer(dec->codec, &info, 0);
	if (idx < 0)
		return 0;   /* TRY_AGAIN_LATER: no frame yet */

	if (info.size <= 0) {
		AMediaCodec_releaseOutputBuffer(dec->codec, (size_t)idx,
					       false);
		return 0;
	}

	{
		uint8_t *out;
		size_t out_size;
		AMediaFormat *fmt;
		int32_t stride = 0, slice_h = 0, color = 0;
		int32_t crop_l = 0, crop_t = 0, crop_r = 0, crop_b = 0;
		uint32_t w, h, cw, ch;
		size_t need;

		out = AMediaCodec_getOutputBuffer(dec->codec, (size_t)idx,
						 &out_size);
		if (!out) {
			AMediaCodec_releaseOutputBuffer(dec->codec,
						       (size_t)idx, false);
			return 0;
		}

		fmt = AMediaCodec_getOutputFormat(dec->codec);
		if (fmt) {
			(void)AMediaFormat_getInt32(fmt, "stride", &stride);
			(void)AMediaFormat_getInt32(fmt, "slice-height",
						    &slice_h);
			(void)AMediaFormat_getInt32(fmt, "color-format",
						    &color);
			(void)AMediaFormat_getInt32(fmt, "crop-left",
						    &crop_l);
			(void)AMediaFormat_getInt32(fmt, "crop-top",
						    &crop_t);
			(void)AMediaFormat_getInt32(fmt, "crop-right",
						    &crop_r);
			(void)AMediaFormat_getInt32(fmt, "crop-bottom",
						    &crop_b);
			AMediaFormat_delete(fmt);
		}

		/* The decoder's output size: the configured size unless
		 * the crop rect says otherwise. */
		w = dec->size.w;
		h = dec->size.h;
		if (crop_r > crop_l && crop_b > crop_t) {
			w = (uint32_t)(crop_r - crop_l + 1);
			h = (uint32_t)(crop_b - crop_t + 1);
		}
		if (stride <= 0)
			stride = (int32_t)w;
		if (slice_h <= 0)
			slice_h = (int32_t)h;
		cw = w / 2;
		ch = h / 2;

		need = (size_t)w * h * 3 / 2;
		if (dec->frame_cap < need) {
			dec->frame_buf = mem_realloc(dec->frame_buf, need);
			if (!dec->frame_buf) {
				dec->frame_cap = 0;
				AMediaCodec_releaseOutputBuffer(dec->codec,
							       (size_t)idx,
							       false);
				return ENOMEM;
			}
			dec->frame_cap = need;
		}

		frame->size.w = w;
		frame->size.h = h;
		frame->fmt = VID_FMT_YUV420P;
		frame->data[0] = dec->frame_buf;
		frame->data[1] = dec->frame_buf + (size_t)w * h;
		frame->data[2] = dec->frame_buf + (size_t)w * h * 5 / 4;
		frame->linesize[0] = (uint16_t)w;
		frame->linesize[1] = (uint16_t)cw;
		frame->linesize[2] = (uint16_t)cw;

		/* Copy Y, then U/V (planar 19) or de-interleave the
		 * semi-planar UV (21).  A flexible format (0x7F420888)
		 * reports its layout in the output format — treat it as
		 * planar when the stride matches, else semi-planar. */
		{
			const uint8_t *src = out + (size_t)crop_t * stride +
				(size_t)crop_l;
			uint8_t *dst;
			uint32_t y;

			dst = frame->data[0];
			for (y = 0; y < h; y++) {
				memcpy(dst, src, w);
				dst += w;
				src += stride;
			}

			if (color == SS_HW_YUV420_SEMIPLANAR) {
				const uint8_t *uv = out +
					(size_t)slice_h * stride +
					(size_t)(crop_t / 2) * stride +
					(size_t)(crop_l & ~1);
				uint8_t *du = frame->data[1];
				uint8_t *dv = frame->data[2];
				for (y = 0; y < ch; y++) {
					uint32_t x;
					for (x = 0; x < cw; x++) {
						du[x] = uv[x * 2];
						dv[x] = uv[x * 2 + 1];
					}
					du += cw;
					dv += cw;
					uv += stride;
				}
			} else {
				/* Planar (19) or flexible: U plane then V. */
				const uint8_t *u = out +
					(size_t)slice_h * stride +
					(size_t)(crop_t / 2) * (stride / 2) +
					(size_t)(crop_l / 2);
				const uint8_t *v = u +
					(size_t)(slice_h / 2) * (stride / 2);
				uint8_t *du = frame->data[1];
				uint8_t *dv = frame->data[2];
				for (y = 0; y < ch; y++) {
					memcpy(du, u, cw);
					memcpy(dv, v, cw);
					du += cw;
					dv += cw;
					u += stride / 2;
					v += stride / 2;
				}
			}
		}

		dec->size.w = w;
		dec->size.h = h;
		AMediaCodec_releaseOutputBuffer(dec->codec, (size_t)idx,
					       false);
	}

	return 0;
}


/* ── Depacketizers (RX) ───────────────────────────────────────────────── */

/* Append `len` bytes to the frame accumulator. */
static int acc_write(struct viddec_state *dec, const uint8_t *buf, size_t len)
{
	if (!dec->acc) {
		dec->acc = mbuf_alloc(65536);
		if (!dec->acc)
			return ENOMEM;
	}
	return mbuf_write_mem(dec->acc, buf, len);
}


/* VP8: strip the 4-byte payload descriptor, reassemble by marker. */
static int depack_vp8(struct viddec_state *dec, struct vidframe *frame,
		      struct viddec_packet *pkt)
{
	const uint8_t *p;
	size_t len;
	int err;

	if (!pkt->mb || mbuf_get_left(pkt->mb) < 4)
		return EBADMSG;
	p = mbuf_buf(pkt->mb);
	len = mbuf_get_left(pkt->mb);

	err = acc_write(dec, p + 4, len - 4);
	if (err)
		return err;

	if (!pkt->hdr->m)
		return 0;   /* more fragments coming */

	err = dec_queue(dec, mbuf_buf(dec->acc), mbuf_get_left(dec->acc),
			(uint64_t)pkt->hdr->ts * 1000000 / SS_VIDEO_SRATE);
	mbuf_set_pos(dec->acc, 0);
	mbuf_set_end(dec->acc, 0);
	if (err)
		return err;

	return dec_drain(dec, frame);
}


/* VP9: strip the 3-byte payload descriptor, reassemble by marker. */
static int depack_vp9(struct viddec_state *dec, struct vidframe *frame,
		      struct viddec_packet *pkt)
{
	const uint8_t *p;
	size_t len;
	int err;

	if (!pkt->mb || mbuf_get_left(pkt->mb) < 3)
		return EBADMSG;
	p = mbuf_buf(pkt->mb);
	len = mbuf_get_left(pkt->mb);

	err = acc_write(dec, p + 3, len - 3);
	if (err)
		return err;

	if (!pkt->hdr->m)
		return 0;

	err = dec_queue(dec, mbuf_buf(dec->acc), mbuf_get_left(dec->acc),
			(uint64_t)pkt->hdr->ts * 1000000 / SS_VIDEO_SRATE);
	mbuf_set_pos(dec->acc, 0);
	mbuf_set_end(dec->acc, 0);
	if (err)
		return err;

	return dec_drain(dec, frame);
}


/* H.264: single NAL / STAP-A / FU-A (RFC 6184), Annex B out. */
static int depack_h264(struct viddec_state *dec, struct vidframe *frame,
		       struct viddec_packet *pkt)
{
	static const uint8_t sc[4] = { 0, 0, 0, 1 };
	const uint8_t *p;
	size_t len;
	int err = 0;

	if (!pkt->mb || mbuf_get_left(pkt->mb) < 1)
		return EBADMSG;
	p = mbuf_buf(pkt->mb);
	len = mbuf_get_left(pkt->mb);

	{
		uint8_t nal_type = p[0] & 0x1f;

		if (nal_type == 28 && len >= 2) {
			/* FU-A: S bit starts a new NAL. */
			uint8_t fu = p[1];
			if (fu & 0x80) {
				uint8_t hdr = (p[0] & 0xe0) | (fu & 0x1f);
				mbuf_set_pos(dec->acc, 0);
				mbuf_set_end(dec->acc, 0);
				err = acc_write(dec, sc, sizeof(sc));
				if (err)
					return err;
				err = acc_write(dec, &hdr, 1);
				if (err)
					return err;
			}
			err = acc_write(dec, p + 2, len - 2);
			if (err)
				return err;
		} else if (nal_type == 24 && len >= 3) {
			/* STAP-A: one or more length-prefixed NALs. */
			size_t off = 1;
			while (off + 2 <= len) {
				size_t nlen = (size_t)p[off] << 8 | p[off + 1];
				if (off + 2 + nlen > len)
					break;
				err = acc_write(dec, sc, sizeof(sc));
				if (err)
					return err;
				err = acc_write(dec, p + off + 2, nlen);
				if (err)
					return err;
				off += 2 + nlen;
			}
		} else {
			/* Single NAL. */
			err = acc_write(dec, sc, sizeof(sc));
			if (err)
				return err;
			err = acc_write(dec, p, len);
			if (err)
				return err;
		}
	}

	if (!pkt->hdr->m)
		return 0;

	err = dec_queue(dec, mbuf_buf(dec->acc), mbuf_get_left(dec->acc),
			(uint64_t)pkt->hdr->ts * 1000000 / SS_VIDEO_SRATE);
	mbuf_set_pos(dec->acc, 0);
	mbuf_set_end(dec->acc, 0);
	if (err)
		return err;

	return dec_drain(dec, frame);
}


/* AV1: OBU aggregation (RFC 8785 §4.2/§4.4).  Aggregation header:
 * Z(1) | W(1) | w(2, OBU count) | N(1) | R(3).  Each OBU element is
 * OBU header + optional LEB128 size + payload (the size field is
 * present when the OBU header's has_size bit is set — the
 * AMediaCodec output always sets it).  Fragmented OBUs are
 * reassembled in `frag` and closed into `acc` when complete. */
static int depack_av1(struct viddec_state *dec, struct vidframe *frame,
		      struct viddec_packet *pkt)
{
	const uint8_t *p;
	size_t len, off;
	int err = 0;

	if (!pkt->mb || mbuf_get_left(pkt->mb) < 1)
		return EBADMSG;
	p = mbuf_buf(pkt->mb);
	len = mbuf_get_left(pkt->mb);

	{
		uint8_t aggr = p[0];
		bool z = (aggr >> 7) & 1;
		bool wcont = (aggr >> 6) & 1;
		unsigned count = (aggr >> 4) & 0x3;
		unsigned i;

		off = 1;
		if (count == 0)
			count = 1;   /* a packet always holds >= 1 OBU */

		for (i = 0; i < count && off < len; i++) {
			bool last = (i == count - 1);
			bool frag = (i == 0 && z) || (last && wcont);
			size_t obu_len;
			const uint8_t *obu = p + off;
			size_t elen;

			/* OBU element length: header + LEB128 size (when
			 * has_size) or to the end of the packet. */
			if (off + 1 >= len)
				break;
			if (obu[0] & 0x02) {
				uint64_t sz = 0;
				size_t leb = av1_leb128(obu + 1,
							len - off - 1, &sz);
				if (!leb)
					break;
				elen = 1 + leb + (size_t)sz;
			} else {
				elen = len - off;
			}
			if (off + elen > len)
				elen = len - off;
			obu_len = elen;

			if (frag) {
				/* A fragment: accumulate in `frag`. */
				if (!dec->frag) {
					dec->frag = mbuf_alloc(65536);
					if (!dec->frag)
						return ENOMEM;
				}
				err = mbuf_write_mem(dec->frag, obu, obu_len);
				if (err)
					return err;
				if (!last || !wcont) {
					/* Fragment complete: close it
					 * into the frame accumulator. */
					err = acc_write(dec,
							mbuf_buf(dec->frag),
							mbuf_get_left(dec->frag));
					if (err)
						return err;
					mbuf_set_pos(dec->frag, 0);
					mbuf_set_end(dec->frag, 0);
					dec->frag_open = false;
				} else {
					dec->frag_open = true;
				}
			} else {
				/* A complete OBU element: straight into
				 * the frame accumulator. */
				if (dec->frag_open) {
					err = acc_write(dec,
							mbuf_buf(dec->frag),
							mbuf_get_left(dec->frag));
					if (err)
						return err;
					mbuf_set_pos(dec->frag, 0);
					mbuf_set_end(dec->frag, 0);
					dec->frag_open = false;
				}
				err = acc_write(dec, obu, obu_len);
				if (err)
					return err;
			}

			off += elen;
		}
		(void)z;
	}

	if (!pkt->hdr->m)
		return 0;

	if (dec->frag_open) {
		err = acc_write(dec, mbuf_buf(dec->frag),
				mbuf_get_left(dec->frag));
		if (err)
			return err;
		mbuf_set_pos(dec->frag, 0);
		mbuf_set_end(dec->frag, 0);
		dec->frag_open = false;
	}

	err = dec_queue(dec, mbuf_buf(dec->acc), mbuf_get_left(dec->acc),
			(uint64_t)pkt->hdr->ts * 1000000 / SS_VIDEO_SRATE);
	mbuf_set_pos(dec->acc, 0);
	mbuf_set_end(dec->acc, 0);
	if (err)
		return err;

	return dec_drain(dec, frame);
}


/* ── Decoder vidcodec callbacks ───────────────────────────────────────── */

static int hw_decode_update_id(struct viddec_state **vdsp,
			       const struct vidcodec *vc, const char *fmtp,
			       const struct video *vid, int codec_id)
{
	struct viddec_state *dec;
	(void)vc;

	if (!vdsp)
		return EINVAL;

	dec = mem_zalloc(sizeof(*dec), dec_destructor);
	if (!dec)
		return ENOMEM;

	dec->vid = vid;
	dec->codec_id = codec_id;
	dec->size.w = 640;
	dec->size.h = 480;

	/* H.264: parse sprop-parameter-sets=<b64>,<b64> into csd-0/1. */
	if (codec_id == SS_HW_CODEC_H264 && fmtp) {
		const char *sp = strstr(fmtp, "sprop-parameter-sets=");
		if (sp) {
			char *copy, *save = NULL, *tok;
			sp += strlen("sprop-parameter-sets=");
			copy = mem_deref(strndup(sp, strcspn(sp, "; ")));
			if (copy) {
				tok = strtok_r(copy, ",", &save);
				if (tok) {
					dec->csd0 = mem_alloc(1024, NULL);
					if (dec->csd0)
						(void)b64_decode(tok, strlen(tok),
								 dec->csd0,
								 &dec->csd0_len);
				}
				tok = strtok_r(NULL, ",", &save);
				if (tok) {
					dec->csd1 = mem_alloc(1024, NULL);
					if (dec->csd1)
						(void)b64_decode(tok, strlen(tok),
								 dec->csd1,
								 &dec->csd1_len);
				}
				mem_deref(copy);
			}
		}
	}

	*vdsp = (struct viddec_state *)dec;
	return 0;
}


static int hw_decode(struct viddec_state *vds, struct vidframe *frame,
		     struct viddec_packet *pkt)
{
	struct viddec_state *dec = vds;
	int err;

	if (!dec || !frame || !pkt)
		return EINVAL;

	frame->data[0] = NULL;
	if (dec->codec_id < 0)
		return ENOTSUP;

	/* The decoder is opened lazily on the first frame (the size
	 * is only known from the first decoded frame's format — the
	 * configure size is a hint). */
	if (!dec->started) {
		err = dec_open(dec, dec->size.w, dec->size.h);
		if (err)
			return err;
	}

	switch (dec->codec_id) {
	case SS_HW_CODEC_VP8:
		return depack_vp8(dec, frame, pkt);
	case SS_HW_CODEC_VP9:
		return depack_vp9(dec, frame, pkt);
	case SS_HW_CODEC_H264:
		return depack_h264(dec, frame, pkt);
	case SS_HW_CODEC_AV1:
		return depack_av1(dec, frame, pkt);
	default:
		return ENOTSUP;
	}
}


/* The vidcodec's packetizeh: packetize one encoded frame (used when
 * the caller drives the encoder through the vidcodec interface
 * instead of the direct drain path). */
static int hw_packetize(struct videnc_state *ves,
			const struct vidpacket *packet)
{
	struct videnc_state *enc = ves;
	uint64_t rtp_ts;

	if (!enc || !packet || !packet->buf)
		return EINVAL;
	if (enc->codec_id < 0)
		return ENOTSUP;

	rtp_ts = ss_video_calc_rtp_ts(packet->timestamp);

	switch (enc->codec_id) {
	case SS_HW_CODEC_VP8:
		return pkt_vp8(enc, true, packet->buf, packet->size, rtp_ts);
	case SS_HW_CODEC_VP9:
		return pkt_vp9(enc, true, packet->buf, packet->size, rtp_ts);
	case SS_HW_CODEC_H264:
		return pkt_h264(enc, true, packet->buf, packet->size,
				rtp_ts);
	case SS_HW_CODEC_AV1:
		return pkt_av1(enc, true, packet->buf, packet->size, rtp_ts);
	default:
		return ENOTSUP;
	}
}


/* ── fmtp (SDP) ───────────────────────────────────────────────────────── */

static int hw_fmtp_h264(struct mbuf *mb, const struct sdp_format *fmt,
			bool offer, void *arg)
{
	(void)fmt;
	(void)arg;
	/* The SPS/PPS do not exist yet at offer time — the encoder
	 * prepends them to the first keyframe instead.  Only the
	 * profile-level-id is offered (Baseline 3.1). */
	return mbuf_printf(mb, "profile-level-id=42e01f;"
			   "level-asymmetry-allowed=1");
	(void)offer;
}


static int hw_fmtp_av1(struct mbuf *mb, const struct sdp_format *fmt,
		       bool offer, void *arg)
{
	(void)fmt;
	(void)arg;
	(void)offer;
	return mbuf_printf(mb, "profile=0;level-idx=5;tier=0");
}


/* ── Per-codec vidcodec entries ───────────────────────────────────────── */

#define HW_VIDCODEC(name_, id_, fmtp_) \
static int hw_encupdh_##id_(struct videnc_state **vesp, \
			    const struct vidcodec *vc, \
			    struct videnc_param *prm, const char *fmtp, \
			    videnc_packet_h *pkth, const struct video *vid) \
{ \
	return hw_encode_update_id(vesp, vc, prm, fmtp, pkth, vid, \
				   SS_HW_CODEC_##id_); \
} \
static int hw_decupdate_##id_(struct viddec_state **vdsp, \
			      const struct vidcodec *vc, const char *fmtp, \
			      const struct video *vid) \
{ \
	return hw_decode_update_id(vdsp, vc, fmtp, vid, \
				   SS_HW_CODEC_##id_); \
} \
static struct vidcodec hw_vc_##id_ = { \
	.name = name_, \
	.encupdh = hw_encupdh_##id_, \
	.ench = hw_encode, \
	.decupdh = hw_decupdate_##id_, \
	.dech = hw_decode, \
	.fmtp_ench = fmtp_, \
	.packetizeh = hw_packetize, \
}

#ifdef SOFTSTUDIO_VIDEO_VP8
HW_VIDCODEC("VP8", VP8, NULL);
#endif

#ifdef SOFTSTUDIO_VIDEO_VP9
HW_VIDCODEC("VP9", VP9, NULL);
#endif

#ifdef SOFTSTUDIO_H264
HW_VIDCODEC("H264", H264, hw_fmtp_h264);
#endif

#ifdef SOFTSTUDIO_AV1
HW_VIDCODEC("AV1", AV1, hw_fmtp_av1);
#endif


int ss_hw_video_register(uint32_t mask)
{
	if (s_registered_done)
		return 0;

	/* Prepend (not append): the find functions return the FIRST
	 * entry with an encoder, so a hardware codec must come
	 * before the software one with the same name. */

#ifdef SOFTSTUDIO_VIDEO_VP8
	if (mask & SS_HW_VP8) {
		vidcodec_register_first(ss_vidcodecl(), &hw_vc_VP8);
		s_registered |= SS_HW_VP8;
	}
#endif
#ifdef SOFTSTUDIO_VIDEO_VP9
	if (mask & SS_HW_VP9) {
		vidcodec_register_first(ss_vidcodecl(), &hw_vc_VP9);
		s_registered |= SS_HW_VP9;
	}
#endif
#ifdef SOFTSTUDIO_H264
	if (mask & SS_HW_H264) {
		vidcodec_register_first(ss_vidcodecl(), &hw_vc_H264);
		s_registered |= SS_HW_H264;
	}
#endif
#ifdef SOFTSTUDIO_AV1
	if (mask & SS_HW_AV1) {
		vidcodec_register_first(ss_vidcodecl(), &hw_vc_AV1);
		s_registered |= SS_HW_AV1;
	}
#endif

	s_registered_done = true;
	return 0;
}

#endif /* SOFTSTUDIO_HW_VIDEO */
