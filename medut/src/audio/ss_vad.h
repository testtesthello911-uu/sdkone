/**
 * @file ss_vad.h  SoftStudio: voice activity detection (ss_vad.c).
 * Defined only when SOFTSTUDIO_VAD is set at build time.
 */

#ifndef SS_VAD_H
#define SS_VAD_H

#include <stdbool.h>
#include <stdint.h>
#include "../core/mdt_mod.h"

#ifdef SOFTSTUDIO_VAD
extern struct mdt_aufilt ss_vad_filter;

/* Latest TX-frame VAD result (any call's TX chain): 1 = voiced,
 * 0 = unvoiced.  The VAD never modifies the audio — it is a meter
 * only (the actual silence suppression is Opus DTX, switched on by
 * the facade when this feature is on). */
int ss_vad_is_voiced(void);
void ss_vad_stats_get(uint32_t *voiced_frames, uint32_t *total_frames);

/* Runtime on/off (v14, S1-1); default ON. */
bool ss_vad_is_enabled(void);
void ss_vad_set_enabled(bool on);
#endif

#endif
