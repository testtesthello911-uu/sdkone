/* baresip_video.c — video calling for the BareSip AAR (v3, 2026-11-24).
 * See baresip_video.h for the design. The "softstudio" display module
 * follows the vidbridge.c registration pattern (vidisp_register with
 * baresip_vidispl()); the push path uses vidbridge's exported
 * vidbridge_src_find/vidbridge_src_input (modules/vidbridge/vidbridge.h
 * is module-internal, so the two functions are declared here — the
 * symbols live in libbaresip.a, linked --whole-archive into the JNI).
 */
#include <string.h>
#include <stdlib.h>
#include <stdint.h>

#include <re.h>
#include <rem.h>
#include <baresip.h>

#include "baresip_video.h"
#include "baresip_watch.h"

/* vidbridge module-internal API (modules/vidbridge/vidbridge.h) —
 * not a public header; declared here so the push path needs no copy
 * of that header. */
struct vidsrc_st;
struct vidsrc_st *vidbridge_src_find(const char *device);
void vidbridge_src_input(struct vidsrc_st *st,
			 const struct vidframe *frame, uint64_t timestamp);

/* --- display module state --- */
struct vidisp_st {
	struct le le;
	char *device;
};

static struct vidisp *g_vidisp;
static int g_registered;
static baresip_video_frame_h *g_frame_cb;
static void *g_frame_arg;
static uint32_t g_shown, g_skipped;

/* Packed I420 scratch buffer for the display path (decoder strides
 * may exceed the width; the callback always gets packed planes).
 * Single-threaded: the display runs on the libre main-loop thread. */
static uint8_t *g_pack;
static size_t g_pack_size;

#ifdef __ANDROID__
static ANativeWindow *g_window;
static unsigned g_win_w, g_win_h;
#endif

static void disp_destructor(void *arg)
{
	struct vidisp_st *st = arg;

	mem_deref(st->device);
}

static int disp_alloc(struct vidisp_st **stp, const struct vidisp *vd,
		      struct vidisp_prm *prm, const char *dev,
		      vidisp_resize_h *resizeh, void *arg)
{
	struct vidisp_st *st;
	(void)vd;
	(void)prm;
	(void)resizeh;
	(void)arg;
	if (!stp || !dev)
		return EINVAL;
	st = mem_zalloc(sizeof(*st), disp_destructor);
	if (!st)
		return ENOMEM;
	if (str_dup(&st->device, dev) != 0) {
		mem_deref(st);
		return ENOMEM;
	}
	*stp = st;
	return 0;
}

/* Pack one decoded frame (stride may exceed width) into contiguous
 * I420: Y w*h, U w/2*h/2, V w/2*h/2. Returns NULL on bad input. */
static const uint8_t *pack_i420(const struct vidframe *frame)
{
	unsigned w = frame->size.w, h = frame->size.h;
	unsigned w2 = (w + 1) >> 1, h2 = (h + 1) >> 1;
	size_t need = (size_t)w * h + (size_t)w2 * h2 * 2;
	uint8_t *dst;
	unsigned y;
	if (w == 0 || h == 0 || (w & 1) || (h & 1))
		return NULL;
	if (need > g_pack_size) {
		/* NOTE: libre mem_realloc() does NOT support a NULL
		 * pointer (re/src/mem/mem.c: "Realloc NULL pointer is
		 * not supported" — it returns NULL). The scratch buffer
		 * starts NULL, so the first allocation must use
		 * mem_alloc(); mem_realloc() is only for growing an
		 * existing libre object. Using mem_realloc() here made
		 * EVERY decoded frame drop (g_skipped++) and the frame
		 * callback never fire — rx=0 on CI attempts 1+2. */
		uint8_t *nb = g_pack ? mem_realloc(g_pack, need)
				     : mem_alloc(need, NULL);
		if (!nb)
			return NULL;
		g_pack = nb;
		g_pack_size = need;
	}
	dst = g_pack;
	for (y = 0; y < h; y++) {
		memcpy(dst + (size_t)y * w,
		       frame->data[0] + (size_t)y * frame->linesize[0], w);
	}
	dst += (size_t)w * h;
	for (y = 0; y < h2; y++) {
		memcpy(dst + (size_t)y * w2,
		       frame->data[1] + (size_t)y * frame->linesize[1], w2);
	}
	dst += (size_t)w2 * h2;
	for (y = 0; y < h2; y++) {
		memcpy(dst + (size_t)y * w2,
		       frame->data[2] + (size_t)y * frame->linesize[2], w2);
	}
	return g_pack;
}

