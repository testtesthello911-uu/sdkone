/**
 * @file ss_conf.h  SoftStudio: audio conference (mixminus).
 *
 * A conference is a set of calls whose audio is cross-fed: each member
 * hears the local user (mic) and the other members, and each member's
 * transmit carries the mic plus the other members' received audio.
 *
 * Implementation: a single mdt_aufilt ("ss_conf") registered in the
 * audio chain (processing.c, guarded SOFTSTUDIO_CONFERENCE).  Its
 * decode handler taps each member's decoded RX frame into the mixer;
 * its encode handler mixes the OTHER members' RX audio into the
 * member's TX frame (on top of the mic).  Samples are consumed from
 * a per-member FIFO in order, each exactly once (same-rate members
 * too, since v14 commit 7) — the old "latest RX frame" path
 * repeated/skipped whole frames on RX/TX clock drift.  The local
 * playout is untouched — each call's RX still plays on the speaker,
 * and the OS mixer combines the players.
 *
 * Transcoding (G.711 <-> Opus): a member whose RX rate differs from
 * the TX rate is RESAMPLED to the TX rate (libre auresamp for integer
 * ratios — 8k<->48k, 8k<->16k, 16k<->48k — linear interpolation
 * otherwise), mono only, when SOFTSTUDIO_TRANSCODE is on.  When it
 * is off, cross-rate members are skipped — that #ifdef in
 * ss_conf_tx_mix() IS the transcode OFF-gate (this layer knows the
 * rate, not the codec; the JNI layer additionally refuses a
 * cross-codec member at add time when the feature is off).  Every
 * skip increments the dropped-frame counter (and logs every 100th),
 * so a silent no-op mixer is visible instead of silent.
 * Frames older than 100 ms are ignored.
 *
 * The filter finds a call's conference from a global registry keyed by
 * the mdt_audio pointer (the aufilt handlers receive the mdt_audio);
 * no Medut struct is modified.  One conference object per conference;
 * several conferences may exist at once.
 */

#ifndef SS_CONF_H
#define SS_CONF_H

#include "../core/mdt_mod.h"

struct medut_conf;

/* The aufilt registered in the audio chain (processing.c). */
#ifdef SOFTSTUDIO_CONFERENCE
extern struct mdt_aufilt ss_conf_filter;
#endif

int  ss_conf_create(struct medut_conf **confp);
void ss_conf_destroy(struct medut_conf *conf);
int  ss_conf_add_call(struct medut_conf *conf,
		      const struct mdt_audio *au);
int  ss_conf_remove_call(struct medut_conf *conf,
			 const struct mdt_audio *au);
uint32_t ss_conf_member_count(const struct medut_conf *conf);

/* Mixer diagnostics (process-global counters, for tests / logs). */
uint64_t ss_conf_dropped_frames(void);
uint64_t ss_conf_resampled_frames(void);

#endif
