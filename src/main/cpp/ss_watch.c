/* ss_watch.c — realtime hangup watcher (v6.4 design, adapted for SdkOne).
 *
 * The state machine is the BareSip v3 watcher (baresip_watch.c) with
 * SdkOne ops; the only structural change is the mutex: SdkOne's event
 * callback runs on re_main while the poll runs on the JNI watch
 * thread, so every entry point locks the watcher's mutex.  The ops
 * callbacks are invoked WITH the mutex held — they must not call back
 * into the watcher (the SdkOne ops only call the public medut_* API).
 */

#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <pthread.h>

#include "ss_watch.h"

struct ss_watch {
	struct ss_watch_ops ops;
	void *ops_arg;
	ss_watch_event_h *cb;
	void *cb_arg;
	struct ss_watch_config cfg;
	pthread_mutex_t lock;

	int active;
	int onhold;
	int closed;
	uint64_t grace_until;
	uint32_t last_rx;
	uint64_t last_change_ms;
	uint64_t last_refresh_ms;
	uint64_t refresh_sent_ms;
	int refresh_pending;
	int refresh_fail_count;  /* v14: consecutive failed refreshes (408 /
				  * sipsess-failed); peer-gone at 2 */
	uint64_t bye_at_ms;
	int bye_seen;
	uint32_t refresh_count;
	int peer_gone;
	uint64_t backup_at_ms;
	uint64_t last_stats_ms;
	char last_stats[128];
};

/* Build-time default (SOFTSTUDIO_HANGUP_WATCH, set by CMake from the
 * workflow hangup_watch input; 1 = on, 0 = off). The runtime API
 * setHangupWatch() can still change it later; the default only
 * decides what a fresh process starts with. */
#ifndef SOFTSTUDIO_HANGUP_WATCH
#define SOFTSTUDIO_HANGUP_WATCH 1
#endif

static struct ss_watch_config g_cfg = {
	SOFTSTUDIO_HANGUP_WATCH,
	SS_WATCH_REFRESH_DEF_MS, SS_WATCH_QUIET_DEF_MS, SS_WATCH_ACK_DEF_MS
};

int ss_watch_config_validate(const struct ss_watch_config *cfg)
{
	if (!cfg)
		return -1;
	if (cfg->enabled != 0 && cfg->enabled != 1)
		return -1;
	if (cfg->refresh_ms < SS_WATCH_REFRESH_MIN_MS ||
	    cfg->refresh_ms > SS_WATCH_REFRESH_MAX_MS)
		return -1;
	if (cfg->quiet_ms < SS_WATCH_QUIET_MIN_MS ||
	    cfg->quiet_ms > SS_WATCH_QUIET_MAX_MS)
		return -1;
	if (cfg->ack_ms < SS_WATCH_ACK_MIN_MS ||
	    cfg->ack_ms > SS_WATCH_ACK_MAX_MS)
		return -1;
	return 0;
}

int ss_watch_config_set(const struct ss_watch_config *cfg)
{
	if (ss_watch_config_validate(cfg) != 0)
		return -1;
	g_cfg = *cfg;
	return 0;
}

int ss_watch_config_get(struct ss_watch_config *cfg)
{
	if (!cfg)
		return -1;
	*cfg = g_cfg;
	return 0;
}

struct ss_watch *ss_watch_create(const struct ss_watch_ops *ops, void *arg,
				 ss_watch_event_h *cb, void *cb_arg)
{
	struct ss_watch *w;
	if (!ops)
		return NULL;
	w = calloc(1, sizeof(*w));
	if (!w)
		return NULL;
	w->ops = *ops;
	w->ops_arg = arg;
	w->cb = cb;
	w->cb_arg = cb_arg;
	w->cfg = g_cfg;
	pthread_mutex_init(&w->lock, NULL);
	w->last_stats[0] = '\0';
	return w;
}

void ss_watch_destroy(struct ss_watch *w)
{
	if (!w)
		return;
	pthread_mutex_destroy(&w->lock);
	free(w);
}

static int read_rx(struct ss_watch *w, uint32_t *rx)
{
	if (!w->ops.rx_packets)
		return -1;
	return w->ops.rx_packets(w->ops_arg, rx);
}

