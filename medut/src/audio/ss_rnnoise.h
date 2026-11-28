/**
 * @file ss_rnnoise.h  SoftStudio: RNNoise filter (ss_rnnoise.c).
 * Defined only when SOFTSTUDIO_RNNOISE is set at build time.
 */

#ifndef SS_RNNOISE_H
#define SS_RNNOISE_H

#include "../core/mdt_mod.h"

#ifdef SOFTSTUDIO_RNNOISE
extern struct mdt_aufilt ss_rnnoise_filter;
#endif

#endif
