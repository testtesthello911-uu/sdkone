/**
 * @file bsdk.h  SDK-internal types — never exposed to consumers.
 *
 * The SDK's API and policy (account.c, call.c, netmon.c, adapt.c, stats.c,
 * event.c, ...) include this header.  They reach the Medut stack below —
 * SIP user agent, media, codecs, encryption — only through core/mdt.h
 * (handles are opaque `struct mdt_ua` / `struct mdt_call`), and the stack
 * reports back through the hooks of core/mdt_events.h.
 *
 * Plug-ins (audio drivers, filters, the ICE media-NAT) include
 * medut_internal.h instead, which adds the plug-in interfaces
 * (core/mdt_mod.h) on top of this header.
 */

#ifndef BSDK_H
#define BSDK_H

#include <string.h>
#ifdef _WIN32
#define strcasecmp _stricmp
#define strncasecmp _strnicmp
#else
#include <strings.h>
#endif
#include <stdatomic.h>
#include <re.h>
#include "../../include/medut.h"
#include "stats_loss.h"

/* ── Logging ───────────────────────────────────────────────────────────────
 * Every log line of the SDK and its stack goes through mdt_logf() (core/
 * stack.c), which formats it and hands it to bsdk_log_deliver() — the
 * MEDUT_EV_LOG bridge with the app's log_level filter.  `safe` selects
 * libre's type-checked printf (RE_VA_ARGS).  Callable from any thread. */
enum mdt_log_level {
	MDT_LOG_DEBUG = 0,
	MDT_LOG_INFO,
	MDT_LOG_WARN,
	MDT_LOG_ERROR,
};
void mdt_logf(bool safe, enum mdt_log_level level, const char *fmt, ...);
#ifdef HAVE_RE_ARG
#define MDT_DBG(fmt, ...)  mdt_logf(true, MDT_LOG_DEBUG, (fmt), RE_VA_ARGS(__VA_ARGS__))
#define MDT_INFO(fmt, ...) mdt_logf(true, MDT_LOG_INFO,  (fmt), RE_VA_ARGS(__VA_ARGS__))
#define MDT_WARN(fmt, ...) mdt_logf(true, MDT_LOG_WARN,  (fmt), RE_VA_ARGS(__VA_ARGS__))
#else
#define MDT_DBG(...)  mdt_logf(false, MDT_LOG_DEBUG, __VA_ARGS__)
#define MDT_INFO(...) mdt_logf(false, MDT_LOG_INFO,  __VA_ARGS__)
#define MDT_WARN(...) mdt_logf(false, MDT_LOG_WARN,  __VA_ARGS__)
#endif

/* ── Forward declarations ──────────────────────────────────────────────── */

struct medut_account;
struct medut_call;
struct medut_queued_event;

/* The stack's API (handles opaque) and the hooks it calls back. */
#include "../core/mdt.h"
#include "../core/mdt_events.h"

/* ── Global singleton ──────────────────────────────────────────────────── */

struct bsdk_ctx {
	mtx_t              lock;        /* guards initialized + shutdown */
	bool               initialized;

	medut_config_t   cfg;         /* deep-copied from caller */

	/* Deep-copied string storage for cfg pointer fields */
	char              *cfg_local_ip;
	char              *cfg_sip_domain;
	char              *cfg_server_url;
	char              *cfg_server_host;
	char              *cfg_outbound_proxy;
	char              *cfg_ca_cert_path;
	char              *cfg_client_cert;
	char              *cfg_client_key;
	char              *cfg_sni_hostname;
	char              *cfg_user_agent;
	char              *cfg_ws_origin;
	char             **cfg_ws_extra_headers;
	char              *cfg_stun_server;
	char              *cfg_turn_server;
	char              *cfg_turn_user;
	char              *cfg_turn_pass;
	char              *cfg_pcap_path;
	char              *cfg_tmp_dir;
	struct bsdk_ice_server *cfg_ice_srvv;   /* deep copy of cfg.ice_servers */
	medut_ice_server_t   *cfg_ice_srv_api;/* what cfg.ice_servers points at */
	uint32_t                cfg_ice_srvc;

	/* re_main thread */
	thrd_t             re_thread;
	bool               re_thread_running;
	struct mqueue     *re_wakeup_mq;  /* wakes select() so re_cancel takes effect */
	struct mqueue     *dispatch_mq;   /* bsdk_dispatch*() → re_main, see dispatch.c */

	/* Event dispatch thread (separate from re_main to prevent consumer
	 * deadlocks when they call back into Medut from inside an event) */
	thrd_t             ev_thread;
	/* thrd_t carries no "not a thread" value, and joining a zeroed one
	 * segfaults — which is what medut_init()'s failure path used to do
	 * whenever it unwound before the event thread had been created. */
	bool               ev_thread_started;
	mtx_t              ev_lock;
	cnd_t              ev_cond;
	struct list        ev_queue;    /* struct medut_queued_event */
	bool               ev_shutdown;
	size_t             ev_queue_len;
	size_t             ev_queue_max;
	/* True while the event thread is inside cfg.event_cb. Own condvar, not
	 * ev_cond: a signal on ev_cond means "work queued" and must reach the
	 * event thread, never a drain waiter. */
	bool               ev_delivering;
	cnd_t              ev_idle_cond;

	/* Account list */
	struct list        accounts;    /* struct medut_account */
	mtx_t              acct_lock;

	/* pcap */
	FILE              *pcap_file;
	mtx_t              pcap_lock;

	/* Stats polling timer (fires on re_main) */
	struct tmr         stats_tmr;
};

extern struct bsdk_ctx g_bsdk;

/* ── Init/shutdown trace ───────────────────────────────────────────────────
 * Verbose "[bsdk] step N: ..." traces are gated behind the MEDUT_DEBUG_INIT
 * env var. Set MEDUT_DEBUG_INIT=1 to see them; default is silent. */
int bsdk_trace_enabled(void);
#define BSDK_TRACE(...) \
	do { if (bsdk_trace_enabled()) { printf(__VA_ARGS__); fflush(stdout); } } while (0)

/* ── Account ───────────────────────────────────────────────────────────── */

/* Cap on SRV targets kept per account for failover.  dns.c returns up to 16;
 * walking more than a handful of dead proxies is slower than backing off and
 * retrying the first one. */
#define BSDK_SRV_MAX_TARGETS 4

