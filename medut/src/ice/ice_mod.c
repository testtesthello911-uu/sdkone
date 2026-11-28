/**
 * @file ice_mod.c  medut-ice: the stack's ICE media-NAT and SDK seams
 *
 * Registers as media-NAT "ice" (the id the UA matches to advertise
 * `Supported: ice`, and ftag "+sip.ice" for the Contact) and owns
 * everything between the call layer and the agent in ice_*.c: session and media
 * wrappers with stable pointers, one generation per stream sharing the
 * session's credentials, gathering and its deadline, the release of the
 * deferred INVITE / re-INVITE, connectivity checks primed while an inbound
 * call rings, the virtual-peer addressing that keeps DTLS/SRTP/RTP blind to
 * pair changes, the DTLS-gated candidate re-offer, peer-restart detection,
 * and the netmon seams (bsdk_ice_restart, bsdk_ice_call_active/state).
 *
 * Every behaviour carried over from src/ice_shim.c is marked with the date
 * of the on-device incident that produced it; see the plan for the list.
 *
 * Threads: the stack calls sessh/mediah/updateh/attrh and our handlers on
 * re_main.  The one exception is the stream-socket *send* helper, which
 * runs on the audio encoder thread for RTP: it reads only the
 * mutex-guarded txsel snapshot and never touches agent state.
 */

#include <stdlib.h>
#include <string.h>
#include "../core/medut_internal.h"
#include "ice_internal.h"


/* ── Objects ─────────────────────────────────────────────────────────────── */

struct icea_media;

/** What the call holds as `call->mnats`. */
struct icea_sess {
	struct le le;                 /* g_sessl                                */
	void *call;                   /* borrowed struct mdt_call * (estabh's arg)  */
	mdt_mnat_estab_h *estabh;
	struct sdp_session *sdp;      /* mem_ref'd: call_destructor frees the SDP
	                                 before the media-NAT                    */
	struct dnsc *dnsc;            /* borrowed; owned by the SIP stack        */
	int af;
	bool offerer;

	/* configured NAT servers (account > global > legacy single fields),
	 * re-read and re-resolved on every gather so refreshed TURN credentials
	 * reach the next restart; resolved into serverl */
	struct list srv_lookups;      /* owned struct srv_lookup               */
	unsigned srv_pending;         /* lookups still outstanding               */
	struct list serverl;          /* owned struct icea_server              */
	bool servers_ready;           /* DNS done (or nothing to resolve)        */
	bool srv_tcp_warned;

	/* credentials shared by every stream of one generation */
	uint32_t gen_seq;
	char lufrag[ICEA_UFRAG_LEN + 1];
	char lpwd[ICEA_PWD_LEN + 1];
	uint64_t tiebrk;

	struct list medial;           /* owned struct icea_media               */
	struct tmr tmr_gather;        /* gathering deadline                      */
	struct tmr tmr_bounce;        /* leave the call layer's stack first      */
	struct tmr tmr_reoffer;       /* re-offer held for the DTLS handshake    */
	struct tmr tmr_media;         /* media-start watchdog, from the answer   */
	uint64_t reoffer_due;

	bool released;                /* the offer has been handed to the call   */
	bool restarting;              /* a restart gather is outstanding         */
	bool in_estab;                /* inside estabh — see icea_updateh()      */
	bool await_answer;            /* a restart offer is on the wire          */
	bool reoffered;               /* the candidate re-offer was requested    */
	bool primed;                  /* checks started while ringing            */
	bool answered;                /* our SDP answer has been generated       */
	bool bounce_restart;          /* what tmr_bounce should do              */
	bool bounce_connh;
	bool bounce_gather;
	unsigned rrestarts;           /* peer restarts answered with our own     */

	struct icea_conf conf;
	enum icea_state state;
};

/** What the stream holds as `stream->mns`.  Its address never changes. */
struct icea_media {
	struct le le;                 /* sess->medial                           */
	struct icea_sess *sess;       /* borrowed; NULL once the session is gone */
	struct sdp_media *sdpm;       /* mem_ref'd                              */
	struct udp_sock *sock[ICEA_MAX_COMP];   /* mem_ref'd stream sockets     */
	struct udp_helper *uh[ICEA_MAX_COMP];   /* owned; LAYER_ICE            */
	struct { struct icea_media *m; unsigned compid; } hook[ICEA_MAX_COMP];
	unsigned ncomp;

	struct icea_gen *cur;         /* owned                                  */

	mtx_t *tx_mtx;                /* owned; guards txsel[]                   */
	struct icea_txsel txsel[ICEA_MAX_COMP];

	mdt_mnat_connected_h *connh;      /* borrowed: the stream's handler          */
	void *arg;

	struct sa vpeer[ICEA_MAX_COMP];  /* constant virtual peer per component */
	bool vpeer_set;
	bool connh_fired;
	bool held;                    /* connh deferred until our answer is out */
	bool nomedia_warned;          /* watchdog reported no writable pair      */
	bool plain;                   /* peer without ICE: pass through          */
	bool in_inject;               /* recv helper: this datagram is ours     */

	/* Attempt-9 diagnostics: TX/RX packet counts per media, so a
	 * video failure can be pinned to the ICE layer (consent drop /
	 * no selected pair) vs the stream layer.  Printed as one WARN
	 * line in media_destructor. */
	uint32_t c_tx_pass;         /* sent via the original socket */
	uint32_t c_tx_rewrite;      /* rewritten to the selected pair */
	uint32_t c_tx_consent_drop; /* dropped: consent expired */
	uint32_t c_rx_pass;         /* passed up to the stream (RTP/RTCP) */
	uint32_t c_rx_consumed;     /* consumed here (STUN / unknown src) */
	uint32_t c_rx_first_left;   /* attempt-10: mbuf bytes of the
				     * first packet passed up to the
				     * stream (0 = stripped before ICE) */
	bool c_rx_first_seen;       /* first passed-up packet recorded */

	/* DTLS that arrived before media started (see early_dtls_keep()) */
	struct mbuf *early[ICEA_MAX_COMP][ICEA_EARLY_DTLS_MAX];
	struct sa early_src[ICEA_MAX_COMP][ICEA_EARLY_DTLS_MAX];
	unsigned nearly[ICEA_MAX_COMP];

	struct sa signalled;          /* laddr the peer was told (re-offer rule)*/
	enum icea_state state;
};

static struct list g_sessl = LIST_INIT;
static struct mdt_mnat mdt_mnat_ice;   /* registered struct; defined at the end */


/* ── Helpers ─────────────────────────────────────────────────────────────── */

static void sdk_debug_h(const char *line)
{
	MDT_DBG("%s", line);
}


static struct icea_sess *sess_find(const void *call)
{
	struct le *le;

	LIST_FOREACH(&g_sessl, le) {
		struct icea_sess *s = le->data;
		if (s->call == call)
			return s;
	}
	return NULL;
}


static bool call_is_incoming(const struct icea_sess *s)
{
	return s->call &&
	       mdt_call_state((const struct mdt_call *)s->call) == MDT_CALL_INCOMING;
}


/* Has the peer been given our answer — fingerprint, setup role, credentials —
 * so that media may start?  True once we are out of the incoming state (a
 * delayed-offer INVITE answers in the ACK), and from the moment the call runs
 * updateh to build the answer itself: call_answer() calls us one step before
 * sdp_encode() and sipsess_answer(), so by the time anything else in this
 * module runs — a bounce, a socket callback — the answer is on the wire. */
static bool answer_is_out(const struct icea_sess *s)
{
	return s->answered || !call_is_incoming(s);
}


/* The address the call signals from: the session's own c= when set, else
 * the interface the stack would pick for the family. */
static const struct sa *sig_addr(const struct icea_sess *s)
{
	const struct sa *sig = s->sdp ? sdp_session_laddr(s->sdp) : NULL;

	if (sig && sa_isset(sig, SA_ADDR))
		return sig;
	return mdt_net_laddr_af(s->af);
}


/* Is a DTLS handshake configured and not yet finished on any stream?
 * The re-INVITE hold keys on this (2026-08-31: 9/9 calls that released a
 * re-offer mid-handshake died; 10/11 that held it lived). */
static bool sess_awaiting_secure(const struct icea_sess *s)
{
	struct list *streaml;
	struct le *le;
	bool dtls = false;

	if (!s || !s->sdp || !s->call)
		return false;

	LIST_FOREACH(&s->medial, le) {
		const struct icea_media *m = le->data;
		if (m->sdpm &&
		    sdp_media_session_rattr(m->sdpm, s->sdp, "fingerprint")) {
			dtls = true;
			break;
		}
	}
	if (!dtls)
		return false;

	streaml = mdt_call_streaml((const struct mdt_call *)s->call);
	if (!streaml)
		return false;

	LIST_FOREACH(streaml, le) {
		if (!mdt_stream_is_secure(le->data))
			return true;
	}
	return false;
}


/* ── DTLS before media starts ────────────────────────────────────────────── */

/* A peer that takes the DTLS client role (setup:active — Asterisk answering
 * our offer) sends its ClientHello the moment its own ICE concludes, which
 * is our nominated check reaching it: a millisecond or two before our ICE
 * sees the same pair succeed and starts media.  That ClientHello found no
 * DTLS socket, went up as RTP and was dropped, and the call waited for its
 * retransmission — one second of silence after answer (2026-11-03).  Keep
 * the few DTLS records that come before media starts and hand them to the
 * DTLS layer once it is there. */

static void early_dtls_flush(struct icea_media *m)
{
	for (unsigned c = 0; c < ICEA_MAX_COMP; c++) {
		for (unsigned i = 0; i < m->nearly[c]; i++)
			m->early[c][i] = mem_deref(m->early[c][i]);
		m->nearly[c] = 0;
	}
}

/* re_main: keep a DTLS record (RFC 7983: first byte 20..63) that came
 * before media started.  True when kept (the caller consumes it). */
static bool early_dtls_keep(struct icea_media *m, unsigned compid,
			    const struct sa *src, const struct mbuf *mb)
{
	const unsigned c = compid - 1;
	size_t n = mbuf_get_left(mb);
	struct mbuf *copy;
	uint8_t b;

	if (!n || n > 2048)
		return false;

	b = mbuf_buf(mb)[0];
	if (b < 20 || b > 63)
		return false;

	if (m->nearly[c] >= ICEA_EARLY_DTLS_MAX)
		return true;            /* enough: the peer retransmits anyway */

	copy = mbuf_alloc(n);
	if (!copy)
		return false;
	(void)mbuf_write_mem(copy, mbuf_buf(mb), n);
	copy->pos = 0;

	m->early[c][m->nearly[c]]     = copy;
	m->early_src[c][m->nearly[c]] = *src;
	m->nearly[c]++;

	MDT_DBG("Medut/ice: '%s' DTLS from %J before media started:"
		 " kept\n", sdp_media_name(m->sdpm), src);
	return true;
}

