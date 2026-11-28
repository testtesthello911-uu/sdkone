/**
 * @file ss_codecs.c  SoftStudio: extra audio codecs (G.722 / AMR-NB+WB /
 * Codec2), ported from baresip 4.13.0 modules (BSD-3-Clause).
 *
 * Registration follows the mdt_g711_init() / mdt_opus_init() pattern:
 * ss_codecs_init() is called from the stack init (src/core/stack.c)
 * after mdt_g711_init(); ss_codecs_close() from the stack close.
 * Each codec compiles in only when its SOFTSTUDIO_* define is set by
 * the build (build_deps.sh builds SpanDSP / opencore-amr / codec2).
 * Payload types: G.722 is static PT 9; AMR and Codec2 have no PT in
 * the struct — libre assigns dynamic PTs at SDP time (like Opus).
 */

#include <re.h>
#include "ss_codecs.h"

#ifdef SOFTSTUDIO_G722
int mdt_g722_init(void);
void mdt_g722_close(void);
#endif
#ifdef SOFTSTUDIO_AMR
int mdt_amr_init(void);
void mdt_amr_close(void);
#endif
#ifdef SOFTSTUDIO_CODEC2
int mdt_codec2_init(void);
void mdt_codec2_close(void);
#endif


int ss_codecs_init(void)
{
	int err = 0;

#ifdef SOFTSTUDIO_G722
	err = mdt_g722_init();
	if (err)
		return err;
#endif
#ifdef SOFTSTUDIO_AMR
	err = mdt_amr_init();
	if (err)
		return err;
#endif
#ifdef SOFTSTUDIO_CODEC2
	err = mdt_codec2_init();
	if (err)
		return err;
#endif

	return 0;
}


void ss_codecs_close(void)
{
#ifdef SOFTSTUDIO_CODEC2
	mdt_codec2_close();
#endif
#ifdef SOFTSTUDIO_AMR
	mdt_amr_close();
#endif
#ifdef SOFTSTUDIO_G722
	mdt_g722_close();
#endif
}