struct medut_account {
	struct le                 le;
	struct mdt_ua          *ea;          /* engine UA (owned) */
	medut_account_config_t  cfg;
	/* heap-allocated copies of cfg string fields */
	char                     *cfg_uri;
	char                     *cfg_password;
	char                     *cfg_server_host;
	char                     *cfg_server_url;
	char                     *cfg_auth_user;
	char                     *cfg_display_name;
	char                     *cfg_stun_server;
	char                     *cfg_turn_server;
	char                     *cfg_turn_user;
	char                     *cfg_turn_pass;
	char                     *cfg_outbound;
	char                     *cfg_outbound_proxy;  /* alias for outbound */
	char                     *cfg_push_token;
	char                     *cfg_push_param;
	/* RFC 8599 Contact URI params built from the push fields
	 * ("pn-provider=fcm;pn-prid=...;pn-param=..."), "" when push is off.
	 * The stack puts them on every REGISTER it sends for this account
	 * (sip/reg.c, via bsdk_ua_contact_params()).  re_main only. */
	char                     *pn_cparams;
	/* A push token changed while a REGISTER was in flight: send another
	 * once it settles, so the binding carries the new token.  re_main only. */
	bool                      pn_refresh;
	/* ICE server list: the config copy, replaceable at runtime through
	 * medut_account_set_ice_servers() (re_main only) */
	struct bsdk_ice_server   *ice_srvv;
	medut_ice_server_t     *ice_srv_api;
	uint32_t                  ice_srvc;
	medut_ice_transport_policy_t ice_policy;
	/* derived from uri at create time */
	char                      parsed_user[64];
	char                      parsed_host[256];
	uint16_t                  parsed_port;
	medut_transport_t       parsed_transport;
	char                      auto_server_url[512];
	/* WS/WSS connection pinning claimed at create time and released in the
	 * destructor — see bsdk_ws_set_server(). ws_port 0 = nothing claimed. */
	char                      ws_host[256];
	char                      ws_pin_path[256];
	uint16_t                  ws_port;
	medut_reg_state_t       reg_state;
	medut_error_t           reg_error;
	char                      reg_error_str[256];
	/* True while the SDK is recovering this registration on its own — a
	 * retry loop, a dead keepalive path, a network handover.  It is what
	 * makes the recovery's own REGISTER report RECONNECTING instead of
	 * REGISTERING, so the app's status line does not flicker between the
	 * two for every attempt.  Cleared on REGISTERED, on a terminal FAILED
	 * and on unregister. */
	bool                      reconnecting;
	/* The registration failed because its connection went away, so the
	 * next REGISTERED is on a new one — and every dialog of this account
	 * is still bound to the old.  See bsdk_netmon_account_reconnected(). */
	bool                      conn_lost;
	/* tmr_jiffies() when this account was last REGISTERED again after
	 * conn_lost, 0 if never: its connection was opened after the old one
	 * died.  See conns_on_new_path() in netmon.c. */
	uint64_t                  reconnected_at;
	uint32_t                  retry_attempt;
	/* Delay of the retry currently armed.  Carried on every RECONNECTING
	 * event so an app rendering only the latest one always has a coherent
	 * (attempt, countdown) pair instead of a 0 from whichever event in the
	 * cycle happened to be posted last.  0 when no retry is armed. */
	uint32_t                  retry_delay_ms;
	/* What the app was last told while reconnecting — see
	 * bsdk_account_reg_ev_prepare(). */
	uint32_t                  last_rc_attempt;
	uint32_t                  last_rc_delay_ms;
	medut_error_t           last_rc_error;
	bool                      last_rc_valid;
	struct tmr                retry_tmr;
	/* Registration watchdog — see bsdk_account_watch_registration(). */
	struct tmr                reg_watch_tmr;
	uint32_t                  reg_watch_elapsed_ms;
	bool                      retry_policy_set;
	uint32_t                  retry_initial_ms;
	uint32_t                  retry_max_ms;
	float                     retry_backoff;
	uint32_t                  retry_max_attempts;
	bool                      destroyed;
	/* True between medut_account_register() and _unregister(): the app
	 * wants this account registered.  netmon.c re-REGISTERs only these, so
	 * a created-but-never-registered account is left alone on handover. */
	bool                      reg_wanted;
	struct list               custom_hdrs;

	/* ── RFC 3263 SRV failover (account.c; re_main thread only) ──────
	 * Outbound-proxy URIs for this account's SRV targets, in the order a
	 * client must try them.  Populated once, asynchronously, on first
	 * register; srv_idx advances one target per failed attempt. */
	char                      srv_uri[BSDK_SRV_MAX_TARGETS][320];
	uint8_t                   srv_count;
	uint8_t                   srv_idx;
	bool                      srv_pending;   /* lookup in flight */
	bool                      srv_tried;     /* lookup already attempted */

	/* ── Keepalive / reachability probe (account.c) ──────────────────── */
	struct tmr                ka_tmr;
	bool                      ka_in_flight;
	/* Last probe went unanswered.  A probe that answers again is the only
	 * signal that such a path recovered without a re-REGISTER, so it is
	 * what turns RECONNECTING back into REGISTERED. */
	bool                      ka_failed;
	/* Bumped by bsdk_account_keepalive_cancel(); ka_sent_gen is its value
	 * when the in-flight probe went out.  A mismatch marks that probe as
	 * asking about a path we have since stopped probing — typically one a
	 * handover flushed, whose Timer F still fires 32 s later. */
	uint32_t                  ka_gen;
	uint32_t                  ka_sent_gen;
};

/* ── Call ──────────────────────────────────────────────────────────────── */

/* How many local addresses one repair round rotates through.
 *
 * A phone has two that can carry a call (Wi-Fi and cellular) and the loop is
 * bounded by the attempt budget long before this, so the array only has to be
 * big enough that a dual-stack host does not run out mid-rotation. */
#define BSDK_NET_MAX_CAND 4

/* Opus FEC for what we send, switched on and off from the peer's receiver
 * reports (adapt.c: bsdk_adapt_fec_update()). */
