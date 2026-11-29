/**
 * @file ss_transcode.h
 *
 * In-engine transcode (v14, SoftDial v5.19) — G.711 <-> 48 kHz PCM.
 *
 * The wire codec never changes: this is the internal 48 kHz Opus-domain
 * bridge.  A G.711 leg is decoded to 8 kHz PCM, upsampled to 48 kHz with
 * libre auresamp (integer ratio 6, the same FIR the RNNoise 8 kHz path
 * uses), and can then feed the 48 kHz processing chain (RNNoise,
 * limiter, Opus encode) — and the reverse direction for playout.
 * The up/down resamplers keep streaming FIR state per transcode object,
 * so a transcode object is one direction-pair of one call, not shared
 * across calls.
 */

#ifndef SS_TRANSCODE_H
#define SS_TRANSCODE_H

#include <stddef.h>
#include <stdint.h>

struct medut_transcode;

int medut_transcode_create(struct medut_transcode **tpp);
void medut_transcode_destroy(struct medut_transcode *t);

/* G.711 (8 kHz, 10 ms = 80 samples) -> PCM 48 kHz mono (480 samples).
 * alaw: 0 = µ-law (PCMU), 1 = A-law (PCMA).  pcm48c is in/out: on entry
 * the capacity in samples, on return the samples written.  Returns 0
 * or an errno; EINVAL on a wrong input length (a frame must be a whole
 * number of 10 ms chunks). */
int medut_transcode_g711_to_pcm48(struct medut_transcode *t,
				  int16_t *pcm48, size_t *pcm48c,
				  const uint8_t *g711, size_t g711c,
				  int alaw);

/* PCM 48 kHz mono -> G.711 (8 kHz).  pcm48c must be a multiple of 480.
 * g711c is in/out: on entry the capacity in bytes, on return the bytes
 * written. */
int medut_transcode_pcm48_to_g711(struct medut_transcode *t,
				  uint8_t *g711, size_t *g711c,
				  const int16_t *pcm48, size_t pcm48c,
				  int alaw);

/* The two resample halves (v14, C8 live path) — PCM only, no G.711
 * coding.  Same chunk rule: 80 <-> 480 samples per 10 ms chunk. */
int medut_transcode_pcm8_to_pcm48(struct medut_transcode *t,
				  int16_t *pcm48, size_t *pcm48c,
				  const int16_t *pcm8, size_t pcm8c);
int medut_transcode_pcm48_to_pcm8(struct medut_transcode *t,
				  int16_t *pcm8, size_t *pcm8c,
				  const int16_t *pcm48, size_t pcm48c);

#endif