void ss_watch_start(struct ss_watch *w, uint64_t now_ms)
{
	uint32_t rx = 0;
	if (!w)
		return;
	pthread_mutex_lock(&w->lock);
	/* Pick up the current global config: setHangupWatch() may have
	 * changed the timings since this watcher was created, and the
	 * new values apply to the NEXT call (never mid-call). */
	w->cfg = g_cfg;
	w->active = 1;
	w->closed = 0;
	w->onhold = 0;
	w->peer_gone = 0;
	w->bye_seen = 0;
	w->bye_at_ms = 0;
	w->refresh_pending = 0;
	w->refresh_fail_count = 0;
	w->refresh_count = 0;
	w->backup_at_ms = 0;
	w->grace_until = 0;
	w->last_change_ms = now_ms;
	w->last_refresh_ms = now_ms;
	w->last_stats_ms = now_ms;
	if (read_rx(w, &rx) == 0)
		w->last_rx = rx;
	pthread_mutex_unlock(&w->lock);
}

void ss_watch_stop(struct ss_watch *w)
{
	if (!w)
		return;
	pthread_mutex_lock(&w->lock);
	w->active = 0;
	pthread_mutex_unlock(&w->lock);
}

int ss_watch_is_active(const struct ss_watch *w)
{
	int active;
	if (!w)
		return 0;
	pthread_mutex_lock((pthread_mutex_t *)&w->lock);
	active = w->active;
	pthread_mutex_unlock((pthread_mutex_t *)&w->lock);
	return active;
}

void ss_watch_net_changed(struct ss_watch *w, uint64_t now_ms)
{
	if (!w)
		return;
	pthread_mutex_lock(&w->lock);
	/* Fresh start: no verdicts for 6 s, and any pending refresh
	 * (its answer may have been lost in the change) is dropped. */
	w->grace_until = now_ms + SS_WATCH_NET_GRACE_MS;
	w->refresh_pending = 0;
	w->last_change_ms = now_ms;
	w->last_refresh_ms = now_ms;
	pthread_mutex_unlock(&w->lock);
}

void ss_watch_set_onhold(struct ss_watch *w, int onhold, uint64_t now_ms)
{
	uint32_t rx = 0;
	if (!w)
		return;
	pthread_mutex_lock(&w->lock);
	if (onhold && !w->onhold) {
		/* Entering hold: drop any pending refresh (hold is
		 * itself signalled by re-INVITE) and resnapshot. */
		w->refresh_pending = 0;
		w->last_change_ms = now_ms;
		w->last_refresh_ms = now_ms;
	}
	if (!onhold && w->onhold) {
		/* Resuming: resnapshot so the held period never trips
		 * the silence probe. */
		w->last_change_ms = now_ms;
		w->last_refresh_ms = now_ms;
	}
	w->onhold = onhold ? 1 : 0;
	if (read_rx(w, &rx) == 0)
		w->last_rx = rx;
	pthread_mutex_unlock(&w->lock);
}

void ss_watch_notify_remote_sdp(struct ss_watch *w, uint64_t now_ms)
{
	(void)now_ms;
	if (!w)
		return;
	pthread_mutex_lock(&w->lock);
	/* A remote SDP answer acks our re-INVITE (or the peer's own
	 * re-INVITE — clearing a pending refresh is still correct:
	 * the peer is alive and answering).  A live answer also resets
	 * the consecutive-failure count. */
	w->refresh_pending = 0;
	w->refresh_fail_count = 0;
	pthread_mutex_unlock(&w->lock);
}

void ss_watch_notify_bye(struct ss_watch *w, uint64_t now_ms)
{
	if (!w)
		return;
	pthread_mutex_lock(&w->lock);
	if (!w->active) {
		pthread_mutex_unlock(&w->lock);
		return;
	}
	/* BYE/CANCEL seen on the trace for our call: core normally
	 * closes the call at once; give it 300 ms, then check. */
	w->bye_seen = 1;
	w->bye_at_ms = now_ms;
	pthread_mutex_unlock(&w->lock);
}

/* A refresh failed (408 or a failed re-INVITE transaction).  Returns
 * true when this is the second consecutive failure (caller: peer
 * gone); false on the first — clears the pending refresh and makes
 * the next poll send a fresh one at once.  A 408 is one lost packet,
 * not a dead peer, and a single failure must not end a call. */