struct bsdk_fec {
	bool     active;        /* our encoder is coding in-band FEC */
	uint32_t level;         /* expected loss % it is sized for; 0 when off */
	float    smooth;        /* per-report peer loss %, smoothed */
	uint64_t last_lossy_ms; /* when a report last showed >= 1% loss */
	float    pending;       /* last report's loss if 2–4% while off, else 0 */
	/* The last receiver report seen, to tell a new one from a tick that
	 * merely repeats it — the ticks between two reports carry no news. */
	bool     rep_seen;
	uint32_t rep_sent;      /* packets we had sent by then */
	uint32_t rep_lost;      /* cumulative loss the peer reported */
	uint32_t rep_ehsn;      /* highest sequence it had received */
	float    rep_rtt;       /* its RTT; changes with every report */
	/* A report that has not moved past a packet it already had, while we
	 * kept sending: nothing we sent arrived.  See bsdk_adapt_fec_update(). */
	bool     dead;
	bool     recovered;     /* this tick's report ended a dead stretch */
	float    last_loss;     /* the last two reports' loss %, unsmoothed */
	float    prev_loss;
};

struct medut_call {
	struct le                  le;
	struct mdt_call           *ec;          /* engine call (weak ref) */
	struct medut_account    *acct;
	medut_call_state_t       state;
	atomic_int                 ice_state;   /* medut_ice_state_t; written on
	                                           re_main by ice_mod.c, read by
	                                           medut_call_ice_state() */
	/* SDP capture for MEDUT_EV_SDP_NEGOTIATION */
	char                       local_sdp[4096];
	char                       remote_sdp[4096];
	bool                       local_sdp_set;
	bool                       remote_sdp_set;
	/* Local hold state — the engine reports only the peer's hold, not our
	 * own, so medut_call_is_held() reads this flag instead of `state`. */
	bool                       local_hold;
	/* Media tap */
	medut_media_tap_cb_t     tap_cb;
	void                      *tap_userdata;
	mtx_t                      tap_lock;
	/* Audio recording (WAV) */
	FILE                      *rec_file;        /* single mixed output file */
	mtx_t                      rec_lock;
	uint32_t                   rec_data_bytes;
	uint32_t                   rec_srate;
	uint8_t                    rec_ch;
	bool                       rec_hdr_written;
	bool                       rec_active;
	int16_t                    rec_tx_buf[4096]; /* last TX frame for mixing */
	size_t                     rec_tx_count;
	/* Per-dialog custom headers (linked list of bsdk_custom_hdr) */
	struct list                custom_hdrs;
	/* ── Incoming REFER (transfer.c; re_main thread only) ───────────── */
	/* Refer-To of a transfer request the app has been told about and has
	 * not answered yet.  Held here because the decision is asynchronous:
	 * MEDUT_EV_TRANSFER_REQUEST is delivered on the event thread and
	 * medut_call_transfer_accept() may arrive many seconds later, long
	 * after the bevent that carried the URI has gone. */
	char                       xfer_refer_to[256];
	bool                       xfer_pending;
	/* Session stats history — maintained by stats.c */
	float                      stats_mos_min;    /* worst mos_lq this call */
	/* Running sum for the session average.  Accumulated in the R-factor
	 * domain for the E-model (MOS is a non-linear function of R, so
	 * averaging MOS directly is not statistically valid) and in the MOS
	 * domain for the simplified method, which has no R factor. */
	float                      stats_q_sum;
	uint32_t                   stats_mos_n;      /* samples folded into q_sum */
	uint32_t                   stats_tick;       /* poll counter (1-based) */
	uint64_t                   stats_call_start; /* tmr_jiffies() at ESTABLISHED */
	/* Previous RTCP/jitter-buffer counters.  RTCP reports lifetime
	 * cumulative totals (RFC 3550 A.3); loss *rates* must be differenced
	 * over the poll window or one early burst depresses the figure for the
	 * rest of the call and recovery never shows.  Advanced only by the
	 * polling tick — the sync getter reads the same window read-only. */
	/* Loss rates are windowed on the peer's RTCP reports instead
	 * (stats_loss.h): the stream's rtcp_stats snapshot only moves when
	 * one arrives. */
	struct bsdk_tx_loss_win    stats_tx_loss;
	struct bsdk_rx_loss_win    stats_rx_loss;
	/* Opus decoder FEC/PLC split, summed over the call's decoders */
	uint32_t                   stats_fec_total, stats_fec_prev;
	uint32_t                   stats_plc_total, stats_plc_prev;
	uint32_t                   stats_prev_jb_get;
	uint32_t                   stats_prev_jb_discard;
	uint32_t                   stats_prev_jb_flush;   /* flushes seen */
	/* Previous-tick values for quality alert threshold crossing detection */
	float                      last_mos_lq;
	float                      last_loss_pct;
	float                      last_jitter_ms;
	/* RX/TX audio levels — written by audio thread, read by stats timer.
	 * Stored as bit-pattern of float dBov (0=max, -127=silence).
	 * Initialized to -127 (silence) so reads before the first frame
	 * return a usable value rather than NaN. */
	RE_ATOMIC uint32_t         rx_level_bits;
	RE_ATOMIC uint32_t         tx_level_bits;
	/* ── Network handover state (netmon.c; re_main thread only) ─────── */
	uint8_t                    net_mig_state;  /* enum bsdk_mig_state */
	/* uint32_t, not uint8_t: cfg.net_max_attempts is a public uint32_t, and
	 * a narrower counter can never reach a value above 255 — the >= test
	 * would never fire and verify_handler() would re-offer for ever. */
	uint32_t                   net_mig_tries;  /* attempts this handover */
	uint32_t                   net_mig_gen;    /* handover generation */
	uint32_t                   net_rx_at_mig;  /* rx packets when re-INVITE sent */
	uint64_t                   net_mig_start;  /* tmr_jiffies() when migration began */
	struct sa                  net_mig_laddr;  /* target local address */
	uint64_t                   net_mig_due;    /* jiffies before which a SENT
	                                            * offer must not be judged */
	uint64_t                   net_mig_hs_since;/* jiffies when this migration
	                                             * first waited on a media-
	                                             * encryption handshake; 0 = not
	                                             * waiting on one */
	uint8_t                    net_ice_state;      /* last medut_ice_state_t
	                                                  reported by the agent */
	bool                       net_ice_stale_sent; /* ICE_STALE emitted this gen */
	bool                       net_ice_restarted;  /* ICE was restarted this gen */
	bool                       net_mig_path_moved; /* the local address changed
	                                                * (vs. a WS-only refresh) */
	/* Repair driven by a media stall rather than a network change.  Same
	 * machinery, different clock and budget: the address has usually not
	 * moved at all, so the "same path — nothing to do" shortcut has to be
	 * skipped and the ICE restart taken anyway. */
	bool                       net_mig_stall;
	bool                       net_mig_force_restart; /* repair must restart ICE
	                                                   * whatever the address did:
	                                                   * the agent reported FAILED */
	uint64_t                   net_stall_repair_at; /* jiffies of the last
	                                                 * stall repair, 0=never */
	uint8_t                    net_stall_rounds;    /* stall repairs this call */
	/* jiffies when a repair first found our offer still unanswered
	 * (sipsess neg_state not back to DONE), 0 = not waiting; and whether
	 * that wait has had its signalling check.  See offer_wait(). */
	uint64_t                   net_offer_wait_since;
	bool                       net_offer_checked;
	/* "the far end went quiet" already said for this silence (netmon);
	 * cleared when audio comes back (adapt.c stall_clear()). */
	bool                       net_quiet_said;
	/* Local addresses this repair has already offered from, so a retry
	 * moves to the next one instead of re-offering the path that just
	 * failed to carry media.  See next_laddr(). */
	struct sa                  net_mig_tried[BSDK_NET_MAX_CAND];
	uint8_t                    net_mig_ntried;
	/* ── Degraded-link adaptation (adapt.c; re_main thread only) ────── */
	uint32_t                   adapt_bitrate;     /* applied bps; 0 = negotiated */
	uint32_t                   adapt_clean_ticks; /* consecutive low-loss ticks */
	struct bsdk_fec            fec;               /* Opus FEC we send */
	bool                       fec_applied;       /* encoder matches `fec` */
	bool                       fec_applied_active;/* what it was last given */
	uint32_t                   fec_applied_level;
	uint32_t                   rtcp_ehsn;         /* peer's highest seq (stats.c) */
	/* Bitrate adaptation at the FEC floor (adapt.c: bitrate_tick()). */
	uint64_t                   adapt_floor_since; /* tmr_jiffies() it got there; 0 = not */
	float                      adapt_step_loss;   /* smoothed loss when it stepped there */
	bool                       adapt_congested;   /* loss follows the rate: floor released */
	uint32_t                   stall_rx_packets;  /* rx count at last advance */
	uint64_t                   stall_since;       /* tmr_jiffies() of last advance */
	bool                       stall_active;      /* MEDIA_STALL alert outstanding */
	bool                       stall_setup_pending;/* media could not carry RTP yet */
	/* Call-setup watchdog (call.c).  tmr_jiffies() when the INVITE went
	 * out, 0 once the call has left CALLING.  A timestamp rather than a
	 * per-call struct tmr: the sweep timer is global, so there is no timer
	 * to cancel from the destructor (which does not run on re_main). */
	uint64_t                   setup_start;
};