/* Media has started (the DTLS socket exists now): deliver what was kept,
 * as from the peer every later datagram appears to come from. */
static void early_dtls_replay(struct icea_media *m)
{
	for (unsigned c = 0; c < ICEA_MAX_COMP && c < m->ncomp; c++) {
		struct udp_sock *us = m->sock[c];

		for (unsigned i = 0; i < m->nearly[c]; i++) {
			struct mbuf *mb = m->early[c][i];
			struct sa src = m->vpeer_set && !m->plain
				? m->vpeer[c] : m->early_src[c][i];

			if (!us || !m->uh[c])
				break;

			MDT_INFO("Medut/ice: '%s' handing DTLS that came"
				  " before media started to the DTLS layer\n",
				  sdp_media_name(m->sdpm));

			m->in_inject = true;
			udp_recv_helper(us, &src, mb, m->uh[c]);
			m->in_inject = false;
		}
	}

	early_dtls_flush(m);
}


/* ── Virtual peer and connh ──────────────────────────────────────────────── */

static void vpeer_init(struct icea_media *m)
{
	int af = m->cur ? m->cur->af : AF_INET;

	for (unsigned i = 0; i < ICEA_MAX_COMP; i++) {
		sa_set_str(&m->vpeer[i], af == AF_INET6 ? ICEA_VPEER_V6
						       : ICEA_VPEER_V4,
			   (uint16_t)(ICEA_VPEER_PORT + i));
	}
	m->vpeer_set = true;
}


/* Deliver (or re-deliver) the connected handler with the virtual peer.
 * stream_mnat_connected() copies it into tx.raddr and starts DTLS the
 * first time; later calls undo stream_update()'s overwrite of tx.raddr
 * with the SDP address, so stream_is_ready() stays true even for a peer
 * that signals c=0.0.0.0. */
static void fire_connh(struct icea_media *m)
{
	if (!m->connh)
		return;
	if (!m->vpeer_set)
		vpeer_init(m);

	m->connh(&m->vpeer[0], m->ncomp > 1 ? &m->vpeer[1] : NULL, m->arg);
	m->connh_fired = true;
	m->held        = false;

	early_dtls_replay(m);
}


/* Plain RTP (peer offers no ICE, or an ICE mismatch): the stream talks to
 * the signalled address and the helpers pass everything through. */
static void fire_connh_plain(struct icea_media *m)
{
	const struct sa *raddr = sdp_media_raddr(m->sdpm);
	struct sa rtcp;

	if (!m->connh || !raddr || !sa_isset(raddr, SA_ALL))
		return;

	sdp_media_raddr_rtcp(m->sdpm, &rtcp);
	m->plain = true;
	mtx_lock(m->tx_mtx);
	for (unsigned i = 0; i < ICEA_MAX_COMP; i++) {
		m->txsel[i].us = mem_deref(m->txsel[i].us);
		m->txsel[i].consent_ok = false;
	}
	mtx_unlock(m->tx_mtx);

	m->connh(raddr, m->ncomp > 1 ? &rtcp : NULL, m->arg);
	m->connh_fired = true;

	early_dtls_replay(m);
}


/* Publish the selected pair of one component to the send helper. */
static void publish_txsel(struct icea_media *m, unsigned compid)
{
	struct icea_gen *gen = m->cur;
	struct icea_pair *p = gen ? gen->selected[compid - 1] : NULL;
	struct icea_txsel sel;
	struct udp_sock *old;

	memset(&sel, 0, sizeof(sel));
	if (p) {
		sel.dst            = p->rc->addr;
		sel.us             = mem_ref(p->lc->port->us);
		sel.is_stream_sock = p->lc->port->is_stream_sock;
		sel.consent_ok     = icea_pair_consent_ok(p, icea_now()) ||
				     p->last_consent_ok == 0;
	}

	mtx_lock(m->tx_mtx);
	old = m->txsel[compid - 1].us;
	m->txsel[compid - 1] = sel;
	mtx_unlock(m->tx_mtx);
	mem_deref(old);
}


/* ── Offer release and the deadline ──────────────────────────────────────── */

/* Hand the offer to the call.  On success in_estab flags that any updateh
 * the call runs from inside estabh belongs to *our* offer, not to an answer
 * (2026-09-02: checks against the peer's old credentials, 401 every time).
 * On failure `s` may be gone when estabh returns (CALL_EVENT_CLOSED). */
static void estab_release(struct icea_sess *s, int err, uint16_t scode,
			  const char *reason)
{
	if (err || scode) {
		s->estabh(err, scode, reason, s->call);
		return;
	}
	s->in_estab = true;
	s->estabh(0, 0, NULL, s->call);
	s->in_estab = false;
}


static void prime_conncheck(struct icea_sess *s);


static bool all_gathered(const struct icea_sess *s)
{
	struct le *le;

	LIST_FOREACH(&s->medial, le) {
		const struct icea_media *m = le->data;
		if (m->cur && !icea_gather_done(m->cur))
			return false;
	}
	return !list_isempty(&s->medial);
}


static bool relay_only_unmet(const struct icea_sess *s)
{
	struct le *le;

	if (s->conf.policy != ICEA_TRANSPORT_RELAY)
		return false;

	LIST_FOREACH(&s->medial, le) {
		const struct icea_media *m = le->data;
		const struct icea_cand *def =
			m->cur ? icea_cand_default(m->cur, 1) : NULL;
		if (!def || def->type != ICE_CAND_TYPE_RELAY)
			return true;
	}
	return false;
}


/**
 * Write this stream's ICE attributes, then re-baseline what the peer has been
 * told our media address is.
 *
 * `signalled` is seeded in icea_mediah() from the *session* address, which is
 * all there is before gathering produces anything — and on an SDP session that
 * is the placeholder `0.0.0.0`/port 9 or the private host address.  The offer
 * that actually goes out carries the reflexive address gathering just found,
 * so comparing a later selection against the seed reports "never signalled"
 * for an address the peer was told about, and the log says so in as many
 * words.  Take the baseline from what the SDP carries at the moment the call is
 * about to build the offer or answer from it.
 */
static void media_write_sdp(struct icea_sess *s, struct icea_media *m)
{
	const struct sa *laddr;

	if (!m->cur || !m->sdpm)
		return;

	(void)icea_sdp_write_local(m->cur, s->sdp, m->sdpm, true);

	laddr = sdp_media_laddr(m->sdpm);
	if (laddr && sa_isset(laddr, SA_ADDR))
		m->signalled = *laddr;
}


static void write_all_sdp(struct icea_sess *s)
{
	struct le *le;

	LIST_FOREACH(&s->medial, le)
		media_write_sdp(s, le->data);
}


/* Every stream has gathered (or the deadline gave up waiting). */
static void release_offer(struct icea_sess *s, const char *why)
{
	tmr_cancel(&s->tmr_gather);
	write_all_sdp(s);

	if (relay_only_unmet(s)) {
		/* Correction 8: an offer with credentials but no relay
		 * candidates would make the peer fall back to c= — a policy
		 * violation.  Initial offer: fail the call fast.  Restart:
		 * no re-INVITE, report, leave the call as it is. */
		MDT_WARN("Medut/ice: relay-only policy and no relayed"
			" candidate (%s) — %s\n", why,
			s->restarting ? "not re-offering" : "failing the call");
		if (s->restarting) {
			s->restarting = false;
			bsdk_netmon_call_ice_failed((struct mdt_call *)s->call,
						    ETIMEDOUT);
			return;
		}
		s->released = true;
		estab_release(s, ETIMEDOUT, 0, NULL);
		return;
	}

	if (s->released && !s->restarting) {
		/* A late report on an offer already out (2026-08-31 lesson):
		 * never a re-INVITE mid-handshake.  The prflx rule in
		 * on_selected() decides whether the new address needs one. */
		MDT_DBG("Medut/ice: gathering reported again after the offer"
		      " went out (%s) — nothing to send\n", why);
		return;
	}

	bool was_restart = s->restarting;
	s->restarting = false;
	s->released   = true;

	MDT_INFO("Medut/ice: %s — %s\n",
	     was_restart ? "restart gathered" : "gathered", why);

	estab_release(s, 0, 0, NULL);

	/* estabh may have ended the call; only continue if we still exist */
	if (!sess_find(s->call))
		return;

	if (!was_restart)
		prime_conncheck(s);
}


static void gather_deadline_h(void *arg)
{
	struct icea_sess *s = arg;
	struct le *le;

	if (s->released && !s->restarting)
		return;

	MDT_WARN("Medut/ice: %s gathering did not complete in %u ms —"
		" offering what exists\n",
		s->restarting ? "restart" : "candidate",
		g_bsdk.cfg.ice_gathering_timeout_ms
			? g_bsdk.cfg.ice_gathering_timeout_ms
			: BSDK_ICE_RESTART_DEADLINE_MS);

	/* A stream whose gather never reported still has its host
	 * candidate; the deadline itself concludes gathering for it. */
	LIST_FOREACH(&s->medial, le) {
		struct icea_media *m = le->data;
		if (!m->cur || m->cur->gathered)
			continue;
		/* Still waiting on the server lookups: the gather never ran,
		 * so not even the host candidates exist yet.  Host-only now;
		 * a lookup landing later only matters to the next gather. */
		if (list_isempty(&m->cur->lcandl)) {
			s->servers_ready = true;
			list_flush(&s->srv_lookups);
			s->srv_pending = 0;
			/* a held completion: the gather must not conclude (and
			 * release the offer) from inside this loop */
			m->cur->gather_pending = 1;
			(void)icea_gather_start(m->cur, NULL, 0, 0);
		}
		m->cur->gather_pending = 0;
		m->cur->gathered = true;
		icea_cand_redund_elim(m->cur);
	}

	release_offer(s, "deadline");
}


/* ── Engine callbacks (owner side) ───────────────────────────────────────── */

static void on_gathered(struct icea_gen *gen, void *arg)
{
	struct icea_media *m = arg;
	struct icea_sess *s = m->sess;
	(void)gen;

	if (!s)
		return;

	media_write_sdp(s, m);

	if (all_gathered(s))
		release_offer(s, "all streams gathered");
}


static enum icea_state sess_state(const struct icea_sess *s)
{
	enum icea_state worst = ICEA_STATE_COMPLETED;
	struct le *le;
	bool any = false;

	/* worse wins: failed < disconnected < checking < connected < completed */
	static const int rank[] = { 2, 2, 2, 3, 4, 1, 0, 2 };

