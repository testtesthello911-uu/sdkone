/* baresip_watch.c — realtime hangup watcher (see baresip_watch.h).
 *
 * Single-threaded: every function here must run on the libre main
 * loop thread (the bevent handler, the SIP trace handler and the tmr
 * driver all run there). No locks.
 *
 * The fast path never replaces the backstop: core BYE handling +
 * rtp_timeout=60 s stay active. The watcher only adds earlier
 * detection (silence probe ~3.5 s + re-INVITE ack 9 s) and the
 * CALL_PEER_GONE event.
 */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#include <re.h>
#include <baresip.h>

#include "baresip_watch.h"

struct watch {
	struct watch_ops ops;
	void *ops_arg;
	watch_event_h *cb;
	void *cb_arg;
	struct watch_config cfg;

	int active;
	int onhold;
	int closed;
	uint64_t grace_until;
	uint32_t last_rx;
	uint64_t last_change_ms;
	uint64_t last_refresh_ms;
	uint64_t refresh_sent_ms;
	int refresh_pending;
	uint64_t bye_at_ms;
	int bye_seen;
	uint32_t refresh_count;
	int peer_gone;
	uint64_t backup_at_ms;
	uint64_t last_stats_ms;
	char last_stats[128];
};

/* Build-time default for the watcher (BARESIPSIP_HANGUP_WATCH, set
 * by CMake / build_host_jni.sh from the workflow hangup_watch input;
 * 1 = on, 0 = off). The runtime API setHangupWatch() can still
 * change it later; the default only decides what a fresh process
 * starts with. */
#ifndef BARESIPSIP_HANGUP_WATCH
#define BARESIPSIP_HANGUP_WATCH 1
#endif

static struct watch_config g_cfg = {
	BARESIPSIP_HANGUP_WATCH, WATCH_REFRESH_DEF_MS, WATCH_QUIET_DEF_MS, WATCH_ACK_DEF_MS
};

int watch_config_validate(const struct watch_config *cfg)
{
	if (!cfg)
		return -1;
	if (cfg->enabled != 0 && cfg->enabled != 1)
		return -1;
	if (cfg->refresh_ms < WATCH_REFRESH_MIN_MS ||
	    cfg->refresh_ms > WATCH_REFRESH_MAX_MS)
		return -1;
	if (cfg->quiet_ms < WATCH_QUIET_MIN_MS ||
	    cfg->quiet_ms > WATCH_QUIET_MAX_MS)
		return -1;
	if (cfg->ack_ms < WATCH_ACK_MIN_MS ||
	    cfg->ack_ms > WATCH_ACK_MAX_MS)
		return -1;
	return 0;
}

int watch_config_set(const struct watch_config *cfg)
{
	if (watch_config_validate(cfg) != 0)
		return -1;
	g_cfg = *cfg;
	return 0;
}

int watch_config_get(struct watch_config *cfg)
{
	if (!cfg)
		return -1;
	*cfg = g_cfg;
	return 0;
}

struct watch *watch_create(const struct watch_ops *ops, void *arg,
			   watch_event_h *cb, void *cb_arg)
{
	struct watch *w;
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
	w->last_stats[0] = '\0';
	return w;
}

void watch_destroy(struct watch *w)
{
	if (!w)
		return;
	free(w);
}

static int read_rx(struct watch *w, uint32_t *rx)
{
	if (!w->ops.rx_packets)
		return -1;
	return w->ops.rx_packets(w->ops_arg, rx);
}

void watch_start(struct watch *w, uint64_t now_ms)
{
	uint32_t rx = 0;
	if (!w)
		return;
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
	w->refresh_count = 0;
	w->backup_at_ms = 0;
	w->grace_until = 0;
	w->last_change_ms = now_ms;
	w->last_refresh_ms = now_ms;
	w->last_stats_ms = now_ms;
	if (read_rx(w, &rx) == 0)
		w->last_rx = rx;
}

void watch_stop(struct watch *w)
{
	if (!w)
		return;
	w->active = 0;
}

