/**
 * @file ss_hw_video.h  SoftStudio: hardware video encode/decode
 * (Android MediaCodec, AMediaCodec NDK API 21+).
 *
 * A vidcodec module registering hardware-backed encoders/decoders
 * for VP8 / VP9 / H.264 / AV1 — but ONLY for the codecs the device
 * actually reports (probed at engine init via ss_hw_video_probe(),
 * called from the JNI; the software VP8/VP9 stay as the fallback).
 * Software H.264 (FFmpeg) stays NOT addable; software AV1 (libaom /
 * dav1d) is dropped (bloat + realtime AV1 encode too slow on phone
 * CPUs) — hardware is the only AV1/H.264 path.
 *
 * Registration: ss_hw_video_register(mask) PREPENDS the hardware
 * vidcodecs to ss_vidcodecl(), so the name lookup in ss_video.c
 * (and vidcodec_find_encoder/decoder) finds the hardware codec
 * first and the software one only when the device has no hardware
 * codec.  A codec counts as supported only when BOTH an encoder
 * and a decoder exist for its MIME type.
 *
 * Host-testable: NO (no Android framework on the host) — compile
 * + marker verified on CI; runtime proof is the user's phone test.
 * The module compiles on the host too (the NDK headers are present)
 * but AMediaCodec_create* returns NULL there, so the probe
 * reports 0 and nothing registers.
 */

#ifndef SS_HW_VIDEO_H
#define SS_HW_VIDEO_H

#include <stdint.h>

#ifdef SOFTSTUDIO_HW_VIDEO

/* Probe bitmask (also the register() argument). */
enum {
	SS_HW_VP8  = 1u << 0,   /* video/x-vnd.on2.vp8 */
	SS_HW_VP9  = 1u << 1,   /* video/x-vnd.on2.vp9 */
	SS_HW_H264 = 1u << 2,   /* video/avc */
	SS_HW_AV1  = 1u << 3,   /* video/av01 */
};

/* Probe the device (encoder + decoder per MIME) and register the
 * hardware vidcodecs for the supported bits.  Returns the
 * supported mask (0 = no hardware video on this device — the
 * software VP8/VP9 are used instead).  Idempotent. */
uint32_t ss_hw_video_probe(void);

/* Register the hardware vidcodecs for the bits in mask (a subset
 * of the probe result).  Idempotent.  Returns 0 on success. */
int ss_hw_video_register(uint32_t mask);

/* The mask currently registered (0 when nothing is). */
uint32_t ss_hw_video_registered(void);

#endif /* SOFTSTUDIO_HW_VIDEO */

#endif