/* Per-call migration state machine (struct medut_call.net_mig_state). */
enum bsdk_mig_state {
	BSDK_MIG_IDLE = 0,   /* nothing to do                                  */
	BSDK_MIG_STALLED,    /* stall repair asked for, not yet started        */
	BSDK_MIG_WAIT_ADDR,  /* new source address not discoverable yet        */
	BSDK_MIG_DEFERRED,   /* re-INVITE not allowed yet (early/pending xact) */
	BSDK_MIG_SENT,       /* re-INVITE sent, waiting for RTP on new path    */
	BSDK_MIG_DONE,       /* RTP confirmed on the new path                  */
	BSDK_MIG_FAILED,     /* gave up                                        */
};

/* ── Event queue entry ─────────────────────────────────────────────────── */

struct medut_queued_event {
	struct le            le;
	medut_event_t      ev;
	/* Inline string storage — pointers in ev.u may point into buf. */
	char                 buf[4096];
	/* If set, mem_deref'd on the event thread after the app callback returns.
	 * Used to defer call-wrapper cleanup until after CALL_ENDED is delivered. */
	struct medut_call *deref_after_deliver;
};

/* ── dispatch.c ────────────────────────────────────────────────────────── */

typedef void (*bsdk_main_fn)(void *arg);

/* Post fn(arg) to run on the re_main thread. Returns immediately. */
int bsdk_dispatch(bsdk_main_fn fn, void *arg);

/* Post fn(arg) to re_main and block until it completes. */
int bsdk_dispatch_sync(bsdk_main_fn fn, void *arg);

/* Allocate / free the dispatch mqueue.  Called by re_loop.c around the
 * re_main thread's lifetime: init before the thread starts (mqueue_alloc
 * registers its pipe with re_global's fd table), close after it has joined. */
int  bsdk_dispatch_init(void);
void bsdk_dispatch_close(void);

/* ── event.c ───────────────────────────────────────────────────────────── */

int  bsdk_event_init(void);
void bsdk_event_close(void);
void bsdk_event_post(const medut_event_t *ev);
/* Takes ownership of qev; frees it if queue is full. Returns true on success. */
/* Allocate a zeroed queued event with the destructor that releases
 * deref_after_deliver.  Always use this rather than mem_alloc/mem_zalloc
 * directly, or the call-wrapper reference leaks on the drop path. */
struct medut_queued_event *bsdk_qev_alloc(void);

bool bsdk_event_post_qev(struct medut_queued_event *qev);

/* ── log.c ─────────────────────────────────────────────────────────────── */

int  bsdk_log_init(void);
void bsdk_log_close(void);

/* ── re_loop.c ─────────────────────────────────────────────────────────── */

int  bsdk_re_loop_start(void);
void bsdk_re_loop_stop(void);

/* ── audio_platform.c ──────────────────────────────────────────────────── */

/* True when the platform audio driver captures through the OS voice path, so
 * the device has already cancelled the echo (and run its NS/AGC) before we
 * see a sample (Android sles_vc, iOS audiounit).  False everywhere else,
 * including the stock opensles fallback and every desktop driver.
 *
 * Android starts out true once sles_vc is up and is then set per recorder
 * from whether the VOICE_COMMUNICATION preset actually took — a vendor that
 * rejects it records without any of that processing.  An atomic: safe from
 * the audio threads. */
bool bsdk_platform_has_aec(void);

/* A new recorder reports whether it captures through the voice path.  Call on
 * the re thread (recorders are created there). */
void bsdk_platform_voice_path_report(bool active);

/* Reset the platform-AEC state before the engine (re)loads its drivers. */
void bsdk_platform_audio_reset(void);
/* Set the platform-AEC state the driver the engine selected implies. */
void bsdk_platform_aec_set(bool on);

/* ── audio_external.c ──────────────────────────────────────────────────── */

int  bsdk_audio_external_init(void);
void bsdk_audio_external_close(void);