int watch_is_active(const struct watch *w)
{
	return w ? w->active : 0;
}

void watch_net_changed(struct watch *w, uint64_t now_ms)
{
	if (!w)
		return;
	/* Fresh start: no verdicts for 6 s, and any pending refresh
	 * (its answer may have been lost in the change) is dropped. */
	w->grace_until = now_ms + WATCH_NET_GRACE_MS;
	w->refresh_pending = 0;
	w->last_change_ms = now_ms;
	w->last_refresh_ms = now_ms;
}

void watch_set_onhold(struct watch *w, int onhold, uint64_t now_ms)
{
	uint32_t rx = 0;
	if (!w)
		return;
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
}

void watch_notify_remote_sdp(struct watch *w, uint64_t now_ms)
{
	(void)now_ms;
	if (!w)
		return;
	/* A remote SDP answer acks our re-INVITE (or the peer's own
	 * re-INVITE — clearing a pending refresh is still correct:
	 * the peer is alive and answering). */
	w->refresh_pending = 0;
}

void watch_notify_bye(struct watch *w, uint64_t now_ms)
{
	if (!w || !w->active)
		return;
	/* BYE/CANCEL seen on the trace for our call: core normally
	 * closes the call at once; give it 300 ms, then check. */
	w->bye_seen = 1;
	w->bye_at_ms = now_ms;
}

void watch_notify_sip_failure(struct watch *w, int scode, uint64_t now_ms)
{
	char reason[64];
	if (!w || !w->active || w->closed || w->peer_gone)
		return;
	/* A failure response to an in-dialog INVITE/UPDATE: the
	 * dialog is dead. Close at once (v6.4 spec). */
	re_snprintf(reason, sizeof(reason),
		    "sip-failure-%d", scode);
	if (w->cb)
		w->cb(WATCH_EV_PEER_GONE, reason, w->cb_arg);
	w->peer_gone = 1;
	w->refresh_pending = 0;
	if (w->ops.hangup)
		w->ops.hangup(w->ops_arg);
	w->backup_at_ms = now_ms + WATCH_BACKUP_MS;
}

void watch_notify_sipsess_failed(struct watch *w, uint64_t now_ms)
{
	if (!w || !w->active || w->closed || w->peer_gone)
		return;
	/* Only meaningful while a refresh is outstanding: the
	 * re-INVITE transaction failed, so the peer did not answer. */
	if (!w->refresh_pending)
		return;
	if (w->cb)
		w->cb(WATCH_EV_PEER_GONE, "re-invite-failed", w->cb_arg);
	w->peer_gone = 1;
	w->refresh_pending = 0;
	if (w->ops.hangup)
		w->ops.hangup(w->ops_arg);
	w->backup_at_ms = now_ms + WATCH_BACKUP_MS;
}

void watch_notify_closed(struct watch *w)
{
	if (!w)
		return;
	w->closed = 1;
	w->active = 0;
	w->refresh_pending = 0;
	w->backup_at_ms = 0;
}

static void peer_gone(struct watch *w, uint64_t now_ms, const char *reason)
{
	if (w->peer_gone)
		return;
	w->peer_gone = 1;
	w->refresh_pending = 0;
	if (w->cb)
		w->cb(WATCH_EV_PEER_GONE, reason, w->cb_arg);
	if (w->ops.hangup)
		w->ops.hangup(w->ops_arg);
	w->backup_at_ms = now_ms + WATCH_BACKUP_MS;
}

static void send_refresh(struct watch *w, uint64_t now_ms)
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

