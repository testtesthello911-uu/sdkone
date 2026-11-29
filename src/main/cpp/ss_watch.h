/* ss_watch.h — realtime hangup watcher (v6.4 design, adapted for the
 * SoftStudio AAR / SdkOne).
 *
 * What it does: watches ONE established call and decides the peer is
 * gone BEFORE the 60 s rtp_timeout backstop fires. Three detectors
 * (v6.4 spec):
 *   (a) SIP trace: a BYE/CANCEL for our call closes it 300 ms later
 *       if the core has not closed it already; a 481/404/410
 *       to an in-dialog INVITE/UPDATE closes it at once.  A 408
 *       (request timeout — one lost packet, not a dead peer) retries
 *       once: only the second consecutive 408 closes the call (v14).
 *   (b) Session refresh: in-dialog re-INVITE every refresh_ms
 *       (default 300 s); no answer within ack_ms (default 15 s) means
 *       the peer is gone.  A failed refresh transaction retries once
 *       before the verdict (v14), same as a 408.
 *   (c) Silence probe: the received-RTP-packet counter frozen for
 *       quiet_ms (default 8 s) triggers an immediate refresh (a
 *       muted-but-alive peer answers and the call stays).
 * On peer-gone the watcher emits SS_WATCH_EV_PEER_GONE (with a reason),
 * then hangs the call up itself; if the call is still up 1.5 s later
 * it hangs up once more. The 60 s rtp_timeout + core BYE handling
 * stay as the backstop — this watcher is the fast path, it never
 * replaces them.
 *
 * Rules: no verdicts for 6 s after a network change
 * (ss_watch_net_changed); no probes while the call is on hold (local
 * or peer hold). All timing lives in ss_watch_poll(now_ms) so the
 * logic is unit-testable with a fake clock. Threading: the poll runs
 * on the JNI watch thread, the notifications arrive on SdkOne's re_main
 * (event callback) — the watcher serializes both with its own mutex.
 */
#ifndef SS_WATCH_H
#define SS_WATCH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SS_WATCH_EV_PEER_GONE 1
#define SS_WATCH_EV_STATS     2
#define SS_WATCH_EV_CLOSED    3

/* Validated ranges (v6.4 setHangupWatch API).  v14: the refresh default
 * is 300 s (was 20 s — a re-INVITE every 20 s is 180/hour of churn on a
 * call that may run for hours, and each one is a chance for a
 * middlebox to eat the answer); quiet-probe 8 s, ack 15 s. */
#define SS_WATCH_REFRESH_MIN_MS 5000
#define SS_WATCH_REFRESH_MAX_MS 300000
#define SS_WATCH_QUIET_MIN_MS   1500
#define SS_WATCH_QUIET_MAX_MS   30000
#define SS_WATCH_ACK_MIN_MS     3000
#define SS_WATCH_ACK_MAX_MS     30000

#define SS_WATCH_REFRESH_DEF_MS 300000
#define SS_WATCH_QUIET_DEF_MS   8000
#define SS_WATCH_ACK_DEF_MS     15000

/* 6 s after a network change: no verdicts. */
#define SS_WATCH_NET_GRACE_MS   6000
/* BYE/CANCEL seen on trace: give core 300 ms to close it first. */
#define SS_WATCH_BYE_GRACE_MS   300
/* After PEER_GONE + hangup: force a second hangup if still up. */
#define SS_WATCH_BACKUP_MS      1500
/* Tick interval of the poll thread; stats every 2 s. */
#define SS_WATCH_TICK_MS        500
#define SS_WATCH_STATS_MS       2000

struct ss_watch_config {
	int enabled;
	uint32_t refresh_ms;
	uint32_t quiet_ms;
	uint32_t ack_ms;
};

typedef void (ss_watch_event_h)(int ev, const char *text, void *arg);

/* How the watcher talks to a call. The SdkOne implementation is
 * ss_watch_ops_medut() in softstudio_jni.c (medut_call_reinvite /
 * medut_call_end / medut_call_get_stats / medut_call_is_held /
 * medut_call_get_info); tests supply stubs. */
struct ss_watch_ops {
	/* Send an in-dialog re-INVITE. Returns 0 on success. */
	int (*modify)(void *arg);
	/* Hang the call up. Returns 0 on success. */
	int (*hangup)(void *arg);
	/* Received RTP packets so far; 0 = ok, -1 = unavailable
	 * (no audio stream yet — the watcher skips the silence
	 * check that tick instead of guessing). */
	int (*rx_packets)(void *arg, uint32_t *rx);
	/* RTCP stats for CALL_STATS: loss (packets), jitter (ms),
	 * rtt (ms). 0 = ok, -1 = unavailable. */
	int (*rtcp_stats)(void *arg, int *loss, uint32_t *jit_ms,
			  uint32_t *rtt_ms);
	/* 1 = call on hold, 0 = not. */
	int (*is_onhold)(void *arg);
	/* The call's Call-ID (for trace matching), or NULL. */
	const char *(*call_id)(void *arg);
};

struct ss_watch;

/* 0 = valid, -1 = out of range (refresh 5000-300000, quiet 1500-30000,
 * ack 3000-30000). enabled is 0/1. */
int ss_watch_config_validate(const struct ss_watch_config *cfg);
/* Set the global config. Returns 0 on success, -1 on invalid config
 * (old config kept). New values apply to the NEXT call (never mid-call). */
int ss_watch_config_set(const struct ss_watch_config *cfg);
int ss_watch_config_get(struct ss_watch_config *cfg);

/* Create a watcher on explicit ops. The watcher does NOT own the
 * call — stop + destroy it before the call is destroyed. */
struct ss_watch *ss_watch_create(const struct ss_watch_ops *ops, void *arg,
				 ss_watch_event_h *cb, void *cb_arg);
void ss_watch_destroy(struct ss_watch *w);

/* Begin/end ticking (call established / closed). start() snapshots
 * the current RX counter so a fresh call never trips the probe. */
void ss_watch_start(struct ss_watch *w, uint64_t now_ms);
void ss_watch_stop(struct ss_watch *w);
int  ss_watch_is_active(const struct ss_watch *w);

/* Notifications from the integration layer (all take now_ms so the
 * unit test can drive a fake clock). */
void ss_watch_net_changed(struct ss_watch *w, uint64_t now_ms);
void ss_watch_set_onhold(struct ss_watch *w, int onhold, uint64_t now_ms);
void ss_watch_notify_remote_sdp(struct ss_watch *w, uint64_t now_ms);
void ss_watch_notify_bye(struct ss_watch *w, uint64_t now_ms);
void ss_watch_notify_sip_failure(struct ss_watch *w, int scode,
				 uint64_t now_ms);
/* A re-INVITE transaction failed while a refresh was outstanding:
 * the peer did not answer. No-op when nothing is pending. */
void ss_watch_notify_sipsess_failed(struct ss_watch *w, uint64_t now_ms);
void ss_watch_notify_closed(struct ss_watch *w);

/* Advance the state machine to time now_ms (milliseconds). All
 * timing decisions live here. */
void ss_watch_poll(struct ss_watch *w, uint64_t now_ms);

/* Counters for tests / verify. stats is the last emitted stats
 * string ("loss=..;jitter=..;rtt=..") or "". */
void ss_watch_stats_get(const struct ss_watch *w, uint32_t *refresh_sent,
			int *peer_gone, int *bye_seen,
			char *stats, size_t size);

#endif /* SS_WATCH_H */