	LIST_FOREACH(&s->medial, le) {
		const struct icea_media *m = le->data;
		if (!m->cur)
			continue;
		any = true;
		if (rank[m->cur->state] < rank[worst])
			worst = m->cur->state;
	}
	return any ? worst : ICEA_STATE_NEW;
}


/* MEDUT_EV_ICE_STATE, built the way netmon_emit() builds its events:
 * strings packed into the queued event's own buffer, the call handle borrowed
 * (the wrapper outlives every event queued before its CALL_ENDED). */
static void emit_ice_state(struct icea_sess *s, struct icea_media *m,
			   enum icea_state prev, enum icea_state now)
{
	struct medut_call *lc = bsdk_call_find((struct mdt_call *)s->call);
	struct medut_queued_event *qev;
	const struct icea_pair *p = m->cur ? m->cur->selected[0] : NULL;
	size_t off = 0;
	int n;

	if (!lc)
		return;

	atomic_store(&lc->ice_state, (int)now);

	qev = bsdk_qev_alloc();
	if (!qev)
		return;

	qev->ev.type              = MEDUT_EV_ICE_STATE;
	qev->ev.u.ice.call        = (medut_call_handle_t)lc;
	qev->ev.u.ice.state       = (medut_ice_state_t)now;
	qev->ev.u.ice.prev        = (medut_ice_state_t)prev;
	qev->ev.u.ice.generation  = m->cur ? m->cur->seq : 0;
	qev->ev.u.ice.local_type  = p ? (medut_ice_cand_type_t)p->lc->type
				      : MEDUT_ICE_CAND_NONE;
	qev->ev.u.ice.remote_type = p ? (medut_ice_cand_type_t)p->rc->type
				      : MEDUT_ICE_CAND_NONE;
	qev->ev.u.ice.rtt_ms      = p ? (float)p->rtt_ms : 0.f;
	qev->ev.u.ice.error       = now == ICEA_STATE_FAILED ? MEDUT_ERR_TIMEOUT
							     : MEDUT_OK;

	qev->ev.u.ice.local_addr = qev->buf + off;
	n = p ? re_snprintf(qev->buf + off, sizeof(qev->buf) - off, "%J",
			    &p->lc->addr) : 0;
	if (n < 0) n = 0;
	off += (size_t)n + 1;
	qev->buf[off - 1] = 0;

	qev->ev.u.ice.remote_addr = qev->buf + off;
	n = p ? re_snprintf(qev->buf + off, sizeof(qev->buf) - off, "%J",
			    &p->rc->addr) : 0;
	if (n < 0) n = 0;
	qev->buf[off + (size_t)n] = 0;

	bsdk_event_post_qev(qev);
}


static void on_state(struct icea_gen *gen, enum icea_state prev,
		     enum icea_state now, void *arg)
{
	struct icea_media *m = arg;
	struct icea_sess *s = m->sess;
	enum icea_state agg;

	m->state = now;
	if (!s)
		return;

	MDT_INFO("Medut/ice: '%s' gen %u: %s -> %s\n", sdp_media_name(m->sdpm),
	     gen->seq, icea_state_name(prev), icea_state_name(now));

	if (now == ICEA_STATE_FAILED) {
		/* Report, never tear down: the app decides (2026-09-10 —
		 * three silent calls that nobody had been told about). */
		bsdk_netmon_call_ice_failed((struct mdt_call *)s->call, ETIMEDOUT);
	}

	agg = sess_state(s);
	if (agg != s->state) {
		enum icea_state before = s->state;

		s->state = agg;
		/* netmon reads this to tell "our path died" from "the far end
		 * went quiet" when it is asked to repair a stall. */
		bsdk_netmon_call_ice_state((struct mdt_call *)s->call, (int)before,
					   (int)agg);
		emit_ice_state(s, m, before, agg);
	}
}


static void bounce_h(void *arg);


static void on_selected(struct icea_gen *gen, unsigned compid, void *arg)
{
	struct icea_media *m = arg;
	struct icea_sess *s = m->sess;
	struct icea_pair *p = gen->selected[compid - 1];

	publish_txsel(m, compid);

	if (!s || !p || m->plain)
		return;

	/* First writable pair: start media — unless the call is still
	 * ringing on our side.  dtls_srtp would send its ClientHello before
	 * the peer has our answer (fingerprint, setup role, ufrag), lose it,
	 * and burn its restart budget (2026-08-31). */
	if (!m->connh_fired && p->ws == ICEA_WS_WRITABLE) {
		if (!answer_is_out(s)) {
			if (!m->held)
				MDT_INFO("Medut/ice: '%s' concluded on %J while"
				     " ringing — media starts with the answer\n",
				     sdp_media_name(m->sdpm), &p->rc->addr);
			m->held = true;
		}
		else {
			fire_connh(m);
		}
	}

	/* Candidate re-offer rule (kept through PR1, dropped last): the
	 * local candidate ICE settled on was never signalled — a
	 * peer-reflexive address behind a per-destination NAT — so the peer
	 * may filter our media until told.  One re-offer per session, held
	 * behind the DTLS handshake, abandoned rather than sent late. */
	if (compid == 1 && !s->reoffered && sa_isset(&m->signalled, SA_ADDR) &&
	    !sa_cmp(&p->lc->addr, &m->signalled, SA_ADDR) &&
	    p->lc->type == ICE_CAND_TYPE_PRFLX && s->released &&
	    !s->restarting) {
		s->reoffered = true;
		MDT_INFO("Medut/ice: selected local candidate %J was never"
		     " signalled (offered %J) — re-offering it\n",
		     &p->lc->addr, &m->signalled);
		s->reoffer_due = icea_now() + ICEA_REOFFER_SECURE_DEADLINE_MS;
		tmr_start(&s->tmr_reoffer, ICEA_REOFFER_POLL_MS,
			  bounce_h, s);   /* bounce_h checks the DTLS gate */
	}
}


static void on_data(struct icea_gen *gen, unsigned compid,
		    const struct sa *src, struct mbuf *mb, void *arg)
{
	struct icea_media *m = arg;
	struct udp_sock *us = m->sock[compid - 1];
	(void)gen; (void)src;

	if (!us || !m->uh[compid - 1])
		return;
	if (!m->vpeer_set)
		vpeer_init(m);

	/* Data that arrived on one of the agent's own ports (relay): hand it
	 * to the stream socket above our layer, as coming from the vpeer. */
	m->in_inject = true;
	udp_recv_helper(us, &m->vpeer[compid - 1], mb, m->uh[compid - 1]);
	m->in_inject = false;
}


/* ── Stream-socket helpers (LAYER_ICE) ───────────────────────────────────── */

static struct icea_port *stream_port(struct icea_media *m, unsigned compid)
{
	return m->cur ? icea_port_find(m->cur, m->sock[compid - 1]) : NULL;
}


/* re_main */
static bool stream_recv_h(struct sa *src, struct mbuf *mb, void *arg)
{
	struct { struct icea_media *m; unsigned compid; } *hook = arg;
	struct icea_media *m = hook->m;
	unsigned compid = hook->compid;
	struct icea_gen *gen = m->cur;
	struct icea_port *port;

	if (m->in_inject) {
		++m->c_rx_pass;
		return false;              /* our own injection: pass up */
	}
	if (!gen || m->plain) {
		++m->c_rx_pass;
		return false;
	}

	port = stream_port(m, compid);
	if (!port) {
		++m->c_rx_pass;
		return false;
	}

	if (icea_route_stun_demux(gen, port, src, mb)) {
		++m->c_rx_consumed;
		return true;
	}

	if (icea_pair_by_src(gen, compid, port, src)) {
		icea_pair_note_data(gen, compid, port, src);
	}
	else if (gen->conf->drop_unknown_src) {
		++m->c_rx_consumed;
		return true;
	}

	if (!m->connh_fired && early_dtls_keep(m, compid, src, mb)) {
		++m->c_rx_consumed;
		return true;
	}

	if (m->vpeer_set)
		*src = m->vpeer[compid - 1];

	/* Attempt-10 size probe: mbuf bytes of the first packet
	 * passed up to the stream.  The ICE recv helper never touches
	 * mb->pos/end (it only demuxes), so this must equal the
	 * datagram size the socket read — a 12 here on video (header
	 * only) proves the strip is on the TX side, before the wire. */
	if (!m->c_rx_first_seen) {
		m->c_rx_first_left = (uint32_t)mbuf_get_left(mb);
		m->c_rx_first_seen = true;
	}

	++m->c_rx_pass;
	return false;
}


/* Any thread (audio encoder for RTP).  Reads only the txsel snapshot. */
static bool stream_send_h(int *err, struct sa *dst, struct mbuf *mb, void *arg)
{
	struct { struct icea_media *m; unsigned compid; } *hook = arg;
	struct icea_media *m = hook->m;
	struct icea_txsel sel;

	if (m->plain) {
		++m->c_tx_pass;
		return false;
	}

	/* STUN is always addressed explicitly by the engine: never rewrite */
	if (icea_is_stun(mb))
		return false;

	mtx_lock(m->tx_mtx);
	sel = m->txsel[hook->compid - 1];
	if (sel.us)
		mem_ref(sel.us);
	mtx_unlock(m->tx_mtx);

	if (!sel.us) {
		/* Nothing selected yet: pass through — the packet goes
		 * to the stream's SDP raddr (192.0.2.1:9 discard before
		 * ICE concludes, i.e. lost).  The counter tells the
		 * diagnostic run whether video TX ever got a pair. */
		++m->c_tx_pass;
		return false;
	}

	if (!sel.consent_ok) {
		/* RFC 7675 §5.1: consent expired — MUST cease sending */
		++m->c_tx_consent_drop;
		if (m->c_tx_consent_drop == 1 ||
		    m->c_tx_consent_drop % 100 == 0)
			MDT_WARN("ice: '%s' consent expired, dropping RTP "
				 "(total %u)\n",
				 sdp_media_name(m->sdpm),
				 m->c_tx_consent_drop);
		mem_deref(sel.us);
		*err = 0;
		return true;
	}

	*dst = sel.dst;

	if (sel.is_stream_sock) {
		/* the selected port is this very socket: fall through with
		 * the rewritten destination, no re-entry */
		++m->c_tx_rewrite;
		mem_deref(sel.us);
		return false;
	}

	/* another socket (relay / interface port): send there instead.
	 * Relay channel data needs 4 bytes of headroom. */
	if (mb->pos < 4) {
		struct mbuf *mb2 = mbuf_alloc(mbuf_get_left(mb) + 4);
		if (!mb2) {
			mem_deref(sel.us);
			*err = ENOMEM;
			return true;
		}
		mb2->pos = mb2->end = 4;
		mbuf_write_mem(mb2, mbuf_buf(mb), mbuf_get_left(mb));
		mb2->pos = 4;
		*err = udp_send(sel.us, dst, mb2);
		mem_deref(mb2);
	}
	else {
		*err = udp_send(sel.us, dst, mb);
	}
	++m->c_tx_rewrite;
	mem_deref(sel.us);
	return true;
}