static bool refresh_failed(struct ss_watch *w, uint64_t now_ms)
{
	if (++w->refresh_fail_count < 2) {
		w->refresh_pending = 0;
		/* Due at once on the next poll: the poll tests
		 * now - last_refresh >= refresh_ms, and unsigned
		 * wraparound makes now - (now - refresh_ms) exactly
		 * refresh_ms even when now < refresh_ms. */
		w->last_refresh_ms = now_ms - w->cfg.refresh_ms;
		return false;
	}
	w->refresh_fail_count = 0;
	return true;
}


void ss_watch_notify_sip_failure(struct ss_watch *w, int scode,
				 uint64_t now_ms)
{
	char reason[64];
	if (!w)
		return;
	pthread_mutex_lock(&w->lock);
	if (!w->active || w->closed || w->peer_gone) {
		pthread_mutex_unlock(&w->lock);
		return;
	}
	/* A 408 (request timeout) retries once; 481/404/410 mean the
	 * dialog is gone and still close at once (v6.4 spec). */
	if (scode == 408 && !refresh_failed(w, now_ms)) {
		pthread_mutex_unlock(&w->lock);
		return;
	}
	/* A failure response to an in-dialog INVITE/UPDATE: the
	 * dialog is dead. Close at once (v6.4 spec). */
	snprintf(reason, sizeof(reason), "sip-failure-%d", scode);
	if (w->cb)
		w->cb(SS_WATCH_EV_PEER_GONE, reason, w->cb_arg);
	w->peer_gone = 1;
	w->refresh_pending = 0;
	if (w->ops.hangup)
		w->ops.hangup(w->ops_arg);
	w->backup_at_ms = now_ms + SS_WATCH_BACKUP_MS;
	pthread_mutex_unlock(&w->lock);
}

void ss_watch_notify_sipsess_failed(struct ss_watch *w, uint64_t now_ms)
{
	if (!w)
		return;
	pthread_mutex_lock(&w->lock);
	if (!w->active || w->closed || w->peer_gone) {
		pthread_mutex_unlock(&w->lock);
		return;
	}
	/* Only meaningful while a refresh is outstanding: the
	 * re-INVITE transaction failed, so the peer did not answer.
	 * First failure retries once, like a 408 (v14). */
	if (!w->refresh_pending) {
		pthread_mutex_unlock(&w->lock);
		return;
	}
	if (!refresh_failed(w, now_ms)) {
		pthread_mutex_unlock(&w->lock);
		return;
	}
	if (w->cb)
		w->cb(SS_WATCH_EV_PEER_GONE, "re-invite-failed", w->cb_arg);
	w->peer_gone = 1;
	w->refresh_pending = 0;
	if (w->ops.hangup)
		w->ops.hangup(w->ops_arg);
	w->backup_at_ms = now_ms + SS_WATCH_BACKUP_MS;
	pthread_mutex_unlock(&w->lock);
}

void ss_watch_notify_closed(struct ss_watch *w)
{
	if (!w)
		return;
	pthread_mutex_lock(&w->lock);
	w->closed = 1;
	w->active = 0;
	w->refresh_pending = 0;
	w->backup_at_ms = 0;
	pthread_mutex_unlock(&w->lock);
}

static void peer_gone(struct ss_watch *w, uint64_t now_ms, const char *reason)
{
	if (w->peer_gone)
		return;
	w->peer_gone = 1;
	w->refresh_pending = 0;
	if (w->cb)
		w->cb(SS_WATCH_EV_PEER_GONE, reason, w->cb_arg);
	if (w->ops.hangup)
		w->ops.hangup(w->ops_arg);
	w->backup_at_ms = now_ms + SS_WATCH_BACKUP_MS;
}

static void send_refresh(struct ss_watch *w, uint64_t now_ms)
{
	if (!w->ops.modify)
		return;
	if (w->ops.modify(w->ops_arg) != 0) {
		/* re-INVITE could not be sent (no session yet, ...):
		 * do not mark pending; the next tick retries when due. */
		return;
	}
	w->refresh_pending = 1;
	w->refresh_sent_ms = now_ms;
	w->last_refresh_ms = now_ms;
	w->refresh_count++;
}

