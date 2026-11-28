/**
 * @file conference.c  SoftStudio: public audio-conference API.
 * Thin dispatch wrappers over ss_conf.c (src/media), following the
 * medut_call_hold pattern in api/call.c (bsdk_dispatch_sync onto
 * re_main).  The conference handle is the internal struct medut_conf.
 */

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "bsdk.h"
#include "../sip/mdt_call.h"
#include "../media/ss_conf.h"


int medut_conference_create(medut_conf_handle_t *confp)
{
	if (!confp)
		return MEDUT_ERR_INVAL;

	/* ss_conf_create only touches the global list; no dispatch needed. */
	return ss_conf_create(confp);
}


int medut_conference_destroy(medut_conf_handle_t conf)
{
	if (!conf)
		return MEDUT_ERR_INVAL;

	ss_conf_destroy(conf);
	return 0;
}


typedef struct {
	struct medut_call *lc;
	struct medut_conf *conf;
	int result;
} conf_call_ctx_t;


static void conf_add_fn(void *arg)
{
	conf_call_ctx_t *ctx = arg;
	struct mdt_audio *au;

	if (!ctx->lc->ec) {
		ctx->result = ENOENT;
		return;
	}

	au = mdt_call_audio(ctx->lc->ec);
	if (!au) {
		ctx->result = ENOENT;
		return;
	}

	ctx->result = ss_conf_add_call(ctx->conf, au);
}


int medut_conference_add_call(medut_conf_handle_t conf,
			      medut_call_handle_t call)
{
	conf_call_ctx_t ctx;

	if (!conf || !call)
		return MEDUT_ERR_INVAL;

	ctx.lc = call;
	ctx.conf = conf;
	ctx.result = 0;

	int err = bsdk_dispatch_sync(conf_add_fn, &ctx);
	return err ? err : ctx.result;
}


static void conf_remove_fn(void *arg)
{
	conf_call_ctx_t *ctx = arg;
	struct mdt_audio *au;

	if (!ctx->lc->ec) {
		ctx->result = ENOENT;
		return;
	}

	au = mdt_call_audio(ctx->lc->ec);
	if (!au) {
		ctx->result = ENOENT;
		return;
	}

	ctx->result = ss_conf_remove_call(ctx->conf, au);
}


int medut_conference_remove_call(medut_conf_handle_t conf,
				 medut_call_handle_t call)
{
	conf_call_ctx_t ctx;

	if (!conf || !call)
		return MEDUT_ERR_INVAL;

	ctx.lc = call;
	ctx.conf = conf;
	ctx.result = 0;

	int err = bsdk_dispatch_sync(conf_remove_fn, &ctx);
	return err ? err : ctx.result;
}


uint32_t medut_conference_member_count(medut_conf_handle_t conf)
{
	if (!conf)
		return 0;

	return ss_conf_member_count(conf);
}