/* ── Generations ─────────────────────────────────────────────────────────── */

static void sess_new_credentials(struct icea_sess *s)
{
	s->gen_seq++;
	rand_str(s->lufrag, sizeof(s->lufrag));
	rand_str(s->lpwd, sizeof(s->lpwd));
	s->tiebrk = rand_u64();
}


/* ── Per-interface ports (PR3) ───────────────────────────────────────────── */

enum { ICEA_EXTRA_IFS_MAX = 2 };

struct extra_if_ctx {
	struct icea_media *m;
	struct icea_gen *gen;
	const struct sa *sig;
	const char *sig_ifname;
	unsigned added;
	uint16_t pmin, pmax;
};

/* Interfaces that never carry a call: loopback, container bridges and
 * their veth halves, libvirt, Docker. */
static bool ifname_is_virtual(const char *name)
{
	return (!strncmp(name, "lo", 2) && (name[2] == 0 || name[2] == ':')) ||
	       !strncmp(name, "docker", 6) || !strncmp(name, "br-", 3) ||
	       !strncmp(name, "veth", 4)   || !strncmp(name, "virbr", 5) ||
	       !strncmp(name, "vmnet", 5)  || !strncmp(name, "vboxnet", 7) ||
	       !strncmp(name, "awdl", 4)   || !strncmp(name, "llw", 3) ||
	       !strncmp(name, "p2p", 3)    || !strncmp(name, "dummy", 5);
}

static bool extra_if_h(const char *ifname, const struct sa *sa, void *arg)
{
	struct extra_if_ctx *ctx = arg;
	struct icea_media *m = ctx->m;
	struct icea_gen *gen = ctx->gen;
	int cost;

	if (ctx->added >= ICEA_EXTRA_IFS_MAX)
		return true;                       /* stop */
	if (!ifname || !sa || sa_af(sa) != gen->af)
		return false;
	if (sa_is_loopback(sa) || sa_is_linklocal(sa) || sa_is_any(sa))
		return false;
	if (ctx->sig && sa_cmp(sa, ctx->sig, SA_ADDR))
		return false;                      /* the signalling path */
	if (ctx->sig_ifname && ctx->sig_ifname[0] &&
	    !strcmp(ifname, ctx->sig_ifname))
		return false;                      /* a second address of it */
	if (ifname_is_virtual(ifname) || !bsdk_net_if_pinnable(ifname))
		return false;

	/* already carried over from the previous generation */
	{
		struct le *le;
		LIST_FOREACH(&gen->portl, le) {
			const struct icea_port *p = le->data;
			if (!p->is_stream_sock && sa_cmp(&p->laddr, sa, SA_ADDR))
				return false;
		}
	}

	cost = bsdk_net_if_cost(ifname);

	for (unsigned i = 0; i < m->ncomp; i++) {
		struct icea_port *port = NULL;
		int err;

		/* pinned to the interface's network before bind: see
		 * icea_port_alloc() and conf.pin_fd */
		err = icea_port_alloc(gen, i + 1, sa, ifname, cost, ctx->pmin,
				      ctx->pmax, &port);
		if (err) {
			MDT_DBG("Medut/ice: no pinned port on %s (%j): %m —"
			      " not gathering there\n", ifname, sa, err);
			return false;
		}
	}

	ctx->added++;
	MDT_INFO("Medut/ice: also gathering on %s (%j, cost %d)\n", ifname, sa,
	     cost);
	return false;
}

struct if_present_ctx {
	const struct sa *addr;
	const char *ifname;
	bool present;
};

static bool if_present_h(const char *ifname, const struct sa *sa, void *arg)
{
	struct if_present_ctx *ctx = arg;

	if (ifname && sa && !strcmp(ifname, ctx->ifname) &&
	    sa_cmp(sa, ctx->addr, SA_ADDR))
		ctx->present = true;
	return ctx->present;
}

/* Move the previous generation's own (non-stream, non-relay) ports to the
 * new one when their interface still carries that address.  A gather still
 * in flight on them is cancelled and re-run by the new generation. */
static void gen_carry_ports(struct icea_media *m, struct icea_gen *gen,
			    const char *sig_ifname)
{
	struct le *le, *tmp;

	if (!m->cur || !g_bsdk.cfg.ice_multipath)
		return;

	LIST_FOREACH_SAFE(&m->cur->portl, le, tmp) {
		struct icea_port *port = le->data;
		struct if_present_ctx ctx = { .addr = &port->laddr,
					      .ifname = port->ifname };

		if (port->is_stream_sock || port->turnc || port->is_virtual)
			continue;

		(void)net_if_apply(if_present_h, &ctx);
		if (!ctx.present)
			continue;

		list_unlink(&port->le);
		port->gen     = gen;
		port->ct_gath = mem_deref(port->ct_gath);
		if (!port->gathered)
			sa_init(&port->srflx, AF_UNSPEC);
		port->carried = true;
		port->primary = sig_ifname && !strcmp(port->ifname, sig_ifname);
		list_append(&gen->portl, &port->le, port);

		MDT_INFO("Medut/ice: carrying %s (%J%s) into generation %u\n",
		     port->ifname, &port->laddr,
		     port->gathered ? ", mapping known" : "", gen->seq);
	}
}

static void gen_add_interface_ports(struct icea_media *m, struct icea_gen *gen,
				    const struct sa *sig, const char *sig_ifname)
{
	const struct mdt_port_range *ports = mdt_rtp_ports();
	struct extra_if_ctx ctx = {
		.m = m, .gen = gen, .sig = sig, .sig_ifname = sig_ifname,
		.pmin = ports ? ports->min : 0,
		.pmax = ports ? ports->max : 0,
	};

	if (!g_bsdk.cfg.ice_multipath)
		return;

	(void)net_if_apply(extra_if_h, &ctx);
}


/* A generation for `m`: the session's current credentials, the stream
 * sockets attached as ports on the signalling address (PR1: one wildcard
 * socket per component, labelled with the interface the call signals from
 * — the ice-ifsel lesson, 2026-08-31 / 2026-09-02). */
static int gen_new(struct icea_media *m, const struct sa *laddr)
{
	struct icea_sess *s = m->sess;
	struct icea_gen_cb cb = {
		.gathered = on_gathered, .state = on_state,
		.selected = on_selected, .data = on_data, .arg = m,
	};
	struct icea_gen *gen = NULL;
	const struct sa *sig = laddr && sa_isset(laddr, SA_ADDR) ? laddr
							       : sig_addr(s);
	char ifname[16] = "";
	int err;

	err = icea_gen_alloc(&gen, &s->conf, s->gen_seq,
			     s->offerer ? ICE_ROLE_CONTROLLING
					: ICE_ROLE_CONTROLLED,
			     s->af, m->ncomp, &cb);
	if (err)
		return err;

	str_ncpy(gen->lufrag, s->lufrag, sizeof(gen->lufrag));
	str_ncpy(gen->lpwd, s->lpwd, sizeof(gen->lpwd));
	gen->tiebrk = s->tiebrk;

	if (sig)
		(void)net_if_getname(ifname, sizeof(ifname), sa_af(sig), sig);

	for (unsigned i = 0; i < m->ncomp; i++) {
		struct icea_port *port = NULL;
		struct sa local, paddr;

		if (!m->sock[i])
			continue;
		if (udp_local_get(m->sock[i], &local))
			continue;

		/* the wildcard socket, labelled with the signalling address */
		paddr = sig && sa_isset(sig, SA_ADDR) ? *sig : local;
		sa_set_port(&paddr, sa_port(&local));

		err = icea_port_attach(gen, i + 1, m->sock[i], &paddr, ifname,
				       0, true, &port);
		if (err)
			break;
		port->bypass_uh = m->uh[i];
		port->primary   = true;

		/* Same socket, same interface as the previous generation: the
		 * NAT mapping it learned is still the one (a stall repair
		 * restarts on an unchanged path) — no second round trip. */
		if (m->cur) {
			struct icea_port *prev = icea_port_find(m->cur, m->sock[i]);
			if (prev && prev->gathered &&
			    sa_isset(&prev->srflx, SA_ADDR) &&
			    !strcmp(prev->ifname, port->ifname)) {
				port->srflx    = prev->srflx;
				port->gathered = true;
				port->carried  = true;
			}
		}
	}
	if (err) {
		mem_deref(gen);
		return err;
	}

	/* Ports on other interfaces survive a restart: the socket, its
	 * network pinning and the reflexive mapping it learned all stay
	 * valid, so the new generation offers them at once — which is the
	 * whole point of gathering on cellular before Wi-Fi goes away. */
	gen_carry_ports(m, gen, ifname);

	/* PR3: a port of our own on every other interface the platform can
	 * pin a socket to (cellular next to Wi-Fi on a phone, a VPN on a
	 * desktop), so the generation gathers and checks on it alongside the
	 * signalling path.  A handover then offers candidates that already
	 * exist instead of waiting on a fresh gather, and against a peer that
	 * renominates the switch needs no re-INVITE at all. */
	gen_add_interface_ports(m, gen, sig, ifname);

	mem_deref(m->cur);
	m->cur = gen;
	return 0;
}


static int media_start_gather(struct icea_media *m)
{
	struct icea_sess *s = m->sess;
	const struct mdt_port_range *ports = mdt_rtp_ports();
	uint16_t pmin = ports ? ports->min : 0;
	uint16_t pmax = ports ? ports->max : 0;

	if (!m->cur)
		return EINVAL;

	return icea_gather_start(m->cur, &s->serverl, pmin, pmax);
}


static void sess_start_gathering(struct icea_sess *s)
{
	struct le *le;

	s->servers_ready = true;

	LIST_FOREACH(&s->medial, le) {
		struct icea_media *m = le->data;
		int err;

		if (!m->cur || m->cur->gathered || m->cur->gather_pending)
			continue;
		err = media_start_gather(m);
		if (err)
			MDT_WARN("Medut/ice: '%s': gathering failed to start"
				" (%m)\n", sdp_media_name(m->sdpm), err);
	}
}


/* ── Checks: start, prime, remote updates ────────────────────────────────── */

