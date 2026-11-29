/**
 * @file ss_limiter.h
 *
 * Soft limiter aufilt (v14, SoftDial v5.19) — peak clamp ±0.98, TX last
 * and RX first.  See ss_limiter.c.
 */

#ifndef SS_LIMITER_H
#define SS_LIMITER_H

#include "../core/mdt_mod.h"

extern struct mdt_aufilt ss_limiter_filter;

#endif