/* True while the app-owned device is the one selected, i.e. between
 * medut_audio_use_external(true) and (false).  An atomic, so safe from the
 * audio threads.  Defined in audio.c next to the switch. */
bool bsdk_audio_external_selected(void);
/* Re-reads the selection from the engine into that atomic.  Re thread;
 * called after the engine picks the device and after every switch. */
void bsdk_audio_external_sync(void);

#ifdef __ANDROID__
/* platform/android/sles_vc.c — OpenSLES driver with the Android
 * voice-communication recording preset (platform AEC/NS) and voice
 * playback stream.  Registered as mdt_ausrc/mdt_auplay "sles_vc". */
int  bsdk_sles_vc_init(void);
void bsdk_sles_vc_close(void);
/* platform/android/audio_aaudio.c — AAudio driver (v14), same voice
 * tuning on the low-latency path; dlsym-loads libaaudio.so (API 26+),
 * so it is safe at minSdk 24.  Registered as "aaudio". */
int  bsdk_aaudio_init(void);
void bsdk_aaudio_close(void);
#endif

/* ── platform/<os>/audio_*.c ───────────────────────────────────────────── */

/* One-time platform audio setup, called from medut_init() after the
 * modules are loaded.  iOS: configures the AVAudioSession
 * (PlayAndRecord + VoiceChat) — required before any VoIP audio works.
 * Every other platform provides a no-op stub.
 *
 * activate: cfg.platform_audio_activate — when false, configure the session
 * but leave activation to the app (CallKit's didActivateAudioSession). */
int bsdk_platform_audio_init(bool activate);

/* ── platform/<os>/ca_*.c ──────────────────────────────────────────────── */

/* Path to a CA bundle OpenSSL can load as a CAfile, or NULL when the platform
 * cannot supply one.  Called from medut_init() only when the app left
 * cfg.ca_cert_path unset, which it usually does — libre never calls
 * SSL_CTX_set_default_verify_paths(), so with neither the X509_STORE stays
 * empty and every TLS/WSS registration fails the handshake.
 *
 * dir: a writable directory (the SDK's conf_path) for implementations that
 * have to materialise the trust store as a file.  The returned pointer has
 * static lifetime; it is not owned by the caller. */
const char *bsdk_platform_ca_bundle(const char *dir);

/* ── account.c ─────────────────────────────────────────────────────────── */

struct medut_account *bsdk_account_find(const struct mdt_ua *ea);

/* One configured STUN/TURN server, owned copy of the strings. */
struct bsdk_ice_server {
	char *url, *user, *pass;
};
int  bsdk_ice_servers_copy(struct bsdk_ice_server **vp,
                           medut_ice_server_t **apip, uint32_t *np,
                           const medut_ice_server_t *src, uint32_t n);
void bsdk_ice_servers_free(struct bsdk_ice_server **vp,
                           medut_ice_server_t **apip, uint32_t *np);

/* The server list a call gathers from, resolved account > global > legacy
 * single-server fields, as an owned snapshot (strings copied) so the account
 * may be reconfigured while the ICE session still holds it.  re_main only. */
struct bsdk_ice_server_snap {
	struct bsdk_ice_server *v;
	uint32_t n;
	medut_ice_transport_policy_t policy;
};
int  bsdk_ice_servers_for_call(const struct mdt_call *ec,
                               struct bsdk_ice_server_snap *snap);
/* The same for an account (NULL: the global list). */
int  bsdk_ice_servers_for_account(const struct medut_account *acct,
                                  struct bsdk_ice_server_snap *snap);
/* src/ice: resolve an account's STUN/TURN servers ahead of its calls (into
 * the server address cache), so a call does not wait on DNS.  re_main. */
void bsdk_ice_prewarm(const struct medut_account *acct);
void bsdk_ice_server_snap_clear(struct bsdk_ice_server_snap *snap);

/* ── netbind.c: pin a socket to an interface's network ───────────────── */
/* 0 on success, ENOENT when nothing is known about the interface on a
 * platform that needs a handle, ENOTSUP where pinning is impossible. */
int  bsdk_net_bind_socket(re_sock_t fd, const char *ifname, int af);
bool bsdk_net_if_pinnable(const char *ifname);
bool bsdk_net_pin_bind_any(void);   /* bind pinned ports to the any-address */
int  bsdk_net_if_cost(const char *ifname);   /* 0 wifi/wired, 1 vpn, 2 cellular */
void bsdk_account_schedule_retry(struct medut_account *acct);
void bsdk_account_watch_registration(struct medut_account *acct);

/* OpenSSL's reason the last server certificate was rejected, or NULL.
 * Defined by the patched libre (tls/openssl/tls_tcp.c, hunk AA of
 * cmake/patch-re-sources.cmake); re_main thread only. */
const char *bsdk_tls_verify_reason(void);

/* Which state a registration failure should be reported as: RECONNECTING when
 * the SDK will keep trying by itself, FAILED when it is done.  Updates
 * acct->reconnecting to match, so call it once per failure, before posting the
 * event.  re_main thread only. */
medut_reg_state_t bsdk_account_reg_fail_state(struct medut_account *acct,
                                                medut_error_t err);

/* Report that a registration is recovering (network handover, link loss):
 * moves a REGISTERED/REGISTERING account to RECONNECTING and posts the event.
 * A no-op for an account that is already there, or that the app never asked to
 * register.  re_main thread only. */
void bsdk_account_reg_reconnecting(struct medut_account *acct);

/* Stamp the reconnect fields onto a REG_STATE event and say whether it is
 * worth posting.  Call once per event, immediately before posting.
 *
 * One failed REGISTER used to produce three RECONNECTING events — the failure
 * itself, the retry countdown, and the retry's own REGISTER going back out —
 * all saying the same thing, and only the countdown ever carried the attempt
 * and the delay.  Whichever landed last won, so an app rendering the latest
 * event sat on "attempt 0, next in 0ms" for the whole outage.
 *
 * Now every RECONNECTING event carries acct->retry_attempt and
 * acct->retry_delay_ms, which makes those three identical, and this returns
 * false for the repeats so only the first is posted.
 *
 * Deduplication applies to RECONNECTING alone: a repeated REGISTERED is a
 * refresh and a repeated FAILED a fresh refusal, and both are news.  Any other
 * state also ends the reconnect, so it clears the signature on the way out. */
bool bsdk_account_reg_ev_prepare(struct medut_account *acct,
                                 medut_event_t *ev);