static void media_maybe_start_checks(struct icea_media *m)
{
	struct icea_gen *gen = m->cur;

	if (!gen || !gen->remote_ready || gen->checking || m->plain)
		return;

	if (icea_gen_start_checks(gen))
		MDT_WARN("Medut/ice: '%s': could not start checks\n",
			sdp_media_name(m->sdpm));
}


/* Inbound call: the peer's offer is already in the SDP when we gather, so
 * run the checks while the phone rings instead of after the answer
 * (2026-08-31: 5.9 s of dead air on cellular otherwise). */
static void prime_conncheck(struct icea_sess *s)
{
	struct le *le;

	if (s->primed || !call_is_incoming(s))
		return;

	LIST_FOREACH(&s->medial, le) {
		struct icea_media *m = le->data;
		if (!m->cur)
			continue;
		(void)icea_sdp_read_remote(m->cur, s->sdp, m->sdpm, NULL);
		/* the caller cannot answer these before it has our answer */
		icea_gen_set_early(m->cur, !s->answered);
		if (icea_sdp_peer_supports_ice(m->cur, m->sdpm))
			media_maybe_start_checks(m);
	}
	s->primed = true;
	MDT_INFO("Medut/ice: running the connectivity checks while the call"
	     " rings\n");
}


/* ── Media-start watchdog ────────────────────────────────────────────────── */

/* Has this stream had its answer, and is it still waiting for ICE to hand
 * the media a path?  A stream whose peer has not answered yet (an outbound
 * call still ringing) is not waiting on us. */
static bool media_start_pending(const struct icea_sess *s,
				const struct icea_media *m)
{
	return answer_is_out(s) && m->cur && m->cur->remote_ready &&
	       !m->connh_fired && !m->plain;
}


/* dtls_srtp's handshake watchdog starts with the handshake, and the
 * handshake starts only when we fire connh.  A path ICE settled on without
 * telling the stream therefore left the call silent with nothing in the log
 * to say so (2026-09-29: ICE completed, no `start DTLS`, no warning).  This
 * covers the gap before that, from the answer on.  A writable pair with no
 * media is our own bug: say so, and start it.  No writable pair yet is
 * reported once and watched until there is one. */
static void media_watchdog_h(void *arg)
{
	struct icea_sess *s = arg;
	struct le *le;
	bool pending = false;

	LIST_FOREACH(&s->medial, le) {
		struct icea_media *m = le->data;
		const struct icea_pair *p;

		if (!media_start_pending(s, m))
			continue;

		p = m->cur->selected[0];
		if (p && p->ws == ICEA_WS_WRITABLE) {
			MDT_WARN("Medut/ice: '%s': ICE is %s on %J but media"
				" never started — starting it now\n",
				sdp_media_name(m->sdpm),
				icea_state_name(m->cur->state), &p->rc->addr);
			fire_connh(m);
			continue;
		}

		pending = true;
		if (!m->nomedia_warned) {
			m->nomedia_warned = true;
			MDT_WARN("Medut/ice: '%s': no writable ICE pair %u ms"
				" after the answer (ICE %s) — no audio until"
				" there is one\n", sdp_media_name(m->sdpm),
				ICEA_MEDIA_START_DEADLINE_MS,
				icea_state_name(m->cur->state));
		}
	}

	if (pending)
		tmr_start(&s->tmr_media, ICEA_MEDIA_START_POLL_MS,
			  media_watchdog_h, s);
}


static void arm_media_watchdog(struct icea_sess *s)
{
	struct le *le;

	if (tmr_isrunning(&s->tmr_media))
		return;

	LIST_FOREACH(&s->medial, le) {
		if (media_start_pending(s, le->data)) {
			tmr_start(&s->tmr_media, ICEA_MEDIA_START_DEADLINE_MS,
				  media_watchdog_h, s);
			return;
		}
	}
}


static void bounce_h(void *arg)
{
	struct icea_sess *s = arg;
	struct le *le;

	/* the held re-offer: release once secure, abandon at the deadline */
	if (tmr_isrunning(&s->tmr_reoffer) || s->reoffer_due) {
		if (sess_awaiting_secure(s)) {
			if (icea_now() < s->reoffer_due) {
				tmr_start(&s->tmr_reoffer, ICEA_REOFFER_POLL_MS,
					  bounce_h, s);
				return;
			}
			s->reoffer_due = 0;
			MDT_WARN("Medut/ice: media encryption not secure after"
				" %u ms — dropping the candidate re-offer\n",
				ICEA_REOFFER_SECURE_DEADLINE_MS);
			return;
		}
		s->reoffer_due = 0;
		write_all_sdp(s);
		MDT_INFO("Medut/ice: re-offering the selected candidate\n");
		estab_release(s, 0, 0, NULL);
		return;
	}

	if (s->bounce_gather) {
		s->bounce_gather = false;
		sess_start_gathering(s);
	}

	if (s->bounce_connh) {
		s->bounce_connh = false;
		LIST_FOREACH(&s->medial, le) {
			struct icea_media *m = le->data;
			if (m->held) {
				m->held = false;
				MDT_INFO("Medut/ice: '%s': answer is out —"
				     " starting media\n", sdp_media_name(m->sdpm));
				fire_connh(m);
			}
		}
	}

	if (s->bounce_restart) {
		s->bounce_restart = false;
		int err = bsdk_ice_restart(s->call, NULL);
		if (err && err != EALREADY)
			MDT_WARN("Medut/ice: restart in answer to the peer's"
				" failed (%m)\n", err);
	}
}


/* ── The media-NAT vtable ────────────────────────────────────────────────── */

static void media_destructor(void *data)
{
	struct icea_media *m = data;

	/* Attempt-9 diagnostic summary: one WARN line per media
	 * (audio + video).  Reads: tx_pass = sent via the original
	 * socket (to the SDP raddr — lost when that is the 192.0.2.1:9
	 * discard address); tx_rewrite = sent to the selected ICE
	 * pair; tx_consent_drop = consent-expired drops;
	 * rx_pass/rx_consumed = packets passed up vs consumed here.
	 * Attempt-10: rx_first_left = mbuf bytes of the first packet
	 * passed up (video payload probe). */
	MDT_WARN("ice: '%s' diag tx_pass=%u tx_rewrite=%u "
		 "tx_consent_drop=%u rx_pass=%u rx_consumed=%u "
		 "rx_first_left=%u\n",
		 m->sdpm ? sdp_media_name(m->sdpm) : "?",
		 m->c_tx_pass, m->c_tx_rewrite, m->c_tx_consent_drop,
		 m->c_rx_pass, m->c_rx_consumed, m->c_rx_first_left);

	list_unlink(&m->le);

	/* generation first: it stops the tick and drops the ping table,
	 * and its ports hold references to the sockets below */
	m->cur = mem_deref(m->cur);

	if (m->tx_mtx) {
		mtx_lock(m->tx_mtx);
		for (unsigned i = 0; i < ICEA_MAX_COMP; i++)
			m->txsel[i].us = mem_deref(m->txsel[i].us);
		mtx_unlock(m->tx_mtx);
	}

	/* helpers before their sockets: the helper destructor locks us->lock */
	for (unsigned i = 0; i < ICEA_MAX_COMP; i++) {
		mem_deref(m->uh[i]);
		mem_deref(m->sock[i]);
	}
	early_dtls_flush(m);
	mem_deref(m->sdpm);
	mem_deref(m->tx_mtx);
}


static void sess_destructor(void *data)
{
	struct icea_sess *s = data;
	struct le *le, *tmp;

	tmr_cancel(&s->tmr_gather);
	tmr_cancel(&s->tmr_bounce);
	tmr_cancel(&s->tmr_reoffer);
	tmr_cancel(&s->tmr_media);
	list_unlink(&s->le);

	/* the media wrappers belong to the call's streams, which may outlive
	 * us — cut them loose (2026-08 shim lesson: nothing guarantees the
	 * teardown order on every path) */
	LIST_FOREACH_SAFE(&s->medial, le, tmp) {
		struct icea_media *m = le->data;
		m->sess = NULL;
		m->cur  = mem_deref(m->cur);
		list_unlink(&m->le);
	}

	list_flush(&s->srv_lookups);
	list_flush(&s->serverl);
	mem_deref(s->sdp);
}


/* ── Servers ─────────────────────────────────────────────────────────────── */

struct srv_lookup {
	struct le le;
	struct icea_sess *sess;       /* borrowed parent                         */
	bool turn, tls;
	int proto;
	char host[256];
	uint16_t port;
	char *user, *pass;
	struct stun_dns *dnsq;        /* owned                                  */
	bool cached;                  /* answered from the address cache        */
};


static int ice_url_parse(const char *url, struct srv_lookup *lk);


/* ── Server address cache ────────────────────────────────────────────────── */

/* Every call resolved its STUN/TURN servers afresh (an SRV query, then
 * A/AAAA) and gathered only once all of them had answered: on a network
 * whose first nameserver is slow, an incoming call waited 1.5 s before it
 * could ring (2026-11-04).  The addresses are kept here for the process: a
 * call uses what is known at once, an entry older than SRVC_FRESH_MS is
 * looked up again in the background for the calls after it, and an entry
 * is used up to SRVC_MAX_AGE_MS while those lookups fail (servers seldom
 * move).  bsdk_ice_prewarm() fills it when an account registers, so even
 * the first call does not wait.  re_main only. */
enum {
	SRVC_FRESH_MS   = 5 * 60 * 1000,
	SRVC_MAX_AGE_MS = 24 * 60 * 60 * 1000,
};

struct srvc_entry {
	struct le le;
	char key[300];
	struct sa addr;
	uint64_t at;                  /* tmr_jiffies() of the answer; 0 none   */
	struct stun_dns *dnsq;        /* the last refresh (owned)               */
	bool busy;                    /* that refresh is under way              */
	bool turn;
	int proto, af;
	char host[256];
	uint16_t port;
};

static struct list g_srvc;

static void srvc_destructor(void *arg)
{
	struct srvc_entry *e = arg;

	list_unlink(&e->le);
	mem_deref(e->dnsq);
}

static void srvc_key(char *buf, size_t sz, const struct srv_lookup *lk,
		     int af)
{
	(void)re_snprintf(buf, sz, "%d|%d|%d|%d|%s|%u", lk->turn, lk->proto,
			  lk->tls, af, lk->host, lk->port);
}

static struct srvc_entry *srvc_find(const char *key)
{
	struct le *le;

	LIST_FOREACH(&g_srvc, le) {
		struct srvc_entry *e = le->data;

		if (!strcmp(e->key, key))
			return e;
	}

	return NULL;
}

/* An IP literal needs no lookup, and nothing to cache. */
static bool host_is_literal(const struct srv_lookup *lk)
{
	struct sa sa;

	return 0 == sa_set_str(&sa, lk->host, lk->port);
}

