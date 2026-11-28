/* baresip_video.h — video calling for the BareSip AAR (v3, 2026-11-24).
 *
 * Upstream baresip 4.13.0 has NO Android video module: the camera
 * sources are avcapture (Objective-C/Apple only), v4l2 (Linux only)
 * and avformat (needs FFmpeg); the displays are sdl/x11 (desktop
 * only). The AAR's video path is therefore:
 *   capture: Java Camera2 (VideoCamera.java) -> JNI videoPushFrame
 *            -> vidbridge source ("vidbridge,pseudo0") -> the video
 *            core encodes (VP8/VP9, libvpx) and sends RTP.
 *   display: this module ("softstudio" vidisp) receives decoded
 *            frames -> Java VideoFrameListener callback, and/or a
 *            direct ANativeWindow render when the app sets a Surface.
 *   toggle:  video on/off mid-call via call_set_video_dir (re-INVITE)
 *            on the currently watched call (see baresip_watch.h).
 *
 * The frame callback runs on the libre main-loop thread (the video
 * RX path) — keep it short and copy the frame if you need it longer.
 * videoPushFrame runs on the caller's thread (the camera thread);
 * the core serialises encoding with its own lock (video.c
 * vidsrc_frame_handler takes vtx->lock_enc).
 */
#ifndef BARESIP_VIDEO_H
#define BARESIP_VIDEO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __ANDROID__
#include <android/native_window.h>
#endif

/* Display module name registered with baresip; source module/device
 * the camera frames are pushed into (vidbridge device "pseudo0" —
 * the default; a test with two calls in one process uses one device
 * per account, see baresip_video_push_frame_dev). */
#define BARESIP_VIDEO_DISP_MOD "softstudio"
#define BARESIP_VIDEO_SRC_MOD  "vidbridge"
#define BARESIP_VIDEO_SRC_DEV  "pseudo0"

/* Decoded-frame callback. i420 = one contiguous I420 buffer
 * (Y w*h + U w/2*h/2 + V w/2*h/2), ts_us = capture time in
 * VIDEO_TIMEBASE units (microseconds). peer = the remote display
 * name from the call (may be "" when unknown). */
typedef void (baresip_video_frame_h)(const char *peer,
				     const uint8_t *i420,
				     unsigned w, unsigned h,
				     uint64_t ts_us, void *arg);
void baresip_video_set_frame_cb(baresip_video_frame_h *cb, void *arg);

/* Register the "softstudio" display module with baresip and set the
 * AAR video defaults (source vidbridge/pseudo0, display softstudio/0)
 * in the global config — the compiled-in platform defaults
 * (v4l2,/dev/video0 + x11) do not exist on Android. Call once, after
 * baresip_init. Returns 0 on success. */
int baresip_video_register(void);

/* Push one I420 camera frame into the video core (vidbridge source).
 * ts_us = capture time in VIDEO_TIMEBASE units (microseconds).
 * Returns 0 on success, -1 when no video source is active (no call
 * with video yet, or the source module is not loaded) or the size is
 * invalid (w/h must be even, 16..1920). */
int baresip_video_push_frame(const uint8_t *i420, unsigned w, unsigned h,
			     uint64_t ts_us);
/* Same, for an explicit vidbridge device (two calls in one process). */
int baresip_video_push_frame_dev(const char *dev, const uint8_t *i420,
				 unsigned w, unsigned h, uint64_t ts_us);

/* Video on/off for the current (watched) call: sends a re-INVITE via
 * call_set_video_dir. Returns 0 on success, -1 when there is no
 * established call to toggle (the watcher only attaches to an
 * established call; enable it first — default ON in the AAR). */
int baresip_video_set_enabled(int on);
/* 1 = the current call has negotiated video, 0 = no video / no call. */
int baresip_video_has_video(void);

/* Video config (global baresip config, used by the next call).
 * Defaults are the upstream values: 640x480 @ 30 fps, 1 Mbps. */
int baresip_video_set_size(unsigned w, unsigned h, double fps);
void baresip_video_get_size(unsigned *w, unsigned *h, double *fps);
/* Override the source/display modules (used by the next call).
 * mod 1..15 chars, dev 0..127 chars. Returns 0 on success. */
int baresip_video_set_source(const char *mod, const char *dev);
int baresip_video_set_display(const char *mod, const char *dev);

/* Counters: frames delivered to the callback / to the window, and
 * frames skipped (non-I420 input — the VP8/VP9 decoders emit I420,
 * anything else is dropped). */
void baresip_video_stats_get(uint32_t *shown, uint32_t *skipped);

#ifdef __ANDROID__
/* Direct render target: the app's Surface (ANativeWindow). NULL
 * clears it. The module acquires the window on set and releases it
 * on replace/clear. The frame callback still fires (if set) — the
 * two paths are independent. */
int baresip_video_set_window(ANativeWindow *win);
#endif

#endif /* BARESIP_VIDEO_H */