/* Forget the last RECONNECTING signature, so the next reconnect starts
 * reporting from its first event.  bsdk_account_reg_ev_prepare() does this
 * for any event that leaves the reconnecting state; call it directly only
 * where no event is posted. */
void bsdk_account_reconnect_reset(struct medut_account *acct);

/* Keepalive / reachability probe — cfg.keepalive_interval.  _arm() on a
 * successful registration, _cancel() when the account stops being
 * registered. */
void bsdk_account_keepalive_arm(struct medut_account *acct);
/* Send the REGISTER a push-token change deferred (REGISTERED event). */
void bsdk_account_push_settled(struct medut_account *acct);
void bsdk_account_keepalive_cancel(struct medut_account *acct);
/* Send the keepalive probe's request — OPTIONS to the account's domain via
 * its outbound proxy — with the caller's own response handler, outside the
 * keepalive schedule.  netmon.c uses it to ask whether a connection survived
 * a reported network change.  re_main thread only. */
int bsdk_account_probe_send(struct medut_account *acct,
                            mdt_resp_h *resph, void *arg);
/* Kick off the one-shot SRV lookup that feeds failover, if eligible. */
void bsdk_account_srv_resolve(struct medut_account *acct);

/* ── call.c ────────────────────────────────────────────────────────────── */

void bsdk_call_destructor(void *data);  /* mem_alloc destructor for call wrappers */
/* ── record.c ──────────────────────────────────────────────────────────── */

void bsdk_record_write_frame(struct medut_call *lc, medut_media_dir_t dir,
                              const int16_t *pcm, size_t samples,
                              uint32_t srate, uint8_t ch);
struct medut_call *bsdk_call_find(const struct mdt_call *ec);
/* Allocate, initialise and register a call wrapper.  Used by the outgoing,
 * incoming and transfer-accept paths — see the doc comment in call.c. */
struct medut_call *bsdk_call_wrap_new(struct mdt_call *ec,
                                        struct medut_account *acct,
                                        medut_call_state_t state,
                                        bool inherit_hdrs);

void bsdk_call_register(struct medut_call *lc);
void bsdk_call_unregister(struct medut_call *lc);
void bsdk_call_foreach(void (*fn)(struct medut_call *, void *), void *arg);

/* Call-setup watchdog — cfg.sip_timer_b_ms.  _start() on a fresh outgoing
 * call, _cancel() once it is answered or gone; _close() at shutdown. */
void bsdk_call_setup_watch_start(struct medut_call *lc);
void bsdk_call_setup_watch_cancel(struct medut_call *lc);
void bsdk_call_setup_watch_close(void);

/* ── trace.c ───────────────────────────────────────────────────────────── */

int  bsdk_trace_init(void);
void bsdk_trace_close(void);

/* ── sdp.c ─────────────────────────────────────────────────────────────── */

/* One side of an offer/answer exchange was applied (core/mdt_events.h:
 * bsdk_ev_call_sdp); fires MEDUT_EV_SDP_NEGOTIATION once both are. */
void bsdk_sdp_note(struct medut_call *lc, bool remote);

/* ── pcap.c ────────────────────────────────────────────────────────────── */

int  bsdk_pcap_open(const char *path);
void bsdk_pcap_close(void);
void bsdk_pcap_write_sip(const char *data, size_t len,
                          const struct sa *src, const struct sa *dst,
                          bool is_udp);

/* ── audio_processing.c ────────────────────────────────────────────────── */

void bsdk_audio_processing_init(bool ns, bool agc,
                                medut_aec_mode_t aec_mode,
                                float aec_suppression_level,
                                float mic_db, float spk_db,
                                bool rnnoise);
void bsdk_audio_processing_close(void);

/* Runtime switches behind medut_set_ns/agc/aec[_mode].  Call on the re
 * thread (the setters dispatch there, which keeps them in order).  They take
 * effect on the next frame of every call, including calls already up: every
 * filter stays in the chain and decides per frame from these inputs. */
void bsdk_ap_set_ns(bool on);
void bsdk_ap_set_agc(bool on);
/* medut_set_rnnoise: the RNNoise denoiser on or off.  Read per frame by the
 * filter (ss_rnnoise.c); safe from any thread (atomic load). */
bool bsdk_ap_rnnoise_on(void);
bool bsdk_ap_rnnoise_decode_on(void);
void bsdk_ap_set_rnnoise(bool on);
void bsdk_ap_set_rnnoise_mode(int mode);
int  bsdk_ap_ns_level(void);
int  bsdk_ap_ns_level_effective(void);
void bsdk_ap_set_ns_level(int level);
/* medut_set_aec: echo control on or off, nothing else. */
void bsdk_ap_set_aec(bool on);
/* medut_set_aec_mode: the same, and on while the app owns the device
 * (medut_audio_use_external) is also the app asking for the suppressor
 * there — the one way it runs on an app-owned device. */
void bsdk_ap_set_aec_mode(bool on);
/* medut_audio_external_set_voice_path: whether the app-owned device
 * captures through the platform's voice path.  Any thread but a realtime
 * one (it logs on a change). */
void bsdk_ap_external_voice_path(bool active);
/* After medut_audio_use_external() actually switched: back on the
 * platform device, an app's suppressor request and its voice-path report
 * lapse. */
void bsdk_ap_external_changed(bool external);

/* Logs what the microphone goes through now, and why each filter is off. */
void bsdk_ap_log_chain(const char *why);

/* What runs on the next frame, from the current inputs.  Safe from any
 * thread (atomic loads). */
struct bsdk_ap_effective {
	bool webrtc;       /* bsdk_webrtc processes at all                 */
	bool webrtc_aec;   /*   with its echo canceller                    */
	bool webrtc_ns;    /*   with its noise suppressor                  */
	bool ns;           /* bsdk_ns gate                                 */
	bool agc;          /* bsdk_agc                                     */
	bool suppressor;   /* bsdk_aec half-duplex suppressor              */
};
void bsdk_ap_effective(struct bsdk_ap_effective *e);

/* Live AEC backend (v5.18): 0 off, 1 suppressor, 2 WebRTC, 3 WebRTC
 * requested but fell back to the suppressor.  Safe from any thread. */
int bsdk_ap_get_backend(void);

/* Atomic gain accessors used by the setters in audio.c. */
void bsdk_mic_gain_store(float linear);
void bsdk_spk_gain_store(float linear);
void bsdk_aec_floor_store(float floor);