static void srvc_dns_h(int err, const struct sa *srv, void *arg)
{
	struct srvc_entry *e = arg;

	e->busy = false;
	if (!err && srv && sa_isset(srv, SA_ADDR)) {
		e->addr = *srv;
		e->at   = tmr_jiffies();
	}
}

/* Look the entry up again in the background (once at a time). */
static void srvc_refresh(struct srvc_entry *e, struct dnsc *dnsc)
{
	int err;

	if (e->busy || !dnsc)
		return;

	e->dnsq = mem_deref(e->dnsq);   /* the previous lookup, finished */
	e->busy = true;
	err = stun_server_discover(&e->dnsq, dnsc,
				   e->turn ? stun_usage_relay
					   : stun_usage_binding,
				   e->proto == IPPROTO_TCP ? stun_proto_tcp
							   : stun_proto_udp,
				   e->af, e->host, e->port, srvc_dns_h, e);
	if (err)
		e->busy = false;
}

static struct srvc_entry *srvc_entry_get(const struct srv_lookup *lk, int af)
{
	struct srvc_entry *e;
	char key[300];

	srvc_key(key, sizeof(key), lk, af);
	e = srvc_find(key);
	if (e)
		return e;

	e = mem_zalloc(sizeof(*e), srvc_destructor);
	if (!e)
		return NULL;

	str_ncpy(e->key, key, sizeof(e->key));
	str_ncpy(e->host, lk->host, sizeof(e->host));
	e->turn  = lk->turn;
	e->proto = lk->proto;
	e->af    = af;
	e->port  = lk->port;
	list_append(&g_srvc, &e->le, e);

	return e;
}

/* A usable cached address for this server, or NULL.  A stale one is still
 * used and refreshed behind the call. */
static const struct sa *srvc_use(const struct srv_lookup *lk, int af,
				 struct dnsc *dnsc)
{
	struct srvc_entry *e;
	char key[300];
	uint64_t age;

	srvc_key(key, sizeof(key), lk, af);
	e = srvc_find(key);
	if (!e || !e->at)
		return NULL;

	age = tmr_jiffies() - e->at;
	if (age > SRVC_MAX_AGE_MS)
		return NULL;
	if (age > SRVC_FRESH_MS)
		srvc_refresh(e, dnsc);

	return &e->addr;
}

/* A call's own lookup answered: keep the address for the next calls. */
static void srvc_store(const struct srv_lookup *lk, int af,
		       const struct sa *srv)
{
	struct srvc_entry *e;

	if (host_is_literal(lk))
		return;

	e = srvc_entry_get(lk, af);
	if (e) {
		e->addr = *srv;
		e->at   = tmr_jiffies();
	}
}

void bsdk_ice_prewarm(const struct medut_account *acct)
{
	struct bsdk_ice_server_snap snap;
	struct dnsc *dnsc = mdt_net_dnsc();
	int af = mdt_net_af();

	if (!dnsc || bsdk_ice_servers_for_account(acct, &snap))
		return;

	if (af != AF_INET && af != AF_INET6)
		af = AF_INET;

	for (uint32_t i = 0; i < snap.n; i++) {
		struct srv_lookup lk;
		struct srvc_entry *e;

		memset(&lk, 0, sizeof(lk));
		if (ice_url_parse(snap.v[i].url, &lk) || host_is_literal(&lk))
			continue;
		if (lk.proto != IPPROTO_UDP && !lk.turn)
			continue;           /* STUN over TCP/TLS: not gathered */

		e = srvc_entry_get(&lk, af);
		if (e && (!e->at || tmr_jiffies() - e->at > SRVC_FRESH_MS))
			srvc_refresh(e, dnsc);
	}

	bsdk_ice_server_snap_clear(&snap);
}


static void srv_lookup_destructor(void *arg)
{
	struct srv_lookup *lk = arg;

	list_unlink(&lk->le);
	mem_deref(lk->dnsq);
	mem_deref(lk->user);
	mem_deref(lk->pass);
}


/* "stun:host[:port]", "stuns:…", "turn:host[:port][?transport=udp|tcp]",
 * "turns:…" (RFC 7064 / RFC 7065); IPv6 hosts in brackets.  Returns EINVAL
 * for anything else. */
static int ice_url_parse(const char *url, struct srv_lookup *lk)
{
	const char *p, *q, *hend;
	size_t hlen;

	if (!url || !lk)
		return EINVAL;

	if (!strncasecmp(url, "stuns:", 6))      { lk->tls = true;  lk->turn = false; p = url + 6; }
	else if (!strncasecmp(url, "stun:", 5))  { lk->tls = false; lk->turn = false; p = url + 5; }
	else if (!strncasecmp(url, "turns:", 6)) { lk->tls = true;  lk->turn = true;  p = url + 6; }
	else if (!strncasecmp(url, "turn:", 5))  { lk->tls = false; lk->turn = true;  p = url + 5; }
	else
		return EINVAL;

	if (!strncmp(p, "//", 2))
		p += 2;

	lk->proto = lk->tls ? IPPROTO_TCP : IPPROTO_UDP;
	lk->port  = lk->tls ? 5349 : 3478;

	q = strchr(p, '?');
	if (q) {
		const char *t = strstr(q + 1, "transport=");
		if (t) {
			if (!strncasecmp(t + 10, "tcp", 3))
				lk->proto = IPPROTO_TCP;
			else if (!strncasecmp(t + 10, "udp", 3))
				lk->proto = IPPROTO_UDP;
			else
				return EINVAL;
		}
	}
	else {
		q = p + strlen(p);
	}

	if (*p == '[') {
		hend = memchr(p, ']', (size_t)(q - p));
		if (!hend)
			return EINVAL;
		p++;
		hlen = (size_t)(hend - p);
		hend++;
	}
	else {
		hend = memchr(p, ':', (size_t)(q - p));
		if (!hend)
			hend = q;
		hlen = (size_t)(hend - p);
	}
	if (!hlen || hlen >= sizeof(lk->host))
		return EINVAL;
	memcpy(lk->host, p, hlen);
	lk->host[hlen] = '\0';

	if (hend < q && *hend == ':') {
		unsigned long v = strtoul(hend + 1, NULL, 10);
		if (!v || v > 65535)
			return EINVAL;
		lk->port = (uint16_t)v;
	}
	return 0;
}


static void srv_dns_h(int err, const struct sa *srv, void *arg)
{
	struct srv_lookup *lk = arg;
	struct icea_sess *s = lk->sess;
	struct icea_server *server = NULL;

	if (err || !srv || !sa_isset(srv, SA_ADDR)) {
		MDT_WARN("Medut/ice: %s server %s could not be resolved (%m)"
			" — skipped\n", lk->turn ? "TURN" : "STUN", lk->host,
			err);
	}
	else if (lk->proto != IPPROTO_UDP && !lk->turn) {
		if (!s->srv_tcp_warned) {
			s->srv_tcp_warned = true;
			MDT_WARN("Medut/ice: STUN over TCP/TLS (%s) is not used"
				" for gathering — skipped\n", lk->host);
		}
	}
	else if (0 == icea_server_alloc(&server, lk->turn, lk->proto, lk->tls,
					srv, lk->host, lk->user, lk->pass)) {
		list_append(&s->serverl, &server->le, server);
		MDT_INFO("Medut/ice: %s server %J (%s)%s\n",
		     lk->turn ? "TURN" : "STUN", srv, lk->host,
		     lk->cached ? " [cached]" : "");
		if (!lk->cached)
			srvc_store(lk, s->af, srv);
	}

	/* stun_server_discover() answers an IP literal from inside the call,
	 * before the lookup is even on the list: the pending count was
	 * pre-charged by sess_servers_begin(), so this is always balanced. */
	if (s->srv_pending)
		s->srv_pending--;
	if (!s->srv_pending)
		sess_start_gathering(s);
}


/* (Re)read the server list for this call and resolve every entry.  Returns
 * the number of lookups still pending; 0 means serverl is final now. */
static unsigned sess_servers_begin(struct icea_sess *s)
{
	struct bsdk_ice_server_snap snap;
	struct le *le;
	unsigned started = 0;

	list_flush(&s->srv_lookups);
	list_flush(&s->serverl);
	s->servers_ready = false;
	s->srv_pending   = 0;

	if (bsdk_ice_servers_for_call((const struct mdt_call *)s->call, &snap))
		return 0;

	s->conf.policy = snap.policy == MEDUT_ICE_TRANSPORT_RELAY
		       ? ICEA_TRANSPORT_RELAY : ICEA_TRANSPORT_ALL;

	/* Pre-charge: a numeric host answers synchronously below. */
	s->srv_pending = snap.n + 1;

	for (uint32_t i = 0; i < snap.n; i++) {
		struct srv_lookup *lk = mem_zalloc(sizeof(*lk),
						   srv_lookup_destructor);
		int err;

		if (!lk)
			break;
		lk->sess = s;
		if (ice_url_parse(snap.v[i].url, lk)) {
			MDT_WARN("Medut/ice: ICE server URL '%s' not understood"
				" — skipped\n", snap.v[i].url);
			mem_deref(lk);
			continue;
		}
		if (snap.v[i].user) (void)str_dup(&lk->user, snap.v[i].user);
		if (snap.v[i].pass) (void)str_dup(&lk->pass, snap.v[i].pass);
		list_append(&s->srv_lookups, &lk->le, lk);

		if (!s->dnsc) {
			struct sa addr;
			if (0 == sa_set_str(&addr, lk->host, lk->port))
				srv_dns_h(0, &addr, lk);
			else
				srv_dns_h(ENOENT, NULL, lk);
			continue;
		}

		{
			const struct sa *known = srvc_use(lk, s->af, s->dnsc);

			if (known) {
				lk->cached = true;
				srv_dns_h(0, known, lk);
				continue;
			}
		}

		err = stun_server_discover(&lk->dnsq, s->dnsc,
					   lk->turn ? stun_usage_relay
						    : stun_usage_binding,
					   lk->proto == IPPROTO_TCP
						? stun_proto_tcp : stun_proto_udp,
					   s->af, lk->host, lk->port,
					   srv_dns_h, lk);
		if (err) {
			MDT_WARN("Medut/ice: lookup of %s failed (%m)\n",
				lk->host, err);
			if (s->srv_pending)
				s->srv_pending--;
			continue;
		}
		started++;
	}

	/* Entries whose URL was rejected never called back: settle them. */
	s->srv_pending -= 1u + (snap.n - (uint32_t)list_count(&s->srv_lookups));
	bsdk_ice_server_snap_clear(&snap);

	(void)le; (void)started;
	return s->srv_pending;
}


