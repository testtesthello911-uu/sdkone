/**
 * @file video.c  SoftStudio: public video API (medut_call_set_video,
 * medut_call_reinvite, medut_video_set_enabled, medut_call_has_video).
 *
 * Thin dispatch wrappers over the internal mdt_call_* functions
 * (src/sip/call.c) and ss_video.c, following the medut_call_hold
 * pattern in api/call.c (bsdk_dispatch_sync onto re_main).
 */

#include <stdbool.h>
#include <string.h>
#include "bsdk.h"
#include "../sip/mdt_call.h"
#include "../media/ss_video.h"


/* ── medut_video_set_enabled / medut_video_enabled ─────────────────────── */

bool medut_video_set_enabled(bool enabled)
{
#ifdef SOFTSTUDIO_VIDEO
	bool prev = ss_video_enabled();
	ss_video_set_enabled(enabled);
	return prev;
#else
	(void)enabled;
	return false;
#endif
}


bool medut_video_enabled(void)
{
#ifdef SOFTSTUDIO_VIDEO
	return ss_video_enabled();
#else
	return false;
#endif
}


/* ── medut_video_set_preferred_codec ──────────────────────────────────── */

int medut_video_set_preferred_codec(const char *name)
{
#ifdef SOFTSTUDIO_VIDEO
	return ss_video_set_preferred_codec(name) == 0
		? 0 : MEDUT_ERR_INVAL;
#else
	(void)name;
	return MEDUT_ERR_INVAL;
#endif
}


/* ── medut_call_set_video ─────────────────────────────────────────────── */

typedef struct {
	struct medut_call *lc;
	bool enabled;
	int result;
} set_video_ctx_t;


static void set_video_fn(void *arg)
{
	set_video_ctx_t *ctx = arg;

	if (!ctx->lc->ec) {
		ctx->result = ENOENT;
		return;
	}

	ctx->result = mdt_call_set_video(ctx->lc->ec, ctx->enabled);
}


int medut_call_set_video(medut_call_handle_t call, bool enabled)
{
	set_video_ctx_t ctx;

	if (!call)
		return MEDUT_ERR_INVAL;

	ctx.lc = call;
	ctx.enabled = enabled;
	ctx.result = 0;

	int err = bsdk_dispatch_sync(set_video_fn, &ctx);
	return err ? err : ctx.result;
}


/* ── medut_call_reinvite ──────────────────────────────────────────────── */

typedef struct {
	struct medut_call *lc;
	int result;
} reinvite_ctx_t;


static void reinvite_fn(void *arg)
{
	reinvite_ctx_t *ctx = arg;

	if (!ctx->lc->ec) {
		ctx->result = ENOENT;
		return;
	}

	ctx->result = mdt_call_modify(ctx->lc->ec);
}


int medut_call_reinvite(medut_call_handle_t call)
{
	reinvite_ctx_t ctx;

	if (!call)
		return MEDUT_ERR_INVAL;

	ctx.lc = call;
	ctx.result = 0;

	int err = bsdk_dispatch_sync(reinvite_fn, &ctx);
	return err ? err : ctx.result;
}


/* ── medut_call_has_video ─────────────────────────────────────────────── */

typedef struct {
	struct medut_call *lc;
	bool result;
} has_video_ctx_t;


static void has_video_fn(void *arg)
{
	has_video_ctx_t *ctx = arg;

	/* Negotiated video, not merely an allocated stream: a video
	 * stream exists from the first offer on, long before anything
	 * is negotiated — and after the peer removes video. */
	ctx->result = ctx->lc->ec &&
		mdt_call_has_negotiated_video(ctx->lc->ec);
}


bool medut_call_has_video(medut_call_handle_t call)
{
	has_video_ctx_t ctx;

	if (!call)
		return false;

	ctx.lc = call;
	ctx.result = false;

	(void)bsdk_dispatch_sync(has_video_fn, &ctx);
	return ctx.result;
}


/* ── medut_call_offer_has_video ───────────────────────────────────────── */

typedef struct {
	struct medut_call *lc;
	bool result;
} offer_has_video_ctx_t;


static void offer_has_video_fn(void *arg)
{
	offer_has_video_ctx_t *ctx = arg;

	ctx->result = ctx->lc->ec &&
		mdt_call_offer_has_video(ctx->lc->ec);
}


bool medut_call_offer_has_video(medut_call_handle_t call)
{
	offer_has_video_ctx_t ctx;

	if (!call)
		return false;

	ctx.lc = call;
	ctx.result = false;

	(void)bsdk_dispatch_sync(offer_has_video_fn, &ctx);
	return ctx.result;
}