/* ── stats.c ───────────────────────────────────────────────────────────── */

int  bsdk_stats_init(void);
void bsdk_stats_close(void);
void bsdk_stats_collect_final(struct medut_call *lc);
void bsdk_post_quality_alert(struct medut_call *lc,
                             medut_quality_issue_t issue,
                             float value, float threshold, bool recovering);

/* ── Degraded-link adaptation (adapt.c) ────────────────────────────────── */

/* Reset per-call adaptation state; call when the call reaches established. */
void bsdk_adapt_call_start(struct medut_call *lc);
/* One rung of the adaptive bitrate ladder (v14, adapt.c): down from cur
 * (or the 20000 floor), up toward the 64000 ceiling.  Exposed only so
 * the host unit test can exercise it. */
uint32_t bsdk_adapt_ladder_step(uint32_t cur, bool down);
/* Is a media-encryption handshake still in flight on this call?
 *
 * True only for a call configured for DTLS-SRTP that has at least one stream
 * whose encryption has not come up yet.  Both the stall detector here and
 * netmon's migration hold use it to keep a re-INVITE away from a handshake it
 * would break; callers must bound their own wait, because a call configured
 * for DTLS whose peer answered plain RTP never reads as secure. */
bool bsdk_media_setup_pending(const struct medut_call *lc);
/* Evaluate stall detection and bitrate adaptation for one stats sample. */
void bsdk_adapt_tick(struct medut_call *lc,
                     const medut_ev_media_stats_t *s);
/* The remote SDP changed and the stack rebuilt the encoder: re-apply. */
void bsdk_adapt_media_renegotiated(struct medut_call *lc);
/* Re-run the encoder update with `bitrate` (bps; 0 = negotiated rate).
 * Returns 0, or ENOTSUP for a codec with no encoder-update handler. */
int  bsdk_adapt_apply_bitrate(struct medut_call *lc, uint32_t bitrate);
/* Rewrite an SDP fmtp string with a new maxaveragebitrate (0 = strip only).
 * Internal to adapt.c; exposed for test/unit/test_fmtp_bitrate.c.
 * Returns 0, or EINVAL when the result would not fit in `sz`. */
int  bsdk_adapt_fmtp_set_bitrate(char *buf, size_t sz, const char *src,
                                 uint32_t bitrate);
/* The same for any fmtp parameter `key`: replace it with key=value, or with
 * value 0 just drop it.  Exposed for the same test. */
int  bsdk_adapt_fmtp_set(char *buf, size_t sz, const char *src,
                         const char *key, uint32_t value);
/* Redundancy level (%) while FEC is on, for a smoothed peer loss and the
 * level applied now.  Exposed for the same test. */
uint32_t bsdk_adapt_fec_level(float loss_pct, uint32_t cur);
/* The expected loss this call's encoder is sized for, followed or pinned:
 * the automatic level with the opus_fec_min_pct floor applied, the pinned
 * opus_expected_loss_pct, or 0 when FEC is off, inactive, or congested.
 * Exposed for the same test. */
uint32_t bsdk_adapt_fec_level_now(const struct medut_call *lc);
/* Feed the FEC state one stats tick: our sent count, the peer's cumulative
 * loss, highest received sequence and RTT from its last receiver report, and
 * the time.  Returns true
 * when FEC turned on or off, or its level changed.  Exposed for the test. */
bool bsdk_adapt_fec_update(struct bsdk_fec *f, uint32_t sent, uint32_t lost,
                           uint32_t ehsn, float rtt_ms, uint64_t now_ms);
/* Whether this call's Opus encoder is sending FEC, and at what level — for
 * the stats tick.  False for a codec without FEC, or a peer that did not ask
 * for it (useinbandfec). */
bool bsdk_adapt_fec_status(const struct medut_call *lc, uint32_t *level);

/* ── netmon.c ──────────────────────────────────────────────────────────── */

int  bsdk_netmon_init(void);
void bsdk_netmon_stop(void);   /* app thread: stop acting, before teardown */
void bsdk_netmon_close(void);  /* re loop stopped: cancel timers */
/* Called from event.c when something that was holding a migration back may
 * have cleared — the dialog can carry a re-INVITE again, or the media
 * encryption finished handshaking — so a deferred migration can proceed
 * without waiting for the next retry tick.  Acts only on a call that is
 * actually deferred in the current generation; send_migration() re-tests every
 * condition, so calling it speculatively is free. */
void bsdk_netmon_call_refreshable(struct medut_call *lc);
/* Called from event.c when the peer answers our SDP offer, so a migration
 * in flight can report "accepted — waiting for audio". */
void bsdk_netmon_call_sdp_answer(struct medut_call *lc);
/* Called from adapt.c when inbound RTP has stopped on an established call.
 * Runs the handover repair for that one call: re-check the route, restart ICE
 * (or re-offer), and verify that media came back.  Bounded and rate-limited —
 * see the comment on the implementation. */
void bsdk_netmon_call_stalled(struct medut_call *lc);
/* Called from src/ice/ice_mod.c when an ICE generation's connectivity checks end with
 * no valid pair.  Reports MEDUT_NET_CALL_ICE_FAILED; the call is left up,
 * because the stream is usually still held on a pair that was validated
 * earlier and ending it is the app's decision. */
void bsdk_netmon_call_ice_failed(struct mdt_call *ec, int err);

/* Called from src/ice/ice_mod.c on every ICE liveness transition.  netmon
 * records it so a stall repair can ask what the agent thinks of the path
 * instead of inferring it from the RTP counter alone. */
void bsdk_netmon_call_ice_state(struct mdt_call *ec, int prev, int now);

/* Called from event.c when an account registers again on a new connection
 * after its old one closed (acct->conn_lost).  Re-INVITEs the account's
 * WebSocket calls so their dialogs follow the registration. */
void bsdk_netmon_account_reconnected(struct medut_account *acct);

/* ── dns.c ─────────────────────────────────────────────────────────────── */

/* Opaque result types — defined in dns.c, used only within the module */
struct bsdk_dns_target;
struct bsdk_dns_result;

typedef void (bsdk_dns_done_h)(const struct bsdk_dns_result *res, void *arg);

int  bsdk_dns_init(void);
void bsdk_dns_close(void);

/* ── medut-ice (src/ice/) ────────────────────────────────────────────────── */