static void conf_from_sdk(struct icea_conf *c)
{
	static const struct icea_conf def = ICEA_CONF_DEFAULT;

	*c = def;
	c->debug   = g_bsdk.cfg.log_level >= 3;
	c->debug_h = sdk_debug_h;
	c->pin_fd  = bsdk_net_bind_socket;
	c->pin_bind_any = bsdk_net_pin_bind_any();
	/* turns: gets the same trust anchors as SIP over TLS — core.c has
	 * already fallen back to the platform bundle when the app named
	 * none — and the same opt-out.  Borrowed: both outlive the call. */
	c->tls_ca_file       = g_bsdk.cfg.ca_cert_path;
	c->tls_verify_server = g_bsdk.cfg.verify_server;
	/* transport policy and server arrays arrive with the PR4 config */
}


static int icea_sessh(struct mdt_mnat_sess **sessp, const struct mdt_mnat *mdt_mnat,
		      struct dnsc *dnsc, int af, const struct mdt_stun_uri *srv,
		      const char *user, const char *pass,
		      struct sdp_session *sdp, bool offerer,
		      mdt_mnat_estab_h *estabh, void *arg)
{
	struct icea_sess *s;
	int err = 0;
	(void)mdt_mnat;

	if (!sessp || !sdp || !estabh)
		return EINVAL;

	s = mem_zalloc(sizeof(*s), sess_destructor);
	if (!s)
		return ENOMEM;

	tmr_init(&s->tmr_gather);
	tmr_init(&s->tmr_bounce);
	tmr_init(&s->tmr_reoffer);
	tmr_init(&s->tmr_media);
	list_init(&s->medial);
	list_init(&s->serverl);

	s->call    = arg;
	s->estabh  = estabh;
	s->sdp     = mem_ref(sdp);
	s->dnsc    = dnsc;
	s->af      = af;
	s->offerer = offerer;
	conf_from_sdk(&s->conf);
	sess_new_credentials(s);

	/* The account's one NAT-server slot is superseded by the account's list
	 * (account > global > the legacy fields it was filled from) */
	(void)srv; (void)user; (void)pass;
	list_init(&s->srv_lookups);

	/* session-level credentials go out with the very first SDP */
	err  = sdp_session_set_lattr(sdp, true, ice_attr_ufrag, "%s", s->lufrag);
	err |= sdp_session_set_lattr(sdp, true, ice_attr_pwd, "%s", s->lpwd);
	if (err)
		goto out;

	list_append(&g_sessl, &s->le, s);
	if (sess_servers_begin(s) == 0) {
		/* nothing left to resolve — but never gather from inside
		 * sessh: the call has not attached the streams yet */
		s->bounce_gather = true;
		tmr_start(&s->tmr_bounce, 0, bounce_h, s);
	}

	/* A bound on every gather (the empty-medial hang: an INVITE that
	 * never left).  Zero = wait for the agent's own conclusion. */
	if (g_bsdk.cfg.ice_gathering_timeout_ms)
		tmr_start(&s->tmr_gather, g_bsdk.cfg.ice_gathering_timeout_ms,
			  gather_deadline_h, s);

 out:
	if (err)
		mem_deref(s);
	else
		*sessp = (struct mdt_mnat_sess *)s;
	return err;
}


static int icea_mediah(struct mdt_mnat_media **mp, struct mdt_mnat_sess *sess,
		       struct udp_sock *sock1, struct udp_sock *sock2,
		       struct sdp_media *sdpm, mdt_mnat_connected_h *connh,
		       void *arg)
{
	struct icea_sess *s = (struct icea_sess *)sess;
	struct icea_media *m;
	const struct sa *laddr;
	int err;

	if (!mp || !s || !sock1 || !sdpm)
		return EINVAL;

	m = mem_zalloc(sizeof(*m), media_destructor);
	if (!m)
		return ENOMEM;

	m->sess    = s;
	m->sdpm    = mem_ref(sdpm);
	m->sock[0] = mem_ref(sock1);
	m->sock[1] = sock2 ? mem_ref(sock2) : NULL;
	m->ncomp   = sock2 ? 2 : 1;
	m->connh   = connh;
	m->arg     = arg;

	err = mutex_alloc(&m->tx_mtx);
	if (err)
		goto out;

	for (unsigned i = 0; i < m->ncomp; i++) {
		m->hook[i].m = m;
		m->hook[i].compid = i + 1;
		err = udp_register_helper(&m->uh[i], m->sock[i], ICEA_LAYER_ICE,
					  stream_send_h, stream_recv_h,
					  &m->hook[i]);
		if (err)
			goto out;
	}

	/* what the peer is told before gathering says otherwise: the
	 * session address (a stream's own laddr is 0.0.0.0:port until ICE
	 * picks one — the re-offer rule compares against this) */
	laddr = sdp_media_laddr(sdpm);
	if (!laddr || !sa_isset(laddr, SA_ADDR))
		laddr = sdp_session_laddr(s->sdp);
	if (laddr)
		m->signalled = *laddr;

	list_append(&s->medial, &m->le, m);

	err = gen_new(m, NULL);
	if (err)
		goto out;

	/* Host candidates only so far, so this is also the first honest
	 * baseline for `signalled`: what the peer would be told if the offer
	 * went out right now. */
	media_write_sdp(s, m);

	if (s->servers_ready)
		(void)media_start_gather(m);

 out:
	if (err)
		mem_deref(m);
	else
		*mp = (struct mdt_mnat_media *)m;
	return err;
}


static int icea_updateh(struct mdt_mnat_sess *sess)
{
	struct icea_sess *s = (struct icea_sess *)sess;
	struct le *le;
	bool any_changed = false, answer_to_restart = false;
	int err = 0;

	if (!s)
		return EINVAL;

	/* The call runs this from inside estabh while building OUR offer, with
	 * the peer's previous answer still in the SDP.  Reading it would pair
	 * new credentials with old ones (2026-09-02).  Re-assert the vpeer
	 * and do nothing else.
	 *
	 * call_modify() does the same from outside estabh: it sends the offer
	 * and then applies the SDP, so a restart offer re-sent by netmon (the
	 * first one stranded on a dead connection, or a handover's re-offer)
	 * ran this with the old answer, found nothing changed and cleared
	 * await_answer.  The real answer, with the peer's new credentials,
	 * then read as the PEER restarting: our side switched to CONTROLLED
	 * against an answerer that is CONTROLLED too, nobody nominated, and
	 * the peer stopped taking our audio a few seconds later (2026-10-31,
	 * 4 of 11 network down/up runs).  Our offer still unanswered is the
	 * same case. */
	if (s->await_answer &&
	    (s->in_estab ||
	     mdt_call_sdp_neg_state((const struct mdt_call *)s->call) ==
	     SDP_NEG_LOCAL_OFFER)) {
		LIST_FOREACH(&s->medial, le) {
			struct icea_media *m = le->data;
			if (m->connh_fired && !m->held && !m->plain)
				fire_connh(m);
		}
		return 0;
	}

	/* Incoming and being asked to update: the call is building our answer
	 * (call_answer() -> call_apply_sdp()).  Whatever runs after this call
	 * stack may start media, and from here on the caller can answer our
	 * checks, so an unanswered one counts again. */
	if (call_is_incoming(s)) {
		s->answered = true;
		LIST_FOREACH(&s->medial, le) {
			struct icea_media *m = le->data;
			icea_gen_set_early(m->cur, false);
		}
	}

	LIST_FOREACH(&s->medial, le) {
		struct icea_media *m = le->data;
		bool changed = false;

		if (!m->cur || !mdt_sdp_media_has_media(m->sdpm))
			continue;

		err |= icea_sdp_read_remote(m->cur, s->sdp, m->sdpm, &changed);
		any_changed |= changed;

		if (!icea_sdp_peer_has_ice(m->cur)) {
			/* RFC 8445 §5.1: no ICE on the far side.  baresip's
			 * ice module left the stream waiting for ever here;
			 * we start plain media on the signalled address. */
			if (!m->plain)
				MDT_INFO("Medut/ice: '%s': peer offers no ICE —"
				     " plain RTP to the signalled address\n",
				     sdp_media_name(m->sdpm));
			fire_connh_plain(m);
			continue;
		}
		if (!icea_sdp_peer_supports_ice(m->cur, m->sdpm)) {
			MDT_WARN("Medut/ice: '%s': ICE mismatch — using the"
				" signalled address\n", sdp_media_name(m->sdpm));
			fire_connh_plain(m);
			media_write_sdp(s, m);
			continue;
		}
	}

	if (s->await_answer) {
		/* RFC 8445 §9: the peer re-mints credentials in its answer to
		 * our restart.  Not a peer-initiated restart (2026-09-02:
		 * three re-INVITEs in a second reading it as one). */
		s->await_answer = false;
		answer_to_restart = true;
	}

	if (any_changed && !answer_to_restart) {
		/* A credential change is the only peer-restart signal —
		 * a=connection:new is not (2026-08-31, reverted within the
		 * hour: a storm).  Only worth a restart of our own while the
		 * media is not up; with consent freshness this cap is a
		 * backstop. */
		if (sess_awaiting_secure(s)) {
			if (s->restarting || s->bounce_restart) {
				MDT_INFO("Medut/ice: peer restarted ICE; ours is"
				     " already under way\n");
			}
			else if (s->rrestarts < ICEA_MAX_REMOTE_RESTARTS) {
				s->rrestarts++;
				MDT_INFO("Medut/ice: peer restarted ICE (%u/%u) —"
				     " restarting ours\n", s->rrestarts,
				     ICEA_MAX_REMOTE_RESTARTS);
				s->bounce_restart = true;
				tmr_start(&s->tmr_bounce, 0, bounce_h, s);
			}
			else {
				MDT_WARN("Medut/ice: peer has restarted ICE %u"
					" times — not answering again\n",
					s->rrestarts);
			}
		}
		else {
			MDT_INFO("Medut/ice: peer changed its ICE credentials"
			     " while media is up — checks continue against"
			     " the new ones\n");
			/* The peer offered the restart, so it has taken the
			 * controlling role (the same convention as our own
			 * restart in bsdk_ice_restart); meet it as controlled
			 * rather than through a role conflict. */
			s->offerer = false;
			LIST_FOREACH(&s->medial, le) {
				struct icea_media *m = le->data;
				if (m->cur && !m->plain &&
				    m->cur->role == ICE_ROLE_CONTROLLING) {
					m->cur->role = ICE_ROLE_CONTROLLED;
					m->cur->role_switch_pending = true;
				}
			}
		}
	}

	LIST_FOREACH(&s->medial, le) {
		struct icea_media *m = le->data;

		if (!m->cur || m->plain)
			continue;

		media_maybe_start_checks(m);

		/* refresh what the SDP carries (laddr, candidates) */
		media_write_sdp(s, m);

		/* stream_update() has just reset tx.raddr to the signalled
		 * address; put the virtual peer back (the 172.16.11.52
		 * incident: a call aimed at an RFC 1918 address for good) */
		if (m->connh_fired && !m->held)
			fire_connh(m);

		/* held during ringing: deliver once the answer is out.  The
		 * bounce is what makes this safe while we are still inside
		 * call_answer(): it runs after the 200 has been sent. */
		if (m->held && answer_is_out(s)) {
			s->bounce_connh = true;
			tmr_start(&s->tmr_bounce, 0, bounce_h, s);
		}
	}

	arm_media_watchdog(s);

	return err;
}