void watch_poll(struct watch *w, uint64_t now_ms)
{
	uint32_t rx = 0;
	int have_rx = 0;
	int onhold = 0;

	if (!w || !w->active || !w->cfg.enabled || w->closed)
		return;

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
		return;
	}

	/* Network-change grace: no verdicts, resnapshot. */
	if (now_ms < w->grace_until) {
		if (read_rx(w, &rx) == 0)
			w->last_rx = rx;
		w->last_change_ms = now_ms;
		w->last_refresh_ms = now_ms;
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
	if (w->bye_at_ms && now_ms >= w->bye_at_ms + WATCH_BYE_GRACE_MS) {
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
	if (now_ms - w->last_stats_ms >= WATCH_STATS_MS) {
		int loss = 0;
		uint32_t jit = 0, rtt = 0;
		w->last_stats_ms = now_ms;
		if (w->ops.rtcp_stats &&
		    w->ops.rtcp_stats(w->ops_arg, &loss, &jit, &rtt) == 0) {
			re_snprintf(w->last_stats, sizeof(w->last_stats),
				    "loss=%d;jitter=%u;rtt=%u", loss, jit, rtt);
			if (w->cb)
				w->cb(WATCH_EV_STATS, w->last_stats, w->cb_arg);
		}
	}
}

void watch_stats_get(const struct watch *w, uint32_t *refresh_sent,
		     int *peer_gone, int *bye_seen,
		     char *stats, size_t size)
{
	if (!w)
		return;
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
}

/* ---- baresip auto-attach integration ---- */

static struct watch *g_watch;
static struct call *g_call;  /* NOT owned: the UA owns the call. */
static watch_event_h *g_cb;
static void *g_cb_arg;
static int g_enabled;
static int g_trace_installed;
static struct tmr g_tmr;

static int real_modify(void *arg)
{
	struct call *call = arg;
	if (!call)
		return -1;
	return call_modify(call);
}

static int real_hangup(void *arg)
{
	struct call *call = arg;
	if (!call)
		return -1;
	call_hangup(call, 0, "peer gone");
	return 0;
}

static int real_rx(void *arg, uint32_t *rx)
{
	struct call *call = arg;
	struct audio *au;
	struct stream *strm;
	const struct rtcp_stats *s;
	if (!call || !rx)
		return -1;
	au = call_audio(call);
	if (!au)
		return -1;
	strm = audio_strm(au);
	if (!strm)
		return -1;
	s = stream_rtcp_stats(strm);
	if (!s)
		return -1;
	*rx = s->rx.sent;
	return 0;
}

static int real_rtcp(void *arg, int *loss, uint32_t *jit_ms, uint32_t *rtt_ms)
{
	struct call *call = arg;
	struct audio *au;
	struct stream *strm;
	const struct rtcp_stats *s;
	if (!call || !loss || !jit_ms || !rtt_ms)
		return -1;
	au = call_audio(call);
	if (!au)
		return -1;
	strm = audio_strm(au);
	if (!strm)
		return -1;
	s = stream_rtcp_stats(strm);
	if (!s)
		return -1;
	*loss = s->rx.lost;
	*jit_ms = s->rx.jit / 1000;
	*rtt_ms = s->rtt / 1000;
	return 0;
}

static int real_onhold(void *arg)
{
	struct call *call = arg;
	if (!call)
		return 0;
	return call_is_onhold(call) ? 1 : 0;
}

static const char *real_call_id(void *arg)
{
	struct call *call = arg;
	if (!call)
		return NULL;
	return call_id(call);
}

static const struct watch_ops g_ops = {
	real_modify,
	real_hangup,
	real_rx,
	real_rtcp,
	real_onhold,
	real_call_id,
};

/* Find a header value (case-insensitive name) in a SIP packet.
 * Returns 0 and sets *val / *vlen (trimmed, without CRLF) on success. */
static int find_header(const uint8_t *pkt, size_t len, const char *name,
		       const uint8_t **val, size_t *vlen)
{
	size_t nlen = strlen(name);
	size_t i;
	for (i = 0; i + nlen < len; i++) {
		size_t j;
		int match = 1;
		/* Header starts at packet start or after CRLF. */
		if (i > 0 && !(pkt[i-1] == '\n'))
			continue;
		for (j = 0; j < nlen; j++) {
			char a = (char)pkt[i+j], b = name[j];
			if (a >= 'A' && a <= 'Z') a += 32;
			if (b >= 'A' && b <= 'Z') b += 32;
			if (a != b) { match = 0; break; }
		}
		if (!match)
			continue;
		/* value starts after the name; skip spaces/tabs */
		{
			size_t s = i + nlen;
			size_t e;
			while (s < len && (pkt[s] == ' ' || pkt[s] == '\t'))
				s++;
			e = s;
			while (e + 1 < len && !(pkt[e] == '\r' && pkt[e+1] == '\n'))
				e++;
			/* trim trailing spaces */
			while (e > s && (pkt[e-1] == ' ' || pkt[e-1] == '\t'))
				e--;
			*val = pkt + s;
			*vlen = e - s;
			return 0;
		}
	}
	return -1;
}

static int header_equals(const uint8_t *pkt, size_t len, const char *name,
			 const char *expect)
{
	const uint8_t *val = NULL;
	size_t vlen = 0, elen;
	if (!expect)
		return 0;
	if (find_header(pkt, len, name, &val, &vlen) != 0)
		return 0;
	elen = strlen(expect);
	return vlen == elen && memcmp(val, expect, elen) == 0;
}

static void watch_trace_handler(bool tx, enum sip_transp tp,
				const struct sa *src, const struct sa *dst,
				const uint8_t *pkt, size_t len, void *arg)
{
	(void)arg;
	/* Replicate baresip's own trace logging (uag.c
	 * sip_trace_handler) so the wire record stays in the log. */
	re_printf("\x1b[36;1m"
		  "%H#\n"
		  "%s %J -> %J\n"
		  "%b"
		  "\x1b[;m\n"
		  ,
		  fmt_timestamp, NULL,
		  sip_transp_name(tp), src, dst, pkt, len);

	/* Parse received packets only, and only while a call is watched. */
	if (tx || !g_watch || !g_call || !pkt || len == 0)
		return;
	if (!watch_is_active(g_watch))
		return;

	/* First line, up to CRLF. */
	{
		size_t e = 0;
		char line[128];
		size_t ll;
		const char *cid;
		uint64_t now = tmr_jiffies();
		while (e + 1 < len && !(pkt[e] == '\r' && pkt[e+1] == '\n'))
			e++;
		ll = e < sizeof(line) - 1 ? e : sizeof(line) - 1;
		memcpy(line, pkt, ll);
		line[ll] = '\0';

		cid = real_call_id(g_call);
		if (!cid)
			return;

		/* BYE / CANCEL for our call. */
		if (strncmp(line, "BYE ", 4) == 0 ||
		    strncmp(line, "CANCEL ", 7) == 0) {
			if (header_equals(pkt, len, "Call-ID:", cid))
				watch_notify_bye(g_watch, now);
			return;
		}

		/* Responses to an in-dialog request. */
		if (strncmp(line, "SIP/2.0 ", 8) == 0) {
			const uint8_t *cseq = NULL;
			size_t cseq_len = 0;
			int status = atoi(line + 8);
			size_t i;
			int is_invite = 0;
			if (!header_equals(pkt, len, "Call-ID:", cid))
				return;
			if (find_header(pkt, len, "CSeq:", &cseq, &cseq_len) != 0)
				return;
			/* CSeq value is "<num> <METHOD>"; look for INVITE
			 * or UPDATE after the number. */
			for (i = 0; i + 6 <= cseq_len; i++) {
				if (memcmp(cseq + i, "INVITE", 6) == 0 ||
				    (i + 6 <= cseq_len &&
				     memcmp(cseq + i, "UPDATE", 6) == 0)) {
					is_invite = 1;
					break;
				}
			}
			if (!is_invite)
				return;
			if (status == 200) {
				watch_notify_remote_sdp(g_watch, now);
			}
			else if (status == 481 || status == 408 ||
				 status == 404 || status == 410) {
				watch_notify_sip_failure(g_watch, status, now);
			}
		}
	}
}

static void tick(void *arg)
{
	(void)arg;
	if (g_watch && g_call) {
		watch_poll(g_watch, tmr_jiffies());
		tmr_start(&g_tmr, WATCH_TICK_MS, tick, NULL);
	}
}

static void attach_call(struct call *call)
{
	uint64_t now = tmr_jiffies();
	if (g_call || !call)
		return;
	g_call = call;
	if (!g_watch) {
		g_watch = watch_create(&g_ops, g_call, g_cb, g_cb_arg);
		if (!g_watch) {
			g_call = NULL;
			return;
		}
	}
	else {
		/* Reuse the watcher for the next call: rebind ops_arg. */
		g_watch->ops_arg = g_call;
		g_watch->cb = g_cb;
		g_watch->cb_arg = g_cb_arg;
	}
	watch_start(g_watch, now);
	if (!g_trace_installed && uag_sip()) {
		sip_set_trace_handler(uag_sip(), watch_trace_handler);
		g_trace_installed = 1;
	}
	tmr_init(&g_tmr);
	tmr_start(&g_tmr, WATCH_TICK_MS, tick, NULL);
}

static void detach_call(void)
{
	tmr_cancel(&g_tmr);
	if (g_watch)
		watch_stop(g_watch);
	g_call = NULL;
}

static void bevent_handler(enum bevent_ev ev, struct bevent *event, void *arg)
{
	struct call *call = bevent_get_call(event);
	uint64_t now = tmr_jiffies();
	(void)arg;
	if (!g_enabled)
		return;
	if (ev == BEVENT_CALL_ESTABLISHED) {
		if (call && !g_call)
			attach_call(call);
		return;
	}
	if (!g_watch || !g_call || call != g_call)
		return;
	switch (ev) {
	case BEVENT_CALL_CLOSED:
		watch_notify_closed(g_watch);
		if (g_cb)
			g_cb(WATCH_EV_CLOSED, "closed", g_cb_arg);
		detach_call();
		break;
	case BEVENT_CALL_HOLD:
		watch_set_onhold(g_watch, 1, now);
		break;
	case BEVENT_CALL_RESUME:
		watch_set_onhold(g_watch, 0, now);
		break;
	case BEVENT_CALL_REMOTE_SDP:
		watch_notify_remote_sdp(g_watch, now);
		break;
	case BEVENT_SIPSESS_FAILED:
		watch_notify_sipsess_failed(g_watch, now);
		break;
	default:
		break;
	}
}

int watch_baresip_enable(int enabled)
{
	if (enabled) {
		if (g_enabled)
			return 0;
		/* No UA is needed yet: bevent_register is just a list
		 * append, and the SIP trace handler is installed lazily
		 * in attach_call() (guarded by uag_sip()) once the first
		 * call is established. A UA only exists after the app
		 * creates an account — the watcher must be enableable
		 * before that (e.g. from setHangupWatch at app start). */
		g_enabled = 1;
		return bevent_register(bevent_handler, NULL);
	}
	watch_baresip_disable();
	return 0;
}

void watch_baresip_disable(void)
{
	if (!g_enabled)
		return;
	g_enabled = 0;
	detach_call();
	bevent_unregister(bevent_handler);
	/* The trace handler stays installed: it only logs (like
	 * baresip's own handler) once no call is watched. */
}

int watch_baresip_is_enabled(void)
{
	return g_enabled;
}

/* The currently watched call (NOT owned — the UA owns it), or NULL
 * when no call is established. The video toggle uses it. */
struct call *watch_baresip_call_get(void)
{
	return g_call;
}

void watch_baresip_set_event_cb(watch_event_h *cb, void *arg)
{
	g_cb = cb;
	g_cb_arg = arg;
	if (g_watch) {
		g_watch->cb = cb;
		g_watch->cb_arg = arg;
	}
}

void watch_baresip_stats_get(uint32_t *refresh_sent, int *peer_gone,
			     int *bye_seen, char *stats, size_t size)
{
	if (!g_watch) {
		if (refresh_sent)
			*refresh_sent = 0;
		if (peer_gone)
			*peer_gone = 0;
		if (bye_seen)
			*bye_seen = 0;
		if (stats && size > 0)
			stats[0] = '\0';
		return;
	}
	watch_stats_get(g_watch, refresh_sent, peer_gone, bye_seen,
			stats, size);
}
