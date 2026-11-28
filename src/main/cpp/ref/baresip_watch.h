/* baresip_watch.h — realtime hangup watcher (v6.4 design, re-implemented
 * for the muse BareSip AAR, baresip 4.13.0).
 *
 * What it does: watches ONE established call and decides the peer is
 * gone BEFORE the 60 s rtp_timeout backstop fires. Three detectors
 * (v6.4 spec):
 *   (a) SIP trace: a BYE/CANCEL for our call closes it 300 ms later
 *       if baresip core has not closed it already; a 481/408/404/410
 *       to an in-dialog INVITE/UPDATE closes it at once.
 *   (b) Session refresh: in-dialog re-INVITE every refresh_ms
 *       (default 20 s); no answer within ack_ms (default 9 s) means
 *       the peer is gone.
 *   (c) Silence probe: the received-RTP-packet counter frozen for
 *       quiet_ms (default 3.5 s) triggers an immediate refresh (a
 *       muted-but-alive peer answers and the call stays).
 * On peer-gone the watcher emits WATCH_EV_PEER_GONE (with a reason),
 * then hangs the call up itself; if the call is still up 1.5 s later
 * it hangs up once more. The 60 s rtp_timeout + core BYE handling
 * stay as the backstop — this watcher is the fast path, it never
 * replaces them.
 *
 * Rules: no verdicts for 6 s after a network change
 * (watch_net_changed); no probes while the call is on hold (local or
 * peer hold). All timing lives in watch_poll(now_ms) so the logic is
 * unit-testable with a fake clock; the libre tmr driver only feeds it
 * tmr_jiffies(). Single-threaded: drive it only from the libre main
 * loop thread. The Java side (BareSip.setHangupWatch) uses the
 * baresip auto-attach integration below; native consumers can use
 * watch_create() with their own ops table.
 */
#ifndef BARESIP_WATCH_H
#define BARESIP_WATCH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define WATCH_EV_PEER_GONE 1
#define WATCH_EV_STATS     2
#define WATCH_EV_CLOSED    3

/* Validated ranges (v6.4 setHangupWatch API). */
#define WATCH_REFRESH_MIN_MS 5000
#define WATCH_REFRESH_MAX_MS 120000
#define WATCH_QUIET_MIN_MS   1500
#define WATCH_QUIET_MAX_MS   30000
#define WATCH_ACK_MIN_MS     3000
#define WATCH_ACK_MAX_MS     30000

#define WATCH_REFRESH_DEF_MS 20000
#define WATCH_QUIET_DEF_MS   3500
#define WATCH_ACK_DEF_MS     9000

/* 6 s after a network change: no verdicts. */
#define WATCH_NET_GRACE_MS   6000
/* BYE/CANCEL seen on trace: give core 300 ms to close it first. */
#define WATCH_BYE_GRACE_MS   300
/* After PEER_GONE + hangup: force a second hangup if still up. */
#define WATCH_BACKUP_MS      1500
/* Tick interval of the tmr driver; stats every 2 s. */
#define WATCH_TICK_MS        500
#define WATCH_STATS_MS       2000

struct watch_config {
	int enabled;
	uint32_t refresh_ms;
	uint32_t quiet_ms;
	uint32_t ack_ms;
};

typedef void (watch_event_h)(int ev, const char *text, void *arg);

/* How the watcher talks to a call. The baresip implementation is
 * watch_ops_baresip() (uses call_modify / call_hangup /
 * stream_rtcp_stats); tests supply stubs. */
struct watch_ops {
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

struct watch;

/* 0 = valid, -1 = out of range (refresh 5000-120000, quiet 1500-30000,
 * ack 3000-30000). enabled is 0/1. */
int watch_config_validate(const struct watch_config *cfg);
/* Set the global config used by the auto-attach integration.
 * Returns 0 on success, -1 on invalid config (old config kept). */
int watch_config_set(const struct watch_config *cfg);
int watch_config_get(struct watch_config *cfg);

/* Create a watcher on explicit ops. The watcher does NOT own the
 * call — stop + destroy it before the call is destroyed. */
struct watch *watch_create(const struct watch_ops *ops, void *arg,
			   watch_event_h *cb, void *cb_arg);
void watch_destroy(struct watch *w);

/* Begin/end ticking (call established / closed). start() snapshots
 * the current RX counter so a fresh call never trips the probe. */
void watch_start(struct watch *w, uint64_t now_ms);
void watch_stop(struct watch *w);
int  watch_is_active(const struct watch *w);

/* Notifications from the integration layer (all take now_ms so the
 * unit test can drive a fake clock). */
void watch_net_changed(struct watch *w, uint64_t now_ms);
void watch_set_onhold(struct watch *w, int onhold, uint64_t now_ms);
void watch_notify_remote_sdp(struct watch *w, uint64_t now_ms);
void watch_notify_bye(struct watch *w, uint64_t now_ms);
void watch_notify_sip_failure(struct watch *w, int scode, uint64_t now_ms);
/* A re-INVITE transaction failed while a refresh was outstanding:
 * the peer did not answer. No-op when nothing is pending. */
void watch_notify_sipsess_failed(struct watch *w, uint64_t now_ms);
void watch_notify_closed(struct watch *w);

/* Advance the state machine to time now_ms (milliseconds). All
 * timing decisions live here. */
void watch_poll(struct watch *w, uint64_t now_ms);

/* Counters for tests / verify. stats is the last emitted stats
 * string ("loss=..;jitter=..;rtt=..") or "". */
void watch_stats_get(const struct watch *w, uint32_t *refresh_sent,
		     int *peer_gone, int *bye_seen,
		     char *stats, size_t size);

/* ---- baresip auto-attach integration ---- */
/* Enable/disable the watcher for the process: registers a bevent
 * handler that auto-attaches to the first established call and
 * detaches on close, installs the SIP trace handler lazily in
 * attach_call() (once a UA exists), and runs the 500 ms tmr driver
 * on the libre main loop thread. No UA is needed to enable it.
 * Returns 0 on success. */
int  watch_baresip_enable(int enabled);
void watch_baresip_disable(void);
int  watch_baresip_is_enabled(void);
/* The currently watched call (NOT owned — the UA owns it), or NULL
 * when no call is established. Used by the video toggle
 * (baresip_video.c). */
struct call *watch_baresip_call_get(void);
/* Event callback for the integration (JNI forwards to Java; NULL =
 * no listener — the watcher still hangs the call up itself). */
void watch_baresip_set_event_cb(watch_event_h *cb, void *arg);
/* Counters of the auto-attached watcher (all zero + stats "" when
 * no call was ever watched). Used by call_test.c phases 4-5. */
void watch_baresip_stats_get(uint32_t *refresh_sent, int *peer_gone,
			     int *bye_seen, char *stats, size_t size);

#endif /* BARESIP_WATCH_H */