/* Gather bound for a restart when cfg.ice_gathering_timeout_ms is 0: the
 * initial INVITE may wait for the agent's own conclusion, a restart runs under
 * a live, already-silent call and must not.  Shared with netmon's grace. */
#define BSDK_ICE_RESTART_DEADLINE_MS 3000

/* Restart ICE for one call (RFC 8445 §9) and re-offer on `laddr`: new
 * ice-ufrag/ice-pwd, a fresh gather on the interface that now carries the
 * default route, and a re-INVITE driven from the estab handler once it reports
 * or the gathering deadline expires.  This is how a handover moves an ICE call
 * — see src/ice/ice_mod.c for why call_reset_transp() alone
 * cannot.  `call` is a `struct mdt_call *`.
 *
 * Returns 0 when a restart is under way, ENOENT when the call has no ICE
 * media-NAT (the plain re-offer is correct then), EALREADY when one is already
 * gathering, or an errorcode when nothing was changed. */
int  bsdk_ice_restart(void *call, const struct sa *laddr);

/* True when `call` (a `struct mdt_call *`) has a live ICE media-NAT with at least
 * one stream — the negotiated truth, as opposed to cfg.ice_enabled. */
bool bsdk_ice_call_active(void *call);

/* Register / unregister the "ice" media-NAT.  _init() runs after
 * mdt_media_init() (the stack's lists exist) and before any account; _close()
 * before mdt_media_close().  Both idempotent. */
int  bsdk_ice_module_init(void);
void bsdk_ice_module_close(void);

/* The call's ICE liveness state as an enum icea_state value (mirrors
 * RTCIceConnectionState; the public medut_ice_state_t has the same values). */
int  bsdk_ice_call_state(void *call);

/* The role the first stream's agent checks with right now: 1 controlling,
 * 0 controlled, -1 no ICE.  For diagnostics and tests. */
int  bsdk_ice_call_role(void *call);

/* The selected pair of the first stream, when there is one.  `ltype`/`rtype`
 * are enum ice_cand_type.  Returns false before a pair is selected. */
bool bsdk_ice_call_selected(void *call, struct sa *local, struct sa *remote,
			    int *ltype, int *rtype, uint32_t *rtt_ms,
			    uint32_t *generation);

/* The *base* address of the selected local candidate — the address packets
 * really leave from, which for a server- or peer-reflexive candidate is not
 * the candidate's own address.  netmon compares this against the route it
 * would pick now to decide whether the media path actually moved; comparing
 * a reflexive address instead reads as "moved" on every check.  False when
 * no pair is selected. */
bool bsdk_ice_call_laddr(void *call, struct sa *base);

/* True while an ICE call has not reached CONNECTED: its media path cannot
 * carry RTP yet, so adapt.c must not count the wait as silence (the same
 * reason bsdk_media_setup_pending() exists for the DTLS handshake). */
bool bsdk_ice_setup_pending(void *call);

/* A network change has been detected and settled.  Refreshes what the agent
 * can refresh without new signalling — the server-reflexive candidates, whose
 * NAT mapping a handover usually invalidates — so the re-INVITE netmon is
 * about to send carries the mapping that is live now.  Restarting ICE is a
 * separate, signalled decision and stays netmon's (bsdk_ice_restart). */
void bsdk_ice_network_changed(void);

/* Async RFC 3263 resolution. done_h fires on re_main thread.
 * port_hint > 0 skips NAPTR/SRV (explicit port in URI). */
int  bsdk_dns_resolve(const char *domain,
                      medut_transport_t transport_hint,
                      uint16_t port_hint,
                      bsdk_dns_done_h *done_h, void *arg);

/* Result accessors — targets are ordered lowest-priority-value first, then
 * highest weight, i.e. the order a client must try them in (RFC 2782 §3). */
size_t bsdk_dns_result_count(const struct bsdk_dns_result *res);
int    bsdk_dns_result_err(const struct bsdk_dns_result *res);
int    bsdk_dns_result_get(const struct bsdk_dns_result *res, size_t idx,
                           medut_transport_t *transport,
                           char *host, size_t host_sz, uint16_t *port);

/* ── transport.c ───────────────────────────────────────────────────────── */

int bsdk_parse_server_url(const char *url,
                           medut_transport_t *out_transport,
                           char *host, size_t host_sz,
                           uint16_t *port,
                           char *path, size_t path_sz);

int bsdk_build_outbound(const char *server_url,
                         const char *server_host, uint16_t server_port,
                         medut_transport_t transport,
                         char *buf, size_t buf_sz);

const char *bsdk_transport_str(medut_transport_t t);

/* ── WebSocket path (ws_path.c) ────────────────────────────────────────── */

extern char g_bsdk_ws_path[256];
extern char g_bsdk_ws_server[288];

/* Record/release the WebSocket server to pin outbound connections to.  Call
 * once per WS/WSS account on create, and the matching unset on destroy — the
 * servers are refcounted, and pinning is only active while all live accounts
 * agree on one server. */
void bsdk_ws_set_server(medut_transport_t tp, const char *host,
                         uint16_t port, const char *path);
void bsdk_ws_unset_server(medut_transport_t tp, const char *host,
                           uint16_t port, const char *path);

/* ── Utility macros ────────────────────────────────────────────────────── */

/* Safe string copy into a fixed buffer inside a struct. */
#define BSDK_STRCPY(dst, src) \
	do { if (src) str_ncpy((dst), (src), sizeof(dst)); \
	     else (dst)[0] = '\0'; } while (0)

/* ── Per-dialog custom header storage ──────────────────────────────────── */

struct bsdk_custom_hdr {
	struct le  le;
	char      *name;
	char      *value;
};

/* ── Deep-copy helpers ─────────────────────────────────────────────────── */

char *bsdk_strdup(const char *s);
void bsdk_cfg_deep_copy(medut_config_t *dst, const medut_config_t *src,
                         struct bsdk_ctx *ctx);
void bsdk_cfg_deep_free(struct bsdk_ctx *ctx);
void bsdk_acct_cfg_deep_copy(medut_account_config_t *dst,
                              const medut_account_config_t *src,
                              struct medut_account *acct);
void bsdk_acct_cfg_deep_free(struct medut_account *acct);

/* ── Global state reset (call from shutdown) ───────────────────────────── */

void bsdk_call_global_init(void);   /* call once from medut_init */
void bsdk_call_global_reset(void);  /* call from medut_shutdown / fail path */
void bsdk_tap_global_init(void);
void bsdk_tap_global_reset(void);

#endif /* BSDK_H */