static void icea_attrh(struct mdt_mnat_media *mm, const char *name,
		       const char *value)
{
	struct icea_media *m = (struct icea_media *)mm;
	struct ice_cand_attr attr;

	/* Only baresip's WebRTC peerconn.c called this; SIP calls go through
	 * updateh.  Kept for completeness. */
	if (!m || !m->cur || !name)
		return;

	if (0 == str_casecmp(name, ice_attr_cand) && value) {
		if (0 == icea_cand_attr_decode(&attr, value))
			(void)icea_cand_add_remote(m->cur, &attr);
	}
	else if (0 == str_casecmp(name, ice_attr_ufrag) && value) {
		m->cur->rufrag = mem_deref(m->cur->rufrag);
		(void)str_dup(&m->cur->rufrag, value);
	}
	else if (0 == str_casecmp(name, ice_attr_pwd) && value) {
		m->cur->rpwd = mem_deref(m->cur->rpwd);
		(void)str_dup(&m->cur->rpwd, value);
	}

	m->cur->remote_ready = m->cur->rufrag && m->cur->rpwd &&
			       !list_isempty(&m->cur->rcandl);
	media_maybe_start_checks(m);
}


static struct mdt_mnat mdt_mnat_ice = {
	.id             = "ice",
	.ftag           = "+sip.ice",
	.wait_connected = true,
	.sessh          = icea_sessh,
	.mediah         = icea_mediah,
	.updateh        = icea_updateh,
	.attrh          = icea_attrh,
};


/* ── SDK seams ───────────────────────────────────────────────────────────── */

int bsdk_ice_restart(void *call, const struct sa *laddr)
{
	struct icea_sess *s = sess_find(call);
	struct le *le;
	uint32_t deadline;
	int err = 0;

	if (!s || list_isempty(&s->medial))
		return ENOENT;
	if (s->restarting)
		return EALREADY;

	sess_new_credentials(s);

	/* The restart offer is ours, so the new generation is controlling.
	 * RFC 8445 §6.1.1 lets the peer re-determine roles on a restart and
	 * both libwebrtc and Asterisk do (offerer = controlling); keeping the
	 * answerer's CONTROLLED role put every inbound call's handover through
	 * a role conflict with Asterisk, also CONTROLLED as the answerer, and
	 * the conflict is a coin toss that sometimes left the generation
	 * without a nominated pair (2026-10-11). */
	s->offerer = true;

	if (laddr && sa_isset(laddr, SA_ADDR))
		sdp_session_set_laddr(s->sdp, laddr);

	LIST_FOREACH(&s->medial, le) {
		struct icea_media *m = le->data;
		struct sa local;

		/* PR1: the previous generation goes at once; PR3 keeps it
		 * carrying media until the new one is nominated */
		err = gen_new(m, laddr);
		if (err) {
			MDT_WARN("Medut/ice: restart: '%s' failed (%m)\n",
				sdp_media_name(m->sdpm), err);
			continue;
		}

		/* stale candidates out; the new interface with the socket's
		 * port in, so a gather that never reports still offers a
		 * working address (degraded to plain RTP by the peer) */
		icea_sdp_clear_local(m->sdpm);
		if (laddr && sa_isset(laddr, SA_ADDR) &&
		    !udp_local_get(m->sock[0], &local)) {
			struct sa media = *laddr;
			sa_set_port(&media, sa_port(&local));
			sdp_media_set_laddr(m->sdpm, &media);
			m->signalled = media;
		}
		m->held = false;

		for (unsigned i = 0; i < m->ncomp; i++)
			publish_txsel(m, i + 1);
	}

	err = sdp_session_set_lattr(s->sdp, true, ice_attr_ufrag, "%s", s->lufrag);
	err |= sdp_session_set_lattr(s->sdp, true, ice_attr_pwd, "%s", s->lpwd);

	s->released     = false;
	s->restarting   = true;
	s->reoffered    = false;
	s->await_answer = true;
	s->reoffer_due  = 0;
	tmr_cancel(&s->tmr_reoffer);

	/* Off this call stack: a host-only gather concludes at once, and the
	 * re-INVITE must follow from the estab handler, not from inside the
	 * netmon timer that asked for the restart.  The server list is read
	 * again first — credentials may have been refreshed since the call
	 * started — and a lookup still pending starts the gather itself when
	 * it lands; the deadline below bounds the wait. */
	if (sess_servers_begin(s) == 0) {
		s->bounce_gather = true;
		tmr_start(&s->tmr_bounce, 0, bounce_h, s);
	}

	deadline = g_bsdk.cfg.ice_gathering_timeout_ms
		 ? g_bsdk.cfg.ice_gathering_timeout_ms
		 : BSDK_ICE_RESTART_DEADLINE_MS;
	tmr_start(&s->tmr_gather, deadline, gather_deadline_h, s);

	if (laddr && sa_isset(laddr, SA_ADDR))
		MDT_INFO("Medut/ice: restarting ICE on %j — new credentials,"
		     " re-gathering, re-INVITE within %u ms\n", laddr, deadline);
	else
		MDT_INFO("Medut/ice: restarting ICE — new credentials,"
		     " re-gathering, re-INVITE within %u ms\n", deadline);

	return err;
}


bool bsdk_ice_call_active(void *call)
{
	struct icea_sess *s = sess_find(call);
	struct le *le;

	if (!s || list_isempty(&s->medial))
		return false;

	LIST_FOREACH(&s->medial, le) {
		const struct icea_media *m = le->data;
		if (m->cur && !m->plain)
			return true;
	}
	return false;
}


int bsdk_ice_call_state(void *call)
{
	struct icea_sess *s = sess_find(call);

	return s ? (int)sess_state(s) : (int)ICEA_STATE_NEW;
}


int bsdk_ice_call_role(void *call)
{
	struct icea_sess *s = sess_find(call);
	struct le *le;

	if (!s)
		return -1;

	LIST_FOREACH(&s->medial, le) {
		const struct icea_media *m = le->data;
		if (m->cur && !m->plain)
			return m->cur->role == ICE_ROLE_CONTROLLING ? 1 : 0;
	}
	return -1;
}


bool bsdk_ice_call_selected(void *call, struct sa *local, struct sa *remote,
			    int *ltype, int *rtype, uint32_t *rtt_ms,
			    uint32_t *generation)
{
	struct icea_sess *s = sess_find(call);
	const struct icea_media *m;
	const struct icea_pair *p;

	if (!s || list_isempty(&s->medial))
		return false;
	m = s->medial.head->data;
	if (!m->cur || !m->cur->selected[0])
		return false;
	p = m->cur->selected[0];

	if (local)      *local  = p->lc->addr;
	if (remote)     *remote = p->rc->addr;
	if (ltype)      *ltype  = p->lc->type;
	if (rtype)      *rtype  = p->rc->type;
	if (rtt_ms)     *rtt_ms = p->rtt_ms;
	if (generation) *generation = m->cur->seq;
	return true;
}


bool bsdk_ice_call_laddr(void *call, struct sa *base)
{
	struct icea_sess *s = sess_find(call);
	const struct icea_media *m;
	const struct icea_pair *p;

	if (!s || !base || list_isempty(&s->medial))
		return false;
	m = s->medial.head->data;
	if (!m->cur || !m->cur->selected[0])
		return false;

	p = m->cur->selected[0];
	/* The base of a srflx/prflx candidate is the host candidate it was
	 * discovered through — the address the packets actually leave from. */
	*base = p->lc->base ? p->lc->base->addr : p->lc->addr;
	return sa_isset(base, SA_ADDR);
}


bool bsdk_ice_setup_pending(void *call)
{
	struct icea_sess *s = sess_find(call);
	struct le *le;

	if (!s)
		return false;

	LIST_FOREACH(&s->medial, le) {
		const struct icea_media *m = le->data;

		if (!m->cur || m->plain)
			continue;
		if (m->cur->state < ICEA_STATE_CONNECTED)
			return true;
	}
	return false;
}


void bsdk_ice_network_changed(void)
{
	struct le *le;

	LIST_FOREACH(&g_sessl, le) {
		struct icea_sess *s = le->data;
		struct le *mle;

		if (!s->servers_ready || list_isempty(&s->serverl))
			continue;

		/* Re-run server-reflexive gathering on the ports we already
		 * have.  The sockets are wildcard-bound and follow the new
		 * default route by themselves, so nothing needs re-creating —
		 * but the NAT mapping behind them is usually gone, and the
		 * candidate we would otherwise re-offer is the old one.
		 *
		 * Per-interface sockets, and with them gathering on an
		 * interface that is not carrying the signalling, are a
		 * separate change; this is what can be refreshed without
		 * new credentials or a new generation. */
		LIST_FOREACH(&s->medial, mle) {
			struct icea_media *m = mle->data;
			struct le *ple;

			if (!m->cur || m->plain)
				continue;

			LIST_FOREACH(&m->cur->portl, ple) {
				struct icea_port *port = ple->data;
				port->gathered = false;
			}
			m->cur->gathered = false;
			(void)media_start_gather(m);
		}

		MDT_INFO("Medut/ice: network changed — re-gathering reflexive"
		     " candidates\n");
	}
}


int bsdk_ice_module_init(void)
{
	if (mdt_mnat_ice.le.list)
		return 0;             /* re-init after shutdown: already there */

	mdt_mnat_register(mdt_mnatl(), &mdt_mnat_ice);
	return 0;
}


void bsdk_ice_module_close(void)
{
	/* Before the DNS client the refreshes use goes (mdt_stack_close). */
	list_flush(&g_srvc);

	if (!mdt_mnat_ice.le.list)
		return;

	mdt_mnat_unregister(&mdt_mnat_ice);
	memset(&mdt_mnat_ice.le, 0, sizeof(mdt_mnat_ice.le));
}
