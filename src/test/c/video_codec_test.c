/* video_codec_test.c — direct libvpx encode/decode loopback (VP8 + VP9).
 *
 * Host test for the BareSip v3 video codecs: encodes synthetic I420
 * frames (320x240, moving gradient + white square) with the libvpx
 * encoder, decodes them back, and checks the decoded Y plane still
 * correlates with the original (>= 0.85, the same bar as the audio
 * loopback tests — never lowered). Also proves a keyframe exists and
 * every encoded frame decodes. No baresip, no network — runs anywhere
 * libvpx is installed (apt libvpx-dev on the GHA runner).
 *
 * Build (host): gcc video_codec_test.c -o video_codec_test -lvpx -lm
 * Exit 0 = ALL PASSED.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdint.h>
#include <vpx/vpx_encoder.h>
#include <vpx/vpx_decoder.h>
#include <vpx/vp8cx.h>
#include <vpx/vp8dx.h>

#define W 320
#define H 240
#define FRAMES 30
#define FPS 15

/* Synthetic I420 frame: Y = smooth gradient (40..159) + a white
 * 64x64 square in the top-left corner; U/V flat 128. The gradient
 * moves with t so frames differ (delta frames must encode). */
static void make_frame(uint8_t *buf, int t)
{
	int x, y;
	uint8_t *Y = buf;
	uint8_t *U = buf + W * H;
	uint8_t *V = U + (W / 2) * (H / 2);
	for (y = 0; y < H; y++) {
		for (x = 0; x < W; x++) {
			int g = 40 + ((x + t * 3 + y / 2) % 120);
			if (x < 64 && y < 64)
				g = 255;
			/* Checkerboard patch (high-frequency detail):
			 * lossy encoding must still reproduce it — this
			 * keeps the correlation honest (a trivially flat
			 * frame would correlate 1.000 with anything). */
			if (x >= 128 && x < 192 && y >= 88 && y < 152)
				g = (((x / 8) + (y / 8) + t) & 1) ? 200 : 60;
			Y[y * W + x] = (uint8_t)g;
		}
	}
	memset(U, 128, (W / 2) * (H / 2));
	memset(V, 128, (W / 2) * (H / 2));
}

/* Pearson correlation of two Y planes (every 4th pixel sampled). */
static double y_correlation(const uint8_t *a, const uint8_t *b)
{
	double ma = 0, mb = 0, cov = 0, va = 0, vb = 0;
	long n = 0;
	int i;
	for (i = 0; i < W * H; i += 4) {
		ma += a[i];
		mb += b[i];
		n++;
	}
	ma /= n;
	mb /= n;
	for (i = 0; i < W * H; i += 4) {
		double da = a[i] - ma, db = b[i] - mb;
		cov += da * db;
		va += da * da;
		vb += db * db;
	}
	if (va == 0 || vb == 0)
		return 0;
	return cov / sqrt(va * vb);
}