#ifdef __ANDROID__
/* I420 -> RGBA_8888, BT.601 limited range (integer, no libyuv). */
static void i420_to_rgba(const uint8_t *src, unsigned w, unsigned h,
			 uint32_t *dst, unsigned stride)
{
	unsigned x, y;
	const uint8_t *ys = src;
	const uint8_t *us = src + (size_t)w * h;
	const uint8_t *vs = us + (size_t)((w + 1) >> 1) * ((h + 1) >> 1);
	for (y = 0; y < h; y++) {
		const uint8_t *yp = ys + (size_t)y * w;
		const uint8_t *up = us + (size_t)(y >> 1) * ((w + 1) >> 1);
		const uint8_t *vp = vs + (size_t)(y >> 1) * ((w + 1) >> 1);
		uint32_t *row = dst + (size_t)y * stride;
		for (x = 0; x < w; x++) {
			int Y = yp[x] - 16;
			int U = up[x >> 1] - 128;
			int V = vp[x >> 1] - 128;
			int r = (298 * Y + 409 * V + 128) >> 8;
			int g = (298 * Y - 100 * U - 208 * V + 128) >> 8;
			int b = (298 * Y + 516 * U + 128) >> 8;
			if (r < 0) r = 0; else if (r > 255) r = 255;
			if (g < 0) g = 0; else if (g > 255) g = 255;
			if (b < 0) b = 0; else if (b > 255) b = 255;
			row[x] = 0xff000000u | ((uint32_t)b << 16) |
				((uint32_t)g << 8) | (uint32_t)r;
		}
	}
}

static void render_window(const uint8_t *i420, unsigned w, unsigned h)
{
	ANativeWindow_Buffer buf;
	int err;
	if (!g_window)
		return;
	if (w != g_win_w || h != g_win_h) {
		if (ANativeWindow_setBuffersGeometry(g_window, (int)w,
						     (int)h,
						     WINDOW_FORMAT_RGBA_8888) != 0)
			return;
		g_win_w = w;
		g_win_h = h;
	}
	err = ANativeWindow_lock(g_window, &buf, NULL);
	if (err != 0 || !buf.bits)
		return;
	i420_to_rgba(i420, w, h, buf.bits, (unsigned)buf.stride);
	ANativeWindow_unlockAndPost(g_window);
}

int baresip_video_set_window(ANativeWindow *win)
{
	if (win)
		ANativeWindow_acquire(win);
	if (g_window)
		ANativeWindow_release(g_window);
	g_window = win;
	g_win_w = g_win_h = 0;
	return 0;
}
#endif /* __ANDROID__ */

static int disp_display(struct vidisp_st *st, const char *title,
			const struct vidframe *frame, uint64_t timestamp)
{
	const uint8_t *packed;
	(void)st;
	if (!frame)
		return EINVAL;
	/* The VP8/VP9 decoders emit I420; anything else is dropped
	 * (and counted) rather than silently misrendered. */
	if (frame->fmt != VID_FMT_YUV420P) {
		g_skipped++;
		return 0;
	}
	packed = pack_i420(frame);
	if (!packed) {
		g_skipped++;
		return 0;
	}
	g_shown++;
	if (g_frame_cb) {
		g_frame_cb(title ? title : "", packed,
			   frame->size.w, frame->size.h,
			   timestamp, g_frame_arg);
	}
#ifdef __ANDROID__
	render_window(packed, frame->size.w, frame->size.h);
#endif
	return 0;
}

void baresip_video_set_frame_cb(baresip_video_frame_h *cb, void *arg)
{
	g_frame_cb = cb;
	g_frame_arg = arg;
}

int baresip_video_register(void)
{
	struct config *cfg;
	int err;
	if (g_registered)
		return 0;
	err = vidisp_register(&g_vidisp, baresip_vidispl(),
			      BARESIP_VIDEO_DISP_MOD,
			      disp_alloc, NULL, disp_display, NULL);
	if (err)
		return err;
	/* AAR video defaults: the compiled-in platform defaults
	 * (v4l2,/dev/video0 + x11, config.c) do not exist on Android.
	 * The app can change them afterwards via the setters below;
	 * the next call picks them up (video_alloc copies cfg->video). */
	cfg = conf_config();
	str_ncpy(cfg->video.src_mod, BARESIP_VIDEO_SRC_MOD,
		 sizeof(cfg->video.src_mod));
	str_ncpy(cfg->video.src_dev, BARESIP_VIDEO_SRC_DEV,
		 sizeof(cfg->video.src_dev));
	str_ncpy(cfg->video.disp_mod, BARESIP_VIDEO_DISP_MOD,
		 sizeof(cfg->video.disp_mod));
	str_ncpy(cfg->video.disp_dev, "0", sizeof(cfg->video.disp_dev));
	g_registered = 1;
	return 0;
}