void ss_watch_poll(struct ss_watch *w, uint64_t now_ms)
{
	uint32_t rx = 0;
	int have_rx = 0;
	int onhold = 0;

	if (!w)
		return;
	pthread_mutex_lock(&w->lock);
	if (!w->active || !w->cfg.enabled || w->closed) {
		pthread_mutex_unlock(&w->lock);
		return;
	}

	/* Hold: pause everything and resnapshot, so the held period
	 * can never trip the silence probe on resume. */
	if (w->ops.is_onhold)
		onhold = w->ops.is_onhold(w->ops_arg) ? 1 : 0;
	if (w->onhold || onhold) {
		if (read_rx(w, &rx) == 0)
			w->last_rx = rx;
		w->last_change_ms = now_ms;
		w->last_refresh_ms = now_ms;
		w->refresh_pending = 0;
		pthread_mutex_unlock(&w->lock);
		return;
	}

	/* Network-change grace: no verdicts, resnapshot. */
	if (now_ms < w->grace_until) {
		if (read_rx(w, &rx) == 0)
			w->last_rx = rx;
		w->last_change_ms = now_ms;
		w->last_refresh_ms = now_ms;
		pthread_mutex_unlock(&w->lock);
		return;
	}

	have_rx = (read_rx(w, &rx) == 0);
	if (have_rx) {
		if (rx != w->last_rx) {
			w->last_rx = rx;
			w->last_change_ms = now_ms;
		}
	}

	/* A pending refresh that is never answered: peer gone. */
	if (w->refresh_pending) {
		if (now_ms - w->refresh_sent_ms >= w->cfg.ack_ms) {
			peer_gone(w, now_ms, "refresh-no-answer");
			/* fall through: backup timer + stats still run */
		}
	}
	else if (have_rx) {
		/* Silence probe: RX frozen for quiet_ms -> refresh now. */
		if (now_ms - w->last_change_ms >= w->cfg.quiet_ms) {
			send_refresh(w, now_ms);
		}
		/* Periodic session refresh. */
		else if (now_ms - w->last_refresh_ms >= w->cfg.refresh_ms) {
			send_refresh(w, now_ms);
		}
	}

	/* BYE/CANCEL seen on trace: if core has not closed the call
	 * 300 ms later, close it ourselves. */
	if (w->bye_at_ms && now_ms >= w->bye_at_ms + SS_WATCH_BYE_GRACE_MS) {
		w->bye_at_ms = 0;
		if (!w->closed)
			peer_gone(w, now_ms, "bye-not-processed");
	}

	/* Backup hangup 1.5 s after PEER_GONE if still up. */
	if (w->backup_at_ms && now_ms >= w->backup_at_ms) {
		w->backup_at_ms = 0;
		if (!w->closed && w->ops.hangup)
			w->ops.hangup(w->ops_arg);
	}

	/* CALL_STATS every 2 s (RTCP: loss / jitter / rtt). */
	if (now_ms - w->last_stats_ms >= SS_WATCH_STATS_MS) {
		int loss = 0;
		uint32_t jit = 0, rtt = 0;
		w->last_stats_ms = now_ms;
		if (w->ops.rtcp_stats &&
		    w->ops.rtcp_stats(w->ops_arg, &loss, &jit, &rtt) == 0) {
			snprintf(w->last_stats, sizeof(w->last_stats),
				 "loss=%d;jitter=%u;rtt=%u", loss, jit, rtt);
			if (w->cb)
				w->cb(SS_WATCH_EV_STATS, w->last_stats,
				      w->cb_arg);
		}
	}
	pthread_mutex_unlock(&w->lock);
}

void ss_watch_stats_get(const struct ss_watch *w, uint32_t *refresh_sent,
			int *peer_gone, int *bye_seen,
			char *stats, size_t size)
{
	if (!w)
		return;
	pthread_mutex_lock((pthread_mutex_t *)&w->lock);
	if (refresh_sent)
		*refresh_sent = w->refresh_count;
	if (peer_gone)
		*peer_gone = w->peer_gone;
	if (bye_seen)
		*bye_seen = w->bye_seen;
	if (stats && size > 0) {
		strncpy(stats, w->last_stats, size - 1);
		stats[size - 1] = '\0';
	}
	pthread_mutex_unlock((pthread_mutex_t *)&w->lock);
}