static int test_codec(const char *name, const vpx_codec_iface_t *enc_iface,
		      const vpx_codec_iface_t *dec_iface)
{
	vpx_codec_ctx_t enc, dec;
	vpx_codec_enc_cfg_t cfg;
	vpx_image_t img;
	uint8_t *orig = malloc(W * H * 3 / 2);
	uint8_t *pktbuf = NULL;
	size_t pktcap = 0;
	int failed = 0, passed = 0;
	int enc_frames = 0, dec_frames = 0, keyframes = 0;
	size_t total_bytes = 0;
	double corr_sum = 0, corr_min = 1.0;
	int t, i;
	if (!orig) {
		printf("FAIL %s: malloc failed\n", name);
		return 1;
	}
	if (vpx_codec_enc_config_default(enc_iface, &cfg, 0)) {
		printf("FAIL %s: enc_config_default failed\n", name);
		free(orig);
		return 1;
	}
	cfg.g_w = W;
	cfg.g_h = H;
	cfg.g_timebase.num = 1;
	cfg.g_timebase.den = FPS;
	cfg.rc_target_bitrate = 200; /* kbps */
	cfg.g_lag_in_frames = 0;
	cfg.kf_mode = VPX_KF_AUTO;
	cfg.kf_min_dist = 0;
	cfg.kf_max_dist = 30;
	if (vpx_codec_enc_init(&enc, enc_iface, &cfg, 0)) {
		printf("FAIL %s: enc_init failed: %s\n", name,
		       vpx_codec_error(&enc));
		free(orig);
		return 1;
	}
	if (vpx_codec_dec_init(&dec, dec_iface, NULL, 0)) {
		printf("FAIL %s: dec_init failed: %s\n", name,
		       vpx_codec_error(&dec));
		vpx_codec_destroy(&enc);
		free(orig);
		return 1;
	}
	if (!vpx_img_wrap(&img, VPX_IMG_FMT_I420, W, H, 1, orig)) {
		printf("FAIL %s: vpx_img_wrap failed\n", name);
		vpx_codec_destroy(&enc);
		vpx_codec_destroy(&dec);
		free(orig);
		return 1;
	}
	for (t = 0; t < FRAMES; t++) {
		const vpx_codec_cx_pkt_t *pkt;
		vpx_codec_iter_t iter = NULL;
		make_frame(orig, t);
		if (vpx_codec_encode(&enc, &img, t, 1, 0,
				     VPX_DL_REALTIME)) {
			printf("FAIL %s: encode frame %d failed: %s\n",
			       name, t, vpx_codec_error(&enc));
			failed++;
			break;
		}
		while ((pkt = vpx_codec_get_cx_data(&enc, &iter)) != NULL) {
			if (pkt->kind != VPX_CODEC_CX_FRAME_PKT)
				continue;
			enc_frames++;
			total_bytes += pkt->data.frame.sz;
			if (pkt->data.frame.flags & VPX_FRAME_IS_KEY)
				keyframes++;
			/* Grow the packet buffer and decode this packet. */
			if (pkt->data.frame.sz > pktcap) {
				uint8_t *nb = realloc(pktbuf,
						      pkt->data.frame.sz);
				if (!nb) {
					printf("FAIL %s: realloc failed\n",
					       name);
					failed++;
					break;
				}
				pktbuf = nb;
				pktcap = pkt->data.frame.sz;
			}
			memcpy(pktbuf, pkt->data.frame.buf,
			       pkt->data.frame.sz);
			if (vpx_codec_decode(&dec, pktbuf,
					     pkt->data.frame.sz, NULL, 0)) {
				printf("FAIL %s: decode frame %d failed: %s\n",
				       name, t, vpx_codec_error(&dec));
				failed++;
				break;
			}
			{
				vpx_codec_iter_t diter = NULL;
				vpx_image_t *dimg =
					vpx_codec_get_frame(&dec, &diter);
				if (!dimg) {
					printf("FAIL %s: no decoded image for frame %d\n",
					       name, t);
					failed++;
					break;
				}
				if (dimg->d_w != W || dimg->d_h != H) {
					printf("FAIL %s: decoded size %ux%u, expected %ux%u\n",
					       name, dimg->d_w, dimg->d_h,
					       W, H);
					failed++;
					break;
				}
				/* Decoded Y may be strided; copy it out
				 * row by row for the correlation. */
				{
					static uint8_t dec_y[W * H];
					int y;
					for (y = 0; y < H; y++) {
						memcpy(dec_y + y * W,
						       dimg->planes[0] +
						       y * dimg->stride[0],
						       W);
					}
					{
						double c = y_correlation(
							orig, dec_y);
						corr_sum += c;
						if (c < corr_min)
							corr_min = c;
						if (c < 0.85) {
							printf("FAIL %s: frame %d Y correlation %.3f < 0.85\n",
							       name, t, c);
							failed++;
						}
					}
				}
				dec_frames++;
			}
		}
		if (failed)
			break;
	}
	/* Flush the encoder (NULL frame) so delayed frames come out. */
	if (!failed) {
		const vpx_codec_cx_pkt_t *pkt;
		vpx_codec_iter_t iter = NULL;
		if (vpx_codec_encode(&enc, NULL, -1, 1, 0,
				     VPX_DL_REALTIME) == 0) {
			while ((pkt = vpx_codec_get_cx_data(&enc,
							    &iter)) != NULL) {
				if (pkt->kind == VPX_CODEC_CX_FRAME_PKT)
					enc_frames++;
			}
		}
	}
	vpx_codec_destroy(&enc);
	vpx_codec_destroy(&dec);
	free(pktbuf);
	free(orig);
	if (!failed) {
		if (enc_frames < FRAMES) {
			printf("FAIL %s: encoded %d frames, expected >= %d\n",
			       name, enc_frames, FRAMES);
			failed++;
		}
		if (dec_frames != FRAMES) {
			printf("FAIL %s: decoded %d frames, expected %d\n",
			       name, dec_frames, FRAMES);
			failed++;
		}
		if (keyframes < 1) {
			printf("FAIL %s: no keyframe in %d frames\n",
			       name, enc_frames);
			failed++;
		}
	}
	if (!failed) {
		printf("PASS %s: %d frames, %zu bytes (avg %zu/frame), %d keyframes, Y correlation avg %.3f min %.3f\n",
		       name, dec_frames, total_bytes,
		       dec_frames ? total_bytes / dec_frames : 0,
		       keyframes, corr_sum / dec_frames, corr_min);
		passed++;
	}
	(void)passed;
	(void)i;
	return failed ? 1 : 0;
}

int main(void)
{
	int failed = 0;
	printf("video_codec_test: VP8 + VP9 libvpx loopback (%dx%d, %d frames)\n",
	       W, H, FRAMES);
	failed += test_codec("VP8", &vpx_codec_vp8_cx_algo,
			     &vpx_codec_vp8_dx_algo);
	failed += test_codec("VP9", &vpx_codec_vp9_cx_algo,
			     &vpx_codec_vp9_dx_algo);
	if (failed) {
		printf("video_codec_test: FAILED (%d codec failures)\n",
		       failed);
		return 1;
	}
	printf("video_codec_test: ALL PASSED\n");
	return 0;
}