int baresip_video_push_frame_dev(const char *dev, const uint8_t *i420,
				 unsigned w, unsigned h, uint64_t ts_us)
{
	struct vidsrc_st *st;
	struct vidframe vf;
	struct vidsz sz;
	if (!dev || !dev[0] || !i420 || w < 16 || h < 16 ||
	    w > 1920 || h > 1920 || (w & 1) || (h & 1))
		return -1;
	st = vidbridge_src_find(dev);
	if (!st)
		return -1;
	sz.w = w;
	sz.h = h;
	/* vidframe_init_buf lays the I420 planes out as Y w*h, U
	 * w/2*h/2, V w/2*h/2 with linesize w, w/2, w/2 (rem_vid). */
	vidframe_init_buf(&vf, VID_FMT_YUV420P, &sz, (uint8_t *)i420);
	/* Synchronous: the core frame handler encodes + sends on
	 * this thread (video.c vidsrc_frame_handler). */
	vidbridge_src_input(st, &vf, ts_us);
	return 0;
}

int baresip_video_push_frame(const uint8_t *i420, unsigned w, unsigned h,
			     uint64_t ts_us)
{
	return baresip_video_push_frame_dev(BARESIP_VIDEO_SRC_DEV,
					    i420, w, h, ts_us);
}

int baresip_video_set_enabled(int on)
{
	struct call *call = watch_baresip_call_get();
	if (!call)
		return -1;
	/* call_set_video_dir sets estvdir + the stream ldir and sends
	 * the re-INVITE itself (call.c). */
	return call_set_video_dir(call,
				  on ? SDP_SENDRECV : SDP_INACTIVE);
}

int baresip_video_has_video(void)
{
	struct call *call = watch_baresip_call_get();
	if (!call)
		return 0;
	return call_has_video(call) ? 1 : 0;
}

int baresip_video_set_size(unsigned w, unsigned h, double fps)
{
	struct config *cfg;
	if (w < 176 || w > 1920 || h < 144 || h > 1080 ||
	    (w & 1) || (h & 1) || fps < 5.0 || fps > 30.0)
		return -1;
	cfg = conf_config();
	cfg->video.width = w;
	cfg->video.height = h;
	cfg->video.fps = fps;
	return 0;
}

void baresip_video_get_size(unsigned *w, unsigned *h, double *fps)
{
	struct config *cfg = conf_config();
	if (w)
		*w = cfg->video.width;
	if (h)
		*h = cfg->video.height;
	if (fps)
		*fps = cfg->video.fps;
}

int baresip_video_set_source(const char *mod, const char *dev)
{
	struct config *cfg;
	if (!mod || !mod[0] || strlen(mod) >= sizeof(cfg->video.src_mod) ||
	    !dev || strlen(dev) >= sizeof(cfg->video.src_dev))
		return -1;
	cfg = conf_config();
	str_ncpy(cfg->video.src_mod, mod, sizeof(cfg->video.src_mod));
	str_ncpy(cfg->video.src_dev, dev, sizeof(cfg->video.src_dev));
	return 0;
}

int baresip_video_set_display(const char *mod, const char *dev)
{
	struct config *cfg;
	if (!mod || !mod[0] || strlen(mod) >= sizeof(cfg->video.disp_mod) ||
	    !dev || strlen(dev) >= sizeof(cfg->video.disp_dev))
		return -1;
	cfg = conf_config();
	str_ncpy(cfg->video.disp_mod, mod, sizeof(cfg->video.disp_mod));
	str_ncpy(cfg->video.disp_dev, dev, sizeof(cfg->video.disp_dev));
	return 0;
}

void baresip_video_stats_get(uint32_t *shown, uint32_t *skipped)
{
	if (shown)
		*shown = g_shown;
	if (skipped)
		*skipped = g_skipped;
}
