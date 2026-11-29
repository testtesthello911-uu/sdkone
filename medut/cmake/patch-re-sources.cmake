# patch-re-sources.cmake
# Apply Medut's libre patches at build time.
# Usage: cmake -DSOURCE_DIR=path/to/re -P patch-re-sources.cmake
#
# third_party/re is fetched by scripts/fetch-third-party.sh at a pinned
# revision and is gitignored — not a submodule — so an in-place patch cannot
# leak into upstream history (the hazard fix-msvc-re.cmake retired over).
# Each patch is idempotent — it is skipped when its replacement text is
# already in the file — and fails loudly when a libre bump moves the text it
# splices at, in the spirit of the configure-time prototype guard in
# CMakeLists.txt.  Every replacement carries an "Medut-patched" comment so
# a patched tree is recognisable by eye and by grep.
#
# Why patches instead of GNU ld's --wrap (which used to carry two of these
# fixes on Linux/Android): Apple's linker has no --wrap, so iOS builds
# silently shipped without them.  The rename patches below are the
# compile-time equivalent — libre's definition moves to __real_*, Medut's
# src/api/ws_path.c owns the public name, and every call site resolves to it at
# link time on every platform.  No linker flags, and dist/ archives no longer
# require consumers to pass any.

if(NOT DEFINED SOURCE_DIR)
  message(FATAL_ERROR "SOURCE_DIR must be defined")
endif()

# Splice NEW in place of OLD in FILE, or verify it already happened.
# OLD must match byte-for-byte (tabs included); NEW should carry an
# "Medut-patched" comment so the change is findable in the tree.
#
# Idempotency is decided per hunk, not per file: NEW itself is the marker.
# It used to be "the file contains 'Medut-patched' anywhere", which is one
# bit per file — the first hunk applied to ice/candpair.c would have made the
# second report itself as already done and silently ship unapplied.
function(medut_patch FILE OLD NEW WHAT)
  if(NOT EXISTS "${FILE}")
    message(FATAL_ERROR "patch-re-sources: ${FILE} does not exist (${WHAT})")
  endif()
  file(READ "${FILE}" _content)

  string(FIND "${_content}" "${NEW}" _applied)
  if(NOT _applied EQUAL -1)
    message(STATUS "patch-re-sources: ${FILE} already patched (${WHAT})")
    return()
  endif()

  string(FIND "${_content}" "${OLD}" _anchor)
  if(_anchor EQUAL -1)
    message(FATAL_ERROR
      "patch-re-sources: anchor not found in ${FILE} for: ${WHAT}\n"
      "The pinned libre revision has moved the code this patch splices at. "
      "Re-derive the patch against the new revision before building — "
      "shipping without it silently reintroduces the bug it fixes.")
  endif()

  string(REPLACE "${OLD}" "${NEW}" _content "${_content}")
  file(WRITE "${FILE}" "${_content}")
  message(STATUS "patch-re-sources: patched ${FILE} (${WHAT})")
endfunction()

# ---------------------------------------------------------------------------
# 1. sipsess/reply.c — hanging up an answered incoming call must send the BYE
#
# A UAS that rang before answering holds two reply records with the same
# INVITE CSeq (the 1xx's and the 2xx's), and cmp_handler matches on the CSeq
# alone.  list_apply() stops at the first hit, so the ACK freed exactly one;
# the survivor made the session destructor's termwait() defer the BYE to the
# record's 64*T1 (32 s) retransmit timeout.  Hanging up an answered incoming
# call reported success with nothing on the wire, and the caller's eventual
# BYE was answered 481.  Drain every record the ACK matches — that is the
# intended semantic anyway: these records exist to retransmit the response
# until the ACK arrives.  A plain bug fix, upstreamable as-is.
# ---------------------------------------------------------------------------
medut_patch("${SOURCE_DIR}/src/sipsess/reply.c"
[=[
int sipsess_reply_ack(struct sipsess *sess, const struct sip_msg *msg)
{
	struct sipsess_reply *reply;

	reply = list_ledata(list_apply(&sess->replyl, false, cmp_handler,
				       (void *)msg));
	if (!reply)
		return ENOENT;

	mem_deref(reply);

	return 0;
}
]=]
[=[
int sipsess_reply_ack(struct sipsess *sess, const struct sip_msg *msg)
{
	/* Medut-patched: drain every reply record this ACK matches.
	 *
	 * A UAS that sent a 1xx and the 2xx holds two records with the same
	 * INVITE CSeq, and cmp_handler matches on the CSeq alone; freeing
	 * only the first left the other alive for the life of the call, and
	 * the session destructor's termwait() then deferred the BYE to that
	 * record's 64*T1 (32 s) timeout — an answered incoming call's hangup
	 * reported success with nothing on the wire.  The records exist to
	 * retransmit the response until the ACK arrives, so the ACK is what
	 * retires them — all of them.  The bound is paranoia: a runaway loop
	 * here would hang the re thread and all of SIP with it. */
	struct sipsess_reply *reply;
	unsigned n = 0;

	while (NULL != (reply = list_ledata(
				list_apply(&sess->replyl, false, cmp_handler,
					   (void *)msg)))) {
		mem_deref(reply);
		if (++n >= 16)
			break;
	}

	return n ? 0 : ENOENT;
}
]=]
"BYE after answered incoming call: ACK drains all matching reply records")

# ---------------------------------------------------------------------------
# 2. sip/dialog.c — route accessor rename behind RE_SIP_DIALOG_ROUTE_OVERRIDE
#
# Every in-dialog request (BYE, re-INVITE, ACK, INFO, PRACK, UPDATE) fetches
# its destination through sip_dialog_route().  When the PBX sends no
# Record-Route, libre falls back to the peer's Contact — behind a reverse
# proxy that names the server's own internal address, so the request dies in
# DNS after being reported sent (RFC 7118 B.2 says a WebSocket client's
# requests belong on the flow the registration established).  Medut decides
# the route in bsdk_ws_route_override() (src/api/ws_path.c); this rename lets it
# own the public accessor.
# ---------------------------------------------------------------------------
medut_patch("${SOURCE_DIR}/src/sip/dialog.c"
[=[
const struct uri *sip_dialog_route(const struct sip_dialog *dlg)
{
	return dlg ? &dlg->route : NULL;
}
]=]
[=[
#ifdef RE_SIP_DIALOG_ROUTE_OVERRIDE
/* Medut-patched: the SDK owns the public accessor so in-dialog WebSocket
 * requests can be routed over the registration flow (RFC 7118 B.2); see
 * Medut's src/ws_path.c.  Same compile-time rename websock.c carries for
 * RE_WEBSOCK_CONNECT_OVERRIDE — call sites keep the public name and resolve
 * to the SDK's definition at link time; no linker tricks involved. */
const struct uri *__real_sip_dialog_route(const struct sip_dialog *dlg)
#else
const struct uri *sip_dialog_route(const struct sip_dialog *dlg)
#endif
{
	return dlg ? &dlg->route : NULL;
}
]=]
"in-dialog route accessor rename (RFC 7118 B.2 routing hook)")

# ---------------------------------------------------------------------------
# 3. websock/websock.c — connect rename behind RE_WEBSOCK_CONNECT_OVERRIDE
#
# The hook ws_path.c and the MSVC/Apple builds have referenced all along
# (fix-msvc-re.cmake documents it) but which never actually existed in the
# pinned libre — Apple builds could not even link.  Medut's wrapper pins
# the connect URI to the configured server and injects Origin/extra headers
# and the keepalive override.
# ---------------------------------------------------------------------------
medut_patch("${SOURCE_DIR}/src/websock/websock.c"
[=[
int websock_connect(struct websock_conn **connp, struct websock *sock,
		    struct http_cli *cli, const char *uri, unsigned kaint,
		    websock_estab_h *estabh, websock_recv_h *recvh,
		    websock_close_h *closeh, void *arg, const char *fmt, ...)
]=]
[=[
#ifdef RE_WEBSOCK_CONNECT_OVERRIDE
/* Medut-patched: the SDK owns the public name so it can pin the connect
 * URI to the configured server and inject the Origin/extra headers; see
 * Medut's src/ws_path.c. */
int __real_websock_connect(struct websock_conn **connp, struct websock *sock,
		    struct http_cli *cli, const char *uri, unsigned kaint,
		    websock_estab_h *estabh, websock_recv_h *recvh,
		    websock_close_h *closeh, void *arg, const char *fmt, ...)
#else
int websock_connect(struct websock_conn **connp, struct websock *sock,
		    struct http_cli *cli, const char *uri, unsigned kaint,
		    websock_estab_h *estabh, websock_recv_h *recvh,
		    websock_close_h *closeh, void *arg, const char *fmt, ...)
#endif
]=]
"websock_connect rename (WS URI pinning hook)")


# ---------------------------------------------------------------------------
# N. sipreg/reg.c — a WebSocket registration's Contact must not carry the local
#    address (RFC 7118 s5.2.1)
#
# The registrar keys an AOR binding on the Contact URI.  With the local IP in
# it, a device that moves between Wi-Fi and cellular registers a *new* binding
# instead of replacing its own, and the abandoned one — a WebSocket that no
# longer exists — stays in the AOR until it expires.  Inbound calls are then
# delivered to a dead contact on the way to the live one.  Measured on-device
# (2026-08-31): "[2 bindings]" for the whole session, and 6.2 s from INVITE to
# alerting on that extension against 0.33 s on a single-binding one.
#
# The fix is the host RFC 7118 prescribes: a stable per-instance name in the
# ".invalid" domain, taken from the instance-id the stack already advertises
# in the contact params (src/sip/sip_stack.c).  The full rationale is in the hunk.
# ---------------------------------------------------------------------------
medut_patch("${SOURCE_DIR}/src/sipreg/reg.c"
[=[
static int send_handler(enum sip_transp tp, struct sa *src,
			const struct sa *dst, struct mbuf *mb,
			struct mbuf **contp, void *arg)
{
	struct sipreg *reg = arg;
	int err;

	(void)contp;
	(void)dst;

	reg->tp = tp;
	if (reg->srcport && tp != SIP_TRANSP_UDP)
		sa_set_port(src, reg->srcport);

	reg->laddr = *src;
	err = mbuf_printf(mb, "Contact: <sip:%s@%J%s%s%s>;expires=%u%s%s",
			  reg->cuser, &reg->laddr, sip_transp_param(reg->tp),
			  reg->cparams ? ";" : "",
			  reg->cparams ? reg->cparams : "",
			  reg->expires,
			  reg->params ? ";" : "",
			  reg->params ? reg->params : "");

	if (reg->regid > 0)
		err |= mbuf_printf(mb, ";reg-id=%d", reg->regid);

	err |= mbuf_printf(mb, "\r\n");
	return err;
}
]=]
[=[
/* Medut-patched: the Contact host for a WebSocket registration.
 *
 * RFC 7118 s5.2.1 asks a WebSocket client to register a Contact whose host is
 * a random name in the ".invalid" domain, stable for the life of the instance.
 * baresip's uuid module already mints such an identifier and persists it
 * across restarts, and advertises it as `+sip.instance="<urn:uuid:...>"`, so
 * take it from there: no second source of truth, and nothing new to keep
 * alive across a restart.
 *
 * Both parameter strings are searched because the two are not interchangeable
 * and callers differ: baresip passes the instance in the header params (which
 * land after `;expires=`), while a caller using
 * sipreg_set_contact_params() puts them inside the URI. */
static int medut_ws_contact_host(char *buf, size_t sz,
				   const struct sipreg *reg)
{
	const char *srcv[2];
	struct pl uuid;
	size_t i;

	if (!buf || !sz || !reg)
		return EINVAL;

	srcv[0] = reg->params;
	srcv[1] = reg->cparams;

	for (i=0; i<RE_ARRAY_SIZE(srcv); i++) {

		if (!srcv[i])
			continue;

		if (re_regex(srcv[i], str_len(srcv[i]),
			     "urn:uuid:[0-9a-f]8", &uuid))
			continue;

		if (re_snprintf(buf, sz, "%r.invalid", &uuid) < 0)
			return ENOMEM;

		return 0;
	}

	return ENOENT;
}


static int send_handler(enum sip_transp tp, struct sa *src,
			const struct sa *dst, struct mbuf *mb,
			struct mbuf **contp, void *arg)
{
	struct sipreg *reg = arg;
	char host[64];
	int err;

	(void)contp;
	(void)dst;

	reg->tp = tp;
	if (reg->srcport && tp != SIP_TRANSP_UDP)
		sa_set_port(src, reg->srcport);

	reg->laddr = *src;

	/* Medut-patched: keep the local address out of a WebSocket Contact.
	 *
	 * Over WS the address is meaningless — the server answers down the
	 * connection the REGISTER arrived on — but it is not harmless, because
	 * it is what the registrar keys the binding on.  A device that moves
	 * between Wi-Fi and cellular re-registers under a *different* Contact
	 * URI, so the AOR collects one binding per address the device has ever
	 * used, every one of them alive until it expires (an hour, by default)
	 * and every one pointing at a WebSocket that is gone.  The registrar
	 * then has to try them on the way to the live one.  Measured on-device
	 * (2026-08-31): an AOR stuck at "[2 bindings]" all session, where a call
	 * to that extension took 6.2 s to alert it against 0.33 s for an
	 * extension with a single binding.
	 *
	 * With the per-instance host, a re-registration from anywhere replaces
	 * the same binding.  If the instance-id cannot be read we keep the old
	 * behaviour: a duplicate binding is a delay, while an unroutable Contact
	 * would be a registration that never receives a call at all. */
	if ((tp == SIP_TRANSP_WS || tp == SIP_TRANSP_WSS) &&
	    0 == medut_ws_contact_host(host, sizeof(host), reg)) {

		err = mbuf_printf(mb,
				  "Contact: <sip:%s@%s%s%s%s>;expires=%u%s%s",
				  reg->cuser, host, sip_transp_param(reg->tp),
				  reg->cparams ? ";" : "",
				  reg->cparams ? reg->cparams : "",
				  reg->expires,
				  reg->params ? ";" : "",
				  reg->params ? reg->params : "");
	}
	else {
		err = mbuf_printf(mb, "Contact: <sip:%s@%J%s%s%s>;expires=%u%s%s",
				  reg->cuser, &reg->laddr,
				  sip_transp_param(reg->tp),
				  reg->cparams ? ";" : "",
				  reg->cparams ? reg->cparams : "",
				  reg->expires,
				  reg->params ? ";" : "",
				  reg->params ? reg->params : "");
	}

	if (reg->regid > 0)
		err |= mbuf_printf(mb, ";reg-id=%d", reg->regid);

	err |= mbuf_printf(mb, "\r\n");
	return err;
}
]=]
"WebSocket REGISTER Contact: per-instance host, not the local address")


# ---------------------------------------------------------------------------
# O. sipreg/reg.c — a registration client that is going away must not
#    un-REGISTER the binding its successor holds
#
# With the per-instance Contact of hunk N, every REGISTER this instance sends
# names the same binding, whichever registration client sends it.  libre still
# treats the client being freed as the binding's owner and un-REGISTERs it:
#
#   - mdt_reg_register() (src/sip/reg.c) frees the old client and allocates
#     the new one on every mdt_ua_register() — each handover, each retry, each keepalive
#     recovery.  The un-REGISTER goes out first and briefly empties the AOR.
#   - When the old client still has a request in flight, the un-REGISTER is
#     deferred until that request is answered or times out.  After a
#     handover the request sat on a flushed connection, so that is Timer F,
#     32 s later — long after the new client registered.  The late
#     expires=0 then deletes the new binding (RFC 3261 s10.3: a zero expiry
#     removes the binding whatever the Call-ID), and the device stays
#     "registered" with no contact at the registrar and no incoming calls.
#     An app that rebuilds its account (destroy + create) hits the same path
#     through the client's destructor, including the 401 re-challenge of an
#     in-flight REGISTER, which re-sends as an authenticated expires=0.
#     Observed on the wire (2026-09-28): REGISTER expires=0 and a new
#     REGISTER for the identical Contact, back to back, on every handover.
#
# So for an instance Contact the departing client sends nothing: the
# successor's REGISTER refreshes the binding in place.  An explicit
# sipreg_unregister() — sign-out, account destroy after unregister — is
# unaffected, and so is every address-based Contact, where the old binding is
# a different URI and removing it is the point.
# ---------------------------------------------------------------------------
medut_patch("${SOURCE_DIR}/src/sipreg/reg.c"
[=[
static int request(struct sipreg *reg, bool reset_ls);
]=]
[=[
static int request(struct sipreg *reg, bool reset_ls);
/* Medut-patched: see medut_contact_is_instance() below. */
static bool medut_contact_is_instance(const struct sipreg *reg);
]=]
"forward declaration of medut_contact_is_instance")

medut_patch("${SOURCE_DIR}/src/sipreg/reg.c"
[=[
	if (reg->terminated && !reg->registered)
		goto out;
]=]
[=[
	/* Medut-patched: a terminated client with an instance Contact does
	 * not answer a challenge either — the retry would go out as an
	 * authenticated expires=0 for the binding a successor now holds. */
	if (reg->terminated &&
	    (!reg->registered || medut_contact_is_instance(reg)))
		goto out;
]=]
"terminated instance-Contact registration: no re-challenge")

medut_patch("${SOURCE_DIR}/src/sipreg/reg.c"
[=[
	else if (reg->terminated) {
		if (!reg->registered || request(reg, true))
			mem_deref(reg);
	}
]=]
[=[
	else if (reg->terminated) {
		/* Medut-patched: the deferred un-REGISTER of a freed client.
		 * For an instance Contact it would land after the successor's
		 * REGISTER and delete that binding. */
		if (!reg->registered || medut_contact_is_instance(reg) ||
		    request(reg, true))
			mem_deref(reg);
	}
]=]
"terminated instance-Contact registration: no deferred un-REGISTER")

medut_patch("${SOURCE_DIR}/src/sipreg/reg.c"
[=[
void sipreg_unregister(struct sipreg *reg)
{
	int err;

	if (!reg)
		return;

	reg->expires = 0;

	err = sipreg_send(reg);
	if (err)
		reg->resph(err, NULL, reg->arg);
}
]=]
[=[
void sipreg_unregister(struct sipreg *reg)
{
	int err;

	if (!reg)
		return;

	reg->expires = 0;

	err = sipreg_send(reg);
	if (err)
		reg->resph(err, NULL, reg->arg);
}


/* Medut-patched: does this registration's Contact name the instance rather
 * than the local address?
 *
 * True for a WebSocket registration carrying the per-instance ".invalid"
 * host (see send_handler()).  That Contact is the same URI on every network
 * and from every registration client of this instance, so any later REGISTER
 * from it refreshes the very binding this client holds. */
static bool medut_contact_is_instance(const struct sipreg *reg)
{
	char host[64];

	if (!reg)
		return false;

	if (reg->tp != SIP_TRANSP_WS && reg->tp != SIP_TRANSP_WSS)
		return false;

	return 0 == medut_ws_contact_host(host, sizeof(host), reg);
}


/**
 * Medut-patched: free a registration client that a new one is replacing
 *
 * Like mem_deref(), except that a client whose Contact names the instance
 * sends no un-REGISTER on the way out: its successor is about to REGISTER
 * the same binding, and removing it first only leaves the AOR empty until
 * that REGISTER is answered.  Any other client is un-REGISTERed as usual.
 *
 * @param reg   SIP Registration client
 *
 * @return NULL, for assignment
 */
struct sipreg *sipreg_release(struct sipreg *reg)
{
	if (reg && medut_contact_is_instance(reg))
		reg->registered = false;

	return mem_deref(reg);
}
]=]
"sipreg_release(): free a replaced client without un-REGISTERing")

medut_patch("${SOURCE_DIR}/include/re_sipreg.h"
[=[
void sipreg_unregister(struct sipreg *reg);
]=]
[=[
void sipreg_unregister(struct sipreg *reg);
/* Medut-patched: see src/sipreg/reg.c */
struct sipreg *sipreg_release(struct sipreg *reg);
]=]
"sipreg_release() declaration")


# ---------------------------------------------------------------------------
# P. sip/keepalive + sipreg — a registration hears about its connection closing
#
# A registrar reaches a TCP/TLS/WS client down the connection its REGISTER
# arrived on, so when that connection closes the binding is dead: every INVITE
# the registrar sends goes nowhere.  libre only notices the close if the
# registration is watching its connection, and it only watches under RFC 5626
# outbound — when the 200 OK carries `Require: outbound` — and never over
# WebSocket (sip_keepalive_start() answers EPROTONOSUPPORT).  Asterisk does not
# do outbound.  So a WebSocket that died under a registration was invisible:
# the client stayed "registered", the next request (a keepalive OPTIONS)
# silently opened a *new* connection and was answered, and the registrar kept
# routing calls to the dead one until the REGISTER refresh minutes later.
# Observed on-device (2026-09-28, Android, FreePBX over WSS): the connection
# aborted with ECONNABORTED 0.4 s after a handover's REGISTER, two wake pushes
# for the same call were each "ready" within 800 ms, and no INVITE arrived —
# the call was missed.
#
# A browser does not have this hole: SIP.js re-registers when its WebSocket
# closes.  This gives libre the same: sip_keepalive_watch() puts a watch-only
# entry on the connection's keepalive list — no CRLF pings, which a server
# that never agreed to outbound need not answer — and conn_close() already
# signals that list.  sipreg arms it on every successful REGISTER over a
# connection-oriented transport, and its existing flow-failure handler turns
# the close into a registration failure, which the SDK retries at once.
# A transport flush (handover) frees the list without signalling it, so the
# SDK's own re-REGISTER is not doubled.
# ---------------------------------------------------------------------------
medut_patch("${SOURCE_DIR}/src/sip/sip.h"
[=[
int  sip_keepalive_tcp(struct sip_keepalive *ka, struct sip_conn *conn,
		       uint32_t interval);
]=]
[=[
int  sip_keepalive_tcp(struct sip_keepalive *ka, struct sip_conn *conn,
		       uint32_t interval);
/* Medut-patched: see sip_keepalive_watch() */
int  sip_keepalive_conn_watch(struct sip_keepalive *ka, struct sip_conn *conn);
]=]
"sip_keepalive_conn_watch() declaration")

medut_patch("${SOURCE_DIR}/src/sip/transp.c"
[=[
		tmr_start(&conn->tmr_ka, sip_keepalive_wait(conn->ka_interval),
			  conn_keepalive_handler, conn);
	}

	return 0;
}
]=]
[=[
		tmr_start(&conn->tmr_ka, sip_keepalive_wait(conn->ka_interval),
			  conn_keepalive_handler, conn);
	}

	return 0;
}


/* Medut-patched: be told when this connection closes, and nothing else —
 * no keepalive pings.  conn_close() signals conn->kal; a connection freed
 * by a transport flush drops the list without signalling it. */
int  sip_keepalive_conn_watch(struct sip_keepalive *ka, struct sip_conn *conn)
{
	if (!ka || !conn)
		return EINVAL;

	list_append(&conn->kal, &ka->le, ka);

	return 0;
}
]=]
"sip_keepalive_conn_watch(): watch a connection for close")

medut_patch("${SOURCE_DIR}/src/sip/keepalive.c"
[=[
uint64_t sip_keepalive_wait(uint32_t interval)
{
	return (uint64_t) interval * (800 + rand_u16() % 201);
}
]=]
[=[
uint64_t sip_keepalive_wait(uint32_t interval)
{
	return (uint64_t) interval * (800 + rand_u16() % 201);
}


/**
 * Medut-patched: call a handler when the connection a message arrived on
 * closes
 *
 * The close-detection half of sip_keepalive_start(), without its keepalive
 * pings, for a connection-oriented transport including WebSocket.  Ownership
 * is sip_keepalive_start()'s: the connection owns the entry, *kap is cleared
 * when it goes, and mem_deref(*kap) stops watching.
 *
 * @param kap  Pointer to allocated keepalive object
 * @param sip  SIP Stack instance
 * @param msg  SIP Message received on the connection to watch
 * @param kah  Handler, called once with the close reason
 * @param arg  Handler argument
 *
 * @return 0 if success, EPROTONOSUPPORT for a connectionless transport
 */
int sip_keepalive_watch(struct sip_keepalive **kap, struct sip *sip,
			const struct sip_msg *msg,
			sip_keepalive_h *kah, void *arg)
{
	struct sip_keepalive *ka;
	int err;

	if (!kap || !sip || !msg || !kah || !msg->sock)
		return EINVAL;

	switch (msg->tp) {

	case SIP_TRANSP_TCP:
	case SIP_TRANSP_TLS:
	case SIP_TRANSP_WS:
	case SIP_TRANSP_WSS:
		break;

	default:
		return EPROTONOSUPPORT;
	}

	ka = mem_zalloc(sizeof(*ka), destructor);
	if (!ka)
		return ENOMEM;

	ka->kah = kah;
	ka->arg = arg;

	err = sip_keepalive_conn_watch(ka, (struct sip_conn *)msg->sock);
	if (err) {
		mem_deref(ka);
		return err;
	}

	ka->kap = kap;
	*kap = ka;

	return 0;
}
]=]
"sip_keepalive_watch(): close notification without pings")

medut_patch("${SOURCE_DIR}/include/re_sip.h"
[=[
int sip_keepalive_start(struct sip_keepalive **kap, struct sip *sip,
			const struct sip_msg *msg, uint32_t interval,
			sip_keepalive_h *kah, void *arg);
]=]
[=[
int sip_keepalive_start(struct sip_keepalive **kap, struct sip *sip,
			const struct sip_msg *msg, uint32_t interval,
			sip_keepalive_h *kah, void *arg);
/* Medut-patched: see src/sip/keepalive.c */
int sip_keepalive_watch(struct sip_keepalive **kap, struct sip *sip,
			const struct sip_msg *msg,
			sip_keepalive_h *kah, void *arg);
]=]
"sip_keepalive_watch() declaration")

medut_patch("${SOURCE_DIR}/src/sipreg/reg.c"
[=[
		if (reg->regid > 0 && !reg->terminated && !reg->ka)
			start_outbound(reg, msg);
		goto out;
]=]
[=[
		if (reg->regid > 0 && !reg->terminated && !reg->ka)
			start_outbound(reg, msg);

		/* Medut-patched: without outbound, still hear about the
		 * connection this binding lives on closing — keepalive_handler()
		 * turns that into a registration failure, as it does for an
		 * outbound flow.  A no-op over UDP.  See sip_keepalive_watch(). */
		if (!reg->terminated && !reg->ka)
			(void)sip_keepalive_watch(&reg->ka, reg->sip, msg,
						  keepalive_handler, reg);
		goto out;
]=]
"sipreg: watch the registration's connection for close")


# ---------------------------------------------------------------------------
# Q. rtp/sess — keep the highest sequence number the peer has received
#
# A receiver report counts as lost only the gaps below the highest sequence
# number it has seen (RFC 3550 A.3).  When none of our packets arrive, that
# number stops, and every report says nothing was lost: a dead uplink reads
# as a clean one.  Measured live (2026-09-30, Asterisk echo): 45 s of 100%
# uplink loss reported as 0%, then a single report of 100% once the link was
# back.  libre parses the number (rtcp_rr.last_seq) and drops it; keeping it
# lets src/adapt.c see a report that has not moved while we kept sending.
# ---------------------------------------------------------------------------
medut_patch("${SOURCE_DIR}/include/re_rtp.h"
[=[
	struct {
		uint32_t sent;  /**< Tx RTP Packets                  */
		int lost;       /**< Tx RTP Packets Lost             */
		uint32_t jit;   /**< Tx Inter-arrival Jitter in [us] */
	} tx;
]=]
[=[
	struct {
		uint32_t sent;  /**< Tx RTP Packets                  */
		int lost;       /**< Tx RTP Packets Lost             */
		uint32_t jit;   /**< Tx Inter-arrival Jitter in [us] */
		/* Medut-patched: see src/rtp/sess.c handle_rr_block() */
		uint32_t ehsn;  /**< Highest seq. the peer has received */
	} tx;
]=]
"rtcp_stats: peer's extended highest sequence number")

medut_patch("${SOURCE_DIR}/src/rtp/rtcp.h"
[=[
	uint32_t rtt;             /**< Round-trip time in [us]             */
};
]=]
[=[
	uint32_t rtt;             /**< Round-trip time in [us]             */
	uint32_t ehsn;            /**< Medut-patched: peer's highest seq */
};
]=]
"rtp_member: peer's extended highest sequence number")

medut_patch("${SOURCE_DIR}/src/rtp/sess.c"
[=[
	/* Lost */
	mbr->cum_lost = rr->lost;
]=]
[=[
	/* Lost */
	mbr->cum_lost = rr->lost;

	/* Medut-patched: what the peer has heard of us at all */
	mbr->ehsn = rr->last_seq;
]=]
"handle_rr_block: keep the peer's extended highest sequence number")

medut_patch("${SOURCE_DIR}/src/rtp/sess.c"
[=[
	stats->tx.lost = mbr->cum_lost;
	stats->tx.jit  = mbr->jit;
]=]
[=[
	stats->tx.lost = mbr->cum_lost;
	stats->tx.jit  = mbr->jit;
	stats->tx.ehsn = mbr->ehsn;   /* Medut-patched */
]=]
"rtcp_stats: report the peer's extended highest sequence number")


# ---------------------------------------------------------------------------
# R. sipreg/reg.c — refresh an RFC 8599 push binding in place
#
# A push-capable registrar keys a device's binding on its push params
# (pn-provider / pn-prid / pn-param, put in the Contact URI by src/sip/reg.c),
# and releases a held INVITE when that binding is *refreshed*.  OpenSIPS, for
# one, forks the INVITE on the usrloc UPDATE event: an un-REGISTER followed by
# a REGISTER is a DELETE and an INSERT, and the call is never delivered.
#
# Two things went out as exactly that pair:
#
#   - A wake-up push had nothing to send but a fresh REGISTER, and
#     mdt_reg_register() frees the old client first, which un-REGISTERs it.
#     sipreg_refresh() sends the refresh from the client that holds the
#     binding (same Call-ID, next CSeq), as its own timer would.
#   - A handover or retry re-creates the client the same way.
#     sipreg_handoff_push() tells a departing client that its successor
#     carries the same push binding, so it leaves holding no binding:
#     nothing sent, the successor's REGISTER refreshes the binding.
#     A different binding (a new token) is un-REGISTERed as before, so the
#     registrar stops pushing to the token that was replaced.
# ---------------------------------------------------------------------------
medut_patch("${SOURCE_DIR}/src/sipreg/reg.c"
[=[
	bool registered;
	bool terminated;
	char *params;
]=]
[=[
	bool registered;
	bool terminated;
	bool medut_handoff;   /* Medut-patched: sipreg_handoff_push() */
	char *params;
]=]
"sipreg: handed-off flag")

# Not in medut_contact_is_instance(): hunk O's text recognises O as applied,
# so nothing may be spliced inside it.  A client that holds no binding
# (registered false) already sends no un-REGISTER on any path; this keeps a
# handed-off client that way when its in-flight REGISTER is answered.
medut_patch("${SOURCE_DIR}/src/sipreg/reg.c"
[=[
		reg->registered = reg->wait > 0;
]=]
[=[
		/* Medut-patched: a handed-off client holds no binding of its
		 * own; see sipreg_handoff_push(). */
		reg->registered = reg->wait > 0 && !reg->medut_handoff;
]=]
"sipreg: a handed-off client stays unregistered")

medut_patch("${SOURCE_DIR}/src/sipreg/reg.c"
[=[
struct sipreg *sipreg_release(struct sipreg *reg)
{
	if (reg && medut_contact_is_instance(reg))
		reg->registered = false;

	return mem_deref(reg);
}
]=]
[=[
struct sipreg *sipreg_release(struct sipreg *reg)
{
	if (reg && medut_contact_is_instance(reg))
		reg->registered = false;

	return mem_deref(reg);
}


/**
 * Medut-patched: the client replacing this one carries `cparams`
 *
 * When those are this client's own Contact params and name an RFC 8599 push
 * binding, the registrar keys the binding on them, so the successor's
 * REGISTER refreshes it: sipreg_release() then frees this client without an
 * un-REGISTER.  Otherwise nothing changes.
 *
 * @param reg      SIP Registration client about to be released
 * @param cparams  Contact URI params of its successor
 */
void sipreg_handoff_push(struct sipreg *reg, const char *cparams)
{
	if (!reg || !reg->cparams || !cparams)
		return;

	if (!strstr(reg->cparams, "pn-prid=") || 0 != strcmp(reg->cparams, cparams))
		return;

	reg->medut_handoff = true;
	reg->registered = false;
}


/**
 * Medut-patched: refresh the binding now (RFC 8599 s4.1.3)
 *
 * Sends the REGISTER the refresh timer would, from this client: same Call-ID,
 * next CSeq, same Contact.  A registrar sees a refresh of the binding it
 * holds, not a new one.
 *
 * @param reg  SIP Registration client
 *
 * @return 0 if a refresh is on its way, EALREADY if a REGISTER is already in
 *         flight (it refreshes the binding itself), ENOENT if this client
 *         holds no binding to refresh
 */
int sipreg_refresh(struct sipreg *reg)
{
	if (!reg)
		return EINVAL;

	if (reg->req)
		return EALREADY;

	if (reg->terminated || !reg->registered)
		return ENOENT;

	tmr_start(&reg->tmr, 0, tmr_handler, reg);
	return 0;
}
]=]
"sipreg_handoff_push(), sipreg_refresh()")

medut_patch("${SOURCE_DIR}/include/re_sipreg.h"
[=[
/* Medut-patched: see src/sipreg/reg.c */
struct sipreg *sipreg_release(struct sipreg *reg);
]=]
[=[
/* Medut-patched: see src/sipreg/reg.c */
struct sipreg *sipreg_release(struct sipreg *reg);
void sipreg_handoff_push(struct sipreg *reg, const char *cparams);
int sipreg_refresh(struct sipreg *reg);
]=]
"sipreg_handoff_push(), sipreg_refresh() declarations")


# ---------------------------------------------------------------------------
# S. tcp/tcp.c — a socket that fails recv() must close
#
# libre closes a TCP connection on a failed recv() only on Windows; elsewhere
# it logs the error and keeps the socket.  iOS reclaims the sockets of a
# suspended app, and after the resume every recv() on one fails with ENOTCONN
# and never returns 0.  The poller keeps reporting it readable, so the handler
# spins — dozens of "recv(): Socket is not connected" lines in one
# millisecond — and conn_close() never runs: the SIP layer keeps the
# connection as established, the close watch of patch P never fires, and every
# REGISTER is written into the dead WebSocket and fails with EPIPE.  Measured
# on-device (2026-10-19): an iPhone resumed after 2.5 h suspended stayed
# unregistered through every transport flush and account rebuild.  Close on
# any error but the transient ones, as recv() returning 0 already does.
# ---------------------------------------------------------------------------
medut_patch("${SOURCE_DIR}/src/tcp/tcp.c"
[=[
		DEBUG_WARNING("recv handler: recv(): %m\n", err);
#ifdef WIN32
		if (err == WSAECONNRESET || err == WSAECONNABORTED) {
			mem_deref(mb);
			conn_close(tc, err);
			return;
		}
#endif
		goto out;
]=]
[=[
		DEBUG_WARNING("recv handler: recv(): %m\n", err);
#ifdef WIN32
		if (err == WSAECONNRESET || err == WSAECONNABORTED) {
			mem_deref(mb);
			conn_close(tc, err);
			return;
		}
#else
		/* Medut-patched: a socket that fails recv() for good (iOS
		 * reclaimed it: ENOTCONN on every call, never 0) stays readable;
		 * keeping it spins this handler and hides the close from SIP. */
		if (err != EAGAIN && err != EWOULDBLOCK && err != EINTR) {
			mem_deref(mb);
			conn_close(tc, err);
			return;
		}
#endif
		goto out;
]=]
"tcp_recv_handler: close the connection on a failed recv()")


# ---------------------------------------------------------------------------
# T. dns/client.c — reopen a DNS socket the OS has reclaimed
#
# The resolver's UDP sockets are opened once, in dnsc_alloc(), and nothing
# reopens them: net_dns_refresh() only swaps the server list.  iOS reclaims
# them with the rest of a suspended app's sockets, and from then on every send
# fails with EPIPE.  A SIP request to a named server resolves first, so the
# REGISTER fails at once — after a transport flush and an account rebuild
# alike, since neither touches the resolver.  Same on-device trace as S: once
# the DNS cache entry expired, every REGISTER failed with EPIPE in the same
# millisecond it was sent.  Reopen the socket on EPIPE/ENOTCONN and retry the
# send once.  Replies due on the old socket are lost; their queries
# retransmit on the new one.
# ---------------------------------------------------------------------------
medut_patch("${SOURCE_DIR}/src/dns/client.c"
[=[
static int send_udp(struct dns_query *q)
{
]=]
[=[
/* Medut-patched: replace a UDP socket the OS has reclaimed (iOS does so
 * for a suspended app, and every send on it then fails with EPIPE).
 * Returns the new socket, or NULL with the old one kept. */
static struct udp_sock *dnsc_udp_reopen(struct dnsc *dnsc, int af)
{
	struct udp_sock **usp = (af == AF_INET6) ? &dnsc->us6 : &dnsc->us;
	struct udp_sock *us = NULL;
	struct sa laddr;

	sa_set_str(&laddr, (af == AF_INET6) ? "::" : "0.0.0.0", 0);
	if (udp_listen(&us, &laddr, udp_recv_handler, dnsc))
		return NULL;

	mem_deref(*usp);
	*usp = us;

	return us;
}


static int send_udp(struct dns_query *q)
{
]=]
"dnsc_udp_reopen(): replace a reclaimed DNS socket")

medut_patch("${SOURCE_DIR}/src/dns/client.c"
[=[
		q->mb.pos = 0;
		err = udp_send(us, srv, &q->mb);
		if (!err)
			break;
]=]
[=[
		q->mb.pos = 0;
		err = udp_send(us, srv, &q->mb);

		/* Medut-patched: see dnsc_udp_reopen() */
		if (err == EPIPE || err == ENOTCONN) {
			us = dnsc_udp_reopen(q->dnsc, sa_af(srv));
			if (us) {
				q->mb.pos = 0;
				err = udp_send(us, srv, &q->mb);
			}
		}

		if (!err)
			break;
]=]
"send_udp: reopen a reclaimed DNS socket and retry")

# ---------------------------------------------------------------------------
# U. sipsess/modify.c — a re-INVITE that ends without an answer must not leave
#    the session unable to send another
#
# sipsess_reinvite() moves neg_state to SDP_NEG_LOCAL_OFFER, and only a final
# response moves it back.  A re-INVITE that ends any other way — a transport
# error from the connection it was queued on, a 2xx without the SDP answer,
# a request loop — reached `out:` with neg_state still LOCAL_OFFER, and
# sipsess_refresh_allowed() then said false for the rest of the call: every
# later handover or stall repair waited on an offer nobody would answer.  An
# offer that was never answered is withdrawn (RFC 3261 §14.1: the session
# keeps its old parameters), so roll the state back.
#
# sipsess_reinvite_abandon() is the other half.  A request already written to
# a TCP/TLS/WebSocket connection hears nothing when that connection dies or a
# transport flush drops it: its client transaction runs Timer B out (64*T1)
# and the ETIMEDOUT then terminates the whole session.  So a stall repair
# whose re-INVITE went into a dead WebSocket could neither be answered nor
# re-sent on the fresh connection a handover built, and the call ended 32 s
# later (2026-10-31, two calls).  The SDK abandons the request once the
# connection it went out on is gone, and the next offer goes out on the new
# one.
# ---------------------------------------------------------------------------
medut_patch("${SOURCE_DIR}/src/sipsess/modify.c"
[=[
 out:
	if (sess->terminated)
		mem_deref(sess);
	else if (err == ETIMEDOUT)
]=]
[=[
 out:
	/* Medut-patched: an offer that got no answer is withdrawn */
	if (sess->neg_state == SDP_NEG_LOCAL_OFFER)
		sess->neg_state = SDP_NEG_DONE;

	if (sess->terminated)
		mem_deref(sess);
	else if (err == ETIMEDOUT)
]=]
"reinvite_resp_handler: withdraw an offer that got no answer")

medut_patch("${SOURCE_DIR}/src/sipsess/modify.c"
[=[
/**
 * Modify an established SIP Session sending Re-INVITE or UPDATE
]=]
[=[
/* Medut-patched: drop an in-flight re-INVITE whose connection is gone.
 * Its response handler never runs; the offer is withdrawn and a modify that
 * queued behind it goes out now.  Returns true when there was one. */
bool sipsess_reinvite_abandon(struct sipsess *sess)
{
	if (!sess || !sess->req || sess->terminated)
		return false;

	sess->req = mem_deref(sess->req);

	if (sess->neg_state == SDP_NEG_LOCAL_OFFER)
		sess->neg_state = SDP_NEG_DONE;

	if (sess->modify_pending && !sess->tmr.th)
		(void)sipsess_reinvite(sess, true);

	return true;
}


/**
 * Modify an established SIP Session sending Re-INVITE or UPDATE
]=]
"sipsess_reinvite_abandon(): drop a re-INVITE stranded on a dead connection")

medut_patch("${SOURCE_DIR}/include/re_sipsess.h"
[=[
bool sipsess_refresh_allowed(const struct sipsess *sess);
]=]
[=[
bool sipsess_refresh_allowed(const struct sipsess *sess);
/* Medut-patched: see src/sipsess/modify.c */
bool sipsess_reinvite_abandon(struct sipsess *sess);
]=]
"re_sipsess.h: declare sipsess_reinvite_abandon()")

# ---------------------------------------------------------------------------
# V. sipsess — report how a session modification ended
#
# sipsess_modify() sends a re-INVITE (or an UPDATE before the session is
# established) and then tells nobody how it went.  A 2xx reaches the
# application only indirectly, through the answer handler, and a refusal — a
# 488 to a hold, a 403 from a policy, a 408 — not at all: the session quietly
# sets its negotiation state back and moves on.  An engine that changed its
# own state when it sent the offer (put the call on hold, moved its media to
# a new address) has no way to learn it must roll that back.
#
# sipsess_set_modify_handler() reports each re-INVITE / UPDATE once, when it
# has really ended: err 0 and the final response (a 2xx once the ACK is out,
# or a failure response that is not retried), or an error and no response
# (timeout, transport failure).  What the session handles itself —
# provisional responses, authentication challenges it answers, 491 and 500 +
# Retry-After that it retries — is not reported, nor is a request withdrawn
# with sipsess_reinvite_abandon().  The negotiation state is settled by the
# time it runs (hunk U), so the handler may call sipsess_modify() again.
#
# Anchored around hunk U's text, never inside it: U finds itself applied by
# its own replacement text, so V must leave that text contiguous.
# ---------------------------------------------------------------------------
medut_patch("${SOURCE_DIR}/include/re_sipsess.h"
[=[
typedef void (sipsess_prack_h)(const struct sip_msg *msg, void *arg);
]=]
[=[
typedef void (sipsess_prack_h)(const struct sip_msg *msg, void *arg);
/* Medut-patched: see sipsess_set_modify_handler() */
typedef void (sipsess_modify_h)(int err, const struct sip_msg *msg,
				void *arg);
]=]
"re_sipsess.h: sipsess_modify_h")

medut_patch("${SOURCE_DIR}/include/re_sipsess.h"
[=[
int  sipsess_set_prack_handler(struct sipsess *sess, sipsess_prack_h *prackh);
]=]
[=[
int  sipsess_set_prack_handler(struct sipsess *sess, sipsess_prack_h *prackh);
/* Medut-patched: see src/sipsess/sess.c */
int  sipsess_set_modify_handler(struct sipsess *sess,
				sipsess_modify_h *modifyh);
]=]
"re_sipsess.h: declare sipsess_set_modify_handler()")

medut_patch("${SOURCE_DIR}/src/sipsess/sipsess.h"
[=[
	sipsess_prack_h *prackh;
]=]
[=[
	sipsess_prack_h *prackh;
	sipsess_modify_h *modifyh;   /* Medut-patched */
]=]
"struct sipsess: modify handler")

medut_patch("${SOURCE_DIR}/src/sipsess/sipsess.h"
[=[
int  sipsess_reinvite(struct sipsess *sess, bool reset_ls);
]=]
[=[
int  sipsess_reinvite(struct sipsess *sess, bool reset_ls);
/* Medut-patched: see src/sipsess/modify.c */
void sipsess_modify_report(struct sipsess *sess, int err,
			   const struct sip_msg *msg);
]=]
"sipsess.h: declare sipsess_modify_report()")

medut_patch("${SOURCE_DIR}/src/sipsess/sess.c"
[=[
int sipsess_set_prack_handler(struct sipsess *sess, sipsess_prack_h *prackh)
{
	if (!sess || !prackh)
		return EINVAL;

	sess->prackh = prackh;

	return 0;
}
]=]
[=[
int sipsess_set_prack_handler(struct sipsess *sess, sipsess_prack_h *prackh)
{
	if (!sess || !prackh)
		return EINVAL;

	sess->prackh = prackh;

	return 0;
}


/**
 * Medut-patched: set the handler that reports how a session modification
 * ended — once per re-INVITE or UPDATE, when it has really ended: err 0 and
 * the final response (a 2xx once the ACK is out, or a failure that is not
 * retried), or an error and no response.  Provisional responses, answered
 * auth challenges, retried 491/500 and abandoned requests are not reported.
 * The negotiation state is settled when it runs; the handler may call
 * sipsess_modify() and must not dereference the session.
 *
 * @param sess     SIP Session
 * @param modifyh  Modify handler, NULL to remove it
 *
 * @return 0 if success, otherwise errorcode
 */
int sipsess_set_modify_handler(struct sipsess *sess,
			       sipsess_modify_h *modifyh)
{
	if (!sess)
		return EINVAL;

	sess->modifyh = modifyh;

	return 0;
}
]=]
"sipsess_set_modify_handler()")

medut_patch("${SOURCE_DIR}/src/sipsess/modify.c"
[=[
static void tmr_handler(void *arg)
{
	struct sipsess *sess = arg;

	(void)sipsess_reinvite(sess, true);
}
]=]
[=[
static void tmr_handler(void *arg)
{
	struct sipsess *sess = arg;

	(void)sipsess_reinvite(sess, true);
}


/* Medut-patched: tell the application how a modification ended */
void sipsess_modify_report(struct sipsess *sess, int err,
			   const struct sip_msg *msg)
{
	if (sess->modifyh)
		sess->modifyh(err, msg, sess->arg);
}
]=]
"sipsess_modify_report()")

medut_patch("${SOURCE_DIR}/src/sipsess/modify.c"
[=[
		case 408:
		case 481:
			sipsess_terminate(sess, 0, msg);
			return;
]=]
[=[
		case 408:
		case 481:
			/* Medut-patched: report before the session ends */
			sipsess_modify_report(sess, 0, msg);
			sipsess_terminate(sess, 0, msg);
			return;
]=]
"reinvite_resp_handler: report a 408/481")

medut_patch("${SOURCE_DIR}/src/sipsess/modify.c"
[=[
		sipsess_terminate(sess, err, NULL);
	else if (sess->modify_pending)
		(void)sipsess_reinvite(sess, true);

	else
		sess->desc = mem_deref(sess->desc);
}
]=]
[=[
		sipsess_modify_end(sess, err, msg);
	else if (sess->modify_pending) {
		/* Medut-patched: report, then send what queued behind it */
		sipsess_modify_report(sess, err, msg);
		(void)sipsess_reinvite(sess, true);
	}
	else {
		sess->desc = mem_deref(sess->desc);
		sipsess_modify_report(sess, err, msg);
	}
}
]=]
"reinvite_resp_handler: report how the re-INVITE ended")

medut_patch("${SOURCE_DIR}/src/sipsess/modify.c"
[=[
static void reinvite_resp_handler(int err, const struct sip_msg *msg,
				  void *arg)
]=]
[=[
/* Medut-patched: a re-INVITE that timed out ends the session — report it
 * first */
static void sipsess_modify_end(struct sipsess *sess, int err,
			       const struct sip_msg *msg)
{
	sipsess_modify_report(sess, err, msg);
	sipsess_terminate(sess, err, NULL);
}


static void reinvite_resp_handler(int err, const struct sip_msg *msg,
				  void *arg)
]=]
"sipsess_modify_end()")

medut_patch("${SOURCE_DIR}/src/sipsess/update.c"
[=[
		case 408:
		case 481:
			sipsess_terminate(req->sess, 0, msg);
			break;
]=]
[=[
		case 408:
		case 481:
			/* Medut-patched: report before the session ends */
			sipsess_modify_report(req->sess, 0, msg);
			sipsess_terminate(req->sess, 0, msg);
			break;
]=]
"update_resp_handler: report a 408/481")

medut_patch("${SOURCE_DIR}/src/sipsess/update.c"
[=[
out:
	if (!req->sess->terminated) {
		if (err == ETIMEDOUT)
]=]
[=[
out:
	if (!req->sess->terminated) {
		/* Medut-patched: report how the UPDATE ended */
		sipsess_modify_report(req->sess, err, msg);
		if (err == ETIMEDOUT)
]=]
"update_resp_handler: report how the UPDATE ended")


# ---------------------------------------------------------------------------
# W. dns/client.c — ask every nameserver at once
#
# A query went to the first nameserver and moved to the next only after a
# 500 ms timeout, so a slow or dead first server delayed every SRV / A
# lookup — registration, a SIP server, a STUN server.  (The office network of
# 2026-11-04: its own resolver first, 8.8.8.8 second, 1.5 s per lookup.)
# Each round now goes to every server, and the first positive answer wins.
# A negative one — NXDOMAIN, no records, SERVFAIL — counts in the first
# round only from the first server: a name only the local resolver knows
# (split-horizon DNS, an internal PBX) must not be lost to a public
# resolver's quicker "no such name".  From the second round, any answer
# counts.  The TCP path (truncated replies) is unchanged.
# ---------------------------------------------------------------------------
# After patch T's loop: it stops at the first server that takes the send;
# the remaining servers are asked here (T's own text is left as it is).
medut_patch("${SOURCE_DIR}/src/dns/client.c"
[=[
		if (!err)
			break;
	}

	return err;
}


static void udp_timeout_handler(void *arg)
]=]
[=[
		if (!err)
			break;
	}

	/* Medut-patched: one server took the query — ask the others at
	 * once too (see reply_recv()) */
	for (i++; !err && i < *q->srvc; i++) {
		struct udp_sock *us2;
		int err2;

		srv = &q->srvv[q->ntx++ % *q->srvc];

		switch (sa_af(srv)) {

		case AF_INET:
			us2 = q->dnsc->us;
			break;

		case AF_INET6:
			us2 = q->dnsc->us6;
			break;

		default:
			continue;
		}

		q->mb.pos = 0;
		err2 = udp_send(us2, srv, &q->mb);
		if (err2 == EPIPE || err2 == ENOTCONN) {
			us2 = dnsc_udp_reopen(q->dnsc, sa_af(srv));
			if (us2) {
				q->mb.pos = 0;
				(void)udp_send(us2, srv, &q->mb);
			}
		}
	}

	return err;
}


static void udp_timeout_handler(void *arg)
]=]
"send_udp: ask the remaining nameservers too")

medut_patch("${SOURCE_DIR}/src/dns/client.c"
[=[
static int reply_recv(struct dnsc *dnsc, struct mbuf *mb)
{
]=]
[=[
static int reply_recv(struct dnsc *dnsc, struct mbuf *mb,
		      const struct sa *src)
{
]=]
"reply_recv: know which server answered")

medut_patch("${SOURCE_DIR}/src/dns/client.c"
[=[
	/* try next server */
	if (dq.hdr.rcode == DNS_RCODE_SRV_FAIL && q->ntx < *q->srvc) {
]=]
[=[
	/* Medut-patched: every server was asked at once (send_udp).  In
	 * that first round only a positive answer, or a negative one from
	 * the first server (split-horizon names), settles the query; the
	 * rest wait for the others or for the next round. */
	if (src && *q->srvc > 1 && q->ntx <= *q->srvc &&
	    !(dq.hdr.rcode == DNS_RCODE_OK && dq.hdr.nans > 0) &&
	    !(dq.hdr.rcode != DNS_RCODE_SRV_FAIL &&
	      sa_cmp(src, &q->srvv[0], SA_ALL))) {
		err = EPROTO;
		goto out;
	}

	/* try next server */
	if (dq.hdr.rcode == DNS_RCODE_SRV_FAIL && q->ntx < *q->srvc) {
]=]
"reply_recv: first round settles on a positive or the first server")

medut_patch("${SOURCE_DIR}/src/dns/client.c"
[=[
	(void)src;
	(void)reply_recv(arg, mb);
]=]
[=[
	/* Medut-patched: which server answered (see reply_recv()) */
	(void)reply_recv(arg, mb, src);
]=]
"udp_recv_handler: pass the answering server")

medut_patch("${SOURCE_DIR}/src/dns/client.c"
[=[
	err = reply_recv(tc->dnsc, mb);
]=]
[=[
	err = reply_recv(tc->dnsc, mb, NULL);
]=]
"tcp_recv_handler: no per-server rule over TCP")


# ---------------------------------------------------------------------------
# X. main/main.c — the thread that runs re_main() owns the context
#
# libre stamps the owner thread (re->tid) in libre_init().  Medut calls
# libre_init() on the app's thread and runs re_main() on a thread of its own
# (src/api/re_loop.c), so in a debug build re_thread_check() took every
# fd_listen() on the loop thread — each call's RTP sockets — for a foreign
# thread and refused it (EPERM): a debug build could not place a call, and
# the check could not tell a real off-thread fd_listen() from the loop's
# own.  Release builds compile the check out; this changes nothing there.
# ---------------------------------------------------------------------------
medut_patch("${SOURCE_DIR}/src/main/main.c"
[=[
	re_atomic_rlx_set(&re->polling, true);

	re_lock(re);
	for (;;) {
]=]
[=[
	re_atomic_rlx_set(&re->polling, true);

	/* Medut-patched: the loop's thread is the re thread */
	re->tid = thrd_current();

	re_lock(re);
	for (;;) {
]=]
"re_main: the loop's thread owns the context")


# ---------------------------------------------------------------------------
# Y. sipreg/reg.c — a replacing client removes the old binding itself
#
# The SDK re-creates an account's registration client on every handover,
# retry and recovery, and frees the old one, which un-REGISTERs its binding.
# But libre builds every REGISTER's Contact from the socket the request goes
# out on, and a handover has just flushed the old sockets, so the un-REGISTER
# named the *new* address: `expires=0` for the binding the successor was
# about to make, sent just before it.  The old binding was never removed.
# Seen on the wire (2026-11-04, Asterisk 22, UDP): every network change left
# one more dead Contact on the AOR — five per account after a few changes —
# and a Dial() to the account picked one of them: about half the calls
# rang a closed port and were never answered.  The un-REGISTER also raced
# the successor's REGISTER for the same Contact under a different Call-ID; a
# registrar that took the two in the other order deleted the live binding.
#
# sipreg_takeover() moves the old client's binding to its successor, as
# hunk O does for an instance Contact.  The old client sends nothing (no
# un-REGISTER, deferred or challenged).  The successor's REGISTER carries,
# after its own Contact, the old one with `expires=0`, until a 2xx: the
# same request adds the new binding and removes the old (RFC 3261 s10.2.2;
# pjsip updates a Contact the same way).  Nothing extra is sent when the
# Contact URI, parameters included, did not change: the REGISTER refreshes
# that binding in place.  A new push token is a new URI, so the old token's
# binding is removed this way too (it was un-REGISTERed before).  A
# REGISTER that fails without reaching the registrar (a network that does
# not pass traffic yet, a timeout, a server error) leaves the removal owed:
# the client that retries takes it over with the rest, so a chain of
# replacements removes every binding none of them got to remove (at most
# four kept).  A registrar that refuses the request outright (4xx) gets the
# next one without the extra Contacts.  A push binding handed over (hunk R)
# and an instance Contact (hunk O) are left as they were.  Behind a NAT the registrar keys the old
# binding on its public address, which the client does not know; the
# `expires=0` then matches nothing and the old binding expires as before.
# ---------------------------------------------------------------------------
medut_patch("${SOURCE_DIR}/src/sipreg/reg.c"
[=[
	int regid;
	uint16_t srcport;
};
]=]
[=[
	int regid;
	uint16_t srcport;
	/* Medut-patched: Contact URIs, one per line, of the bindings the
	 * clients this one took over left behind, removed by its REGISTERs
	 * until a 2xx; see sipreg_takeover() */
	char *medut_prev;
};
]=]
"sipreg: the replaced client's binding")

medut_patch("${SOURCE_DIR}/src/sipreg/reg.c"
[=[
	mem_deref(reg->params);
	mem_deref(reg->cparams);
}
]=]
[=[
	mem_deref(reg->params);
	mem_deref(reg->cparams);
	mem_deref(reg->medut_prev);   /* Medut-patched */
}
]=]
"sipreg destructor: free the replaced binding")

medut_patch("${SOURCE_DIR}/src/sipreg/reg.c"
[=[
		reg->pexpires = reg->wait;
		reg->wait *= reg->rwait * (1000 / 100);
		reg->failc = 0;
]=]
[=[
		reg->pexpires = reg->wait;
		reg->wait *= reg->rwait * (1000 / 100);
		reg->failc = 0;

		/* Medut-patched: the replaced bindings are gone */
		reg->medut_prev = mem_deref(reg->medut_prev);
]=]
"sipreg: a 2xx removed the replaced binding")

medut_patch("${SOURCE_DIR}/src/sipreg/reg.c"
[=[
	++reg->failc;

 out:
	if (!reg->expires) {
]=]
[=[
	/* Medut-patched: a registrar that refuses the request outright may
	 * be refusing the extra Contacts; the next try goes without them.  A
	 * timeout or a server error keeps them: those bindings still have to
	 * go (a transport error does not get here). */
	if (msg->scode >= 400 && msg->scode < 500 && msg->scode != 408)
		reg->medut_prev = mem_deref(reg->medut_prev);

	++reg->failc;

 out:
	if (!reg->expires) {
]=]
"sipreg: a refused REGISTER drops the extra Contact")

# send_handler() is wholly hunk O's text, so the extra Contact is added by a
# wrapper that request() calls in its place.
medut_patch("${SOURCE_DIR}/src/sipreg/reg.c"
[=[
static int request(struct sipreg *reg, bool reset_ls)
{
]=]
[=[
/* Medut-patched: send_handler(), then each binding the replaced clients
 * left behind, with expires=0 — except the one this REGISTER refreshes: the
 * same URI, parameters included (a new push token is a new binding). */
static int medut_send_handler(enum sip_transp tp, struct sa *src,
				const struct sa *dst, struct mbuf *mb,
				struct mbuf **contp, void *arg)
{
	struct sipreg *reg = arg;
	const size_t start = mb->pos;
	const char *own, *gt = NULL, *p, *e;
	size_t own_len = 0;
	int err;

	err = send_handler(tp, src, dst, mb, contp, arg);
	if (err)
		return err;

	if (!reg->medut_prev || !reg->expires)
		return 0;

	/* send_handler() wrote "Contact: <uri>;expires=..." from `start`. */
	own = (const char *)mb->buf + start + 9;
	if (mb->pos > start + 9)
		gt = memchr(own, '>', mb->pos - start - 9);
	if (gt)
		own_len = (size_t)(gt - own) + 1;

	for (p = reg->medut_prev; *p && (e = strchr(p, '\n')); p = e + 1) {

		if ((size_t)(e - p) == own_len && !memcmp(p, own, own_len))
			continue;

		err |= mbuf_printf(mb, "Contact: %b;expires=0\r\n",
				   p, (size_t)(e - p));
	}

	return err;
}


static int request(struct sipreg *reg, bool reset_ls)
{
]=]
"sipreg: send_handler wrapper adding the replaced binding")

medut_patch("${SOURCE_DIR}/src/sipreg/reg.c"
[=[
			     0, reg->auth, send_handler, response_handler, reg,
]=]
[=[
			     0, reg->auth, medut_send_handler,  /* Medut */
			     response_handler, reg,
]=]
"request(): send through the wrapper")

medut_patch("${SOURCE_DIR}/src/sipreg/reg.c"
[=[
int sipreg_send(struct sipreg *reg)
{
]=]
[=[
/* Medut-patched: add a Contact URI to a client's removal list, once; at
 * most four are kept. */
static void medut_prev_add(struct sipreg *reg, const char *uri, size_t len)
{
	const char *p, *e;
	char *list = NULL;
	unsigned n = 0;

	for (p = reg->medut_prev; p && *p && (e = strchr(p, '\n'));
	     p = e + 1) {

		if ((size_t)(e - p) == len && !memcmp(p, uri, len))
			return;
		++n;
	}

	if (n >= 4 || re_sdprintf(&list, "%s%b\n",
				  reg->medut_prev ? reg->medut_prev : "",
				  uri, len))
		return;

	mem_deref(reg->medut_prev);
	reg->medut_prev = list;
}


/**
 * Medut-patched: let a new registration client take over an old one's
 * binding
 *
 * Call before freeing the old client (sipreg_release()).  The old client
 * then sends nothing: no un-REGISTER, and none deferred until a request in
 * flight is answered.  The new client's REGISTER removes (`expires=0`),
 * alongside its own Contact and until a 2xx, the old client's binding — if
 * it held one or had a REGISTER out for one — and whatever bindings the old
 * client was itself still to remove, so a replacement whose REGISTER failed
 * passes them on.  A Contact equal to the new one is refreshed, not
 * removed.  An instance Contact (WebSocket) is the same binding on every
 * network and is left to sipreg_release().
 *
 * @param reg  The new SIP Registration client, not yet sent
 * @param old  The client it replaces
 */
void sipreg_takeover(struct sipreg *reg, struct sipreg *old)
{
	const char *p, *e;
	char *uri = NULL;

	if (!reg || !old || reg == old)
		return;

	if (medut_contact_is_instance(old))
		return;

	for (p = old->medut_prev; p && *p && (e = strchr(p, '\n'));
	     p = e + 1)
		medut_prev_add(reg, p, (size_t)(e - p));

	/* The URI exactly as send_handler() printed it for the old client. */
	if ((old->registered || old->req) && sa_isset(&old->laddr, SA_ALL) &&
	    0 == re_sdprintf(&uri, "<sip:%s@%J%s%s%s>",
			     old->cuser, &old->laddr,
			     sip_transp_param(old->tp),
			     old->cparams ? ";" : "",
			     old->cparams ? old->cparams : ""))
		medut_prev_add(reg, uri, str_len(uri));

	mem_deref(uri);

	old->registered      = false;
	old->medut_handoff = true;
}


int sipreg_send(struct sipreg *reg)
{
]=]
"sipreg_takeover(): a new client takes over the old one's binding")

medut_patch("${SOURCE_DIR}/include/re_sipreg.h"
[=[
int sipreg_send(struct sipreg *reg);
]=]
[=[
int sipreg_send(struct sipreg *reg);
/* Medut-patched: see src/sipreg/reg.c */
void sipreg_takeover(struct sipreg *reg, struct sipreg *old);
]=]
"sipreg_takeover() declaration")


# ---------------------------------------------------------------------------
# Z. sip/transp.c, mqueue/mqueue.c — no console output; through dbg
#
# libre reports an unhandled or undecodable SIP message, each WebSocket
# connect / close / send failure, and a damaged mqueue read with re_printf()
# or re_fprintf(stderr) — onto the host application's stdout and stderr,
# where an embedded SDK has no business writing, and out of reach of the
# SDK's log.  The SDK used to hide stderr by pointing the whole process's
# stderr at /dev/null (and could not hide stdout): the host app lost its own
# stderr too.  These files now print through dbg, which the SDK delivers as
# MEDUT_EV_LOG (dbg_handler_set()); a stderr message becomes a warning, a
# stdout one a notice.  Without a dbg handler, dbg prints to stderr as
# before.
# ---------------------------------------------------------------------------
medut_patch("${SOURCE_DIR}/src/sip/transp.c"
[=[
#define DEBUG_MODULE "transp"
#define DEBUG_LEVEL 5
#include <re_dbg.h>
]=]
[=[
#define DEBUG_MODULE "transp"
#define DEBUG_LEVEL 5
#include <re_dbg.h>

/* Medut-patched: no console output — see patch Z */
#define re_printf(...)          dbg_printf(DBG_NOTICE, __VA_ARGS__)
#define re_fprintf(stream, ...) dbg_printf(DBG_WARNING, __VA_ARGS__)
]=]
"transp: console prints through dbg")

medut_patch("${SOURCE_DIR}/src/mqueue/mqueue.c"
[=[
#include "mqueue.h"
]=]
[=[
#include "mqueue.h"

/* Medut-patched: no console output — see patch Z */
#define DEBUG_MODULE "mqueue"
#define DEBUG_LEVEL 5
#include <re_dbg.h>
#define re_fprintf(stream, ...) dbg_printf(DBG_WARNING, __VA_ARGS__)
]=]
"mqueue: console prints through dbg")

# ---------------------------------------------------------------------------
# AA. tls/openssl/tls_tcp.c — tell a rejected certificate apart from a broken
# handshake
#
# Every SSL_connect() failure came back as EPROTO, so a server presenting a
# certificate for another name (or an expired or self-signed one) reached the
# registration as "Protocol error [71]" — indistinguishable from a link that
# dropped mid-handshake, and retried forever on a backoff that could never
# fix it.  When OpenSSL's verify result says the certificate was refused,
# return EKEYREJECTED instead (re_types.h supplies it where the platform does
# not), and keep OpenSSL's reason text for the SDK to report.  SIP over TLS
# and WSS both connect through here.
# ---------------------------------------------------------------------------
medut_patch("${SOURCE_DIR}/src/tls/openssl/tls_tcp.c"
[=[
static int tls_connect(struct tls_conn *tc)
{
	int err = 0, r;

	ERR_clear_error();

	r = SSL_connect(tc->ssl);
	if (r <= 0) {
		const int ssl_err = SSL_get_error(tc->ssl, r);

		switch (ssl_err) {

		case SSL_ERROR_WANT_READ:
			break;

		default:
			DEBUG_WARNING("connect: error (r=%d, ssl_err=%d)\n",
				      r, ssl_err);
			tls_flush_error();
			err = EPROTO;
			break;
		}
]=]
[=[
/* Medut-patched: why the last certificate check failed, as OpenSSL words
 * it ("hostname mismatch", "certificate has expired", ...), or NULL before
 * any has.  Written and read on the re thread only.  OpenSSL returns static
 * strings, so the pointer stays valid. */
static const char *bsdk_tls_verify_reason_last;

const char *bsdk_tls_verify_reason(void)
{
	return bsdk_tls_verify_reason_last;
}


static int tls_connect(struct tls_conn *tc)
{
	int err = 0, r;

	ERR_clear_error();

	r = SSL_connect(tc->ssl);
	if (r <= 0) {
		const int ssl_err = SSL_get_error(tc->ssl, r);
		long vr;

		switch (ssl_err) {

		case SSL_ERROR_WANT_READ:
			break;

		default:
			DEBUG_WARNING("connect: error (r=%d, ssl_err=%d)\n",
				      r, ssl_err);
			tls_flush_error();

			/* Medut-patched: a certificate the verify step refused
			 * is EKEYREJECTED, not EPROTO — no retry fixes it. */
			vr = SSL_get_verify_result(tc->ssl);
			if (vr != X509_V_OK) {
				bsdk_tls_verify_reason_last =
					X509_verify_cert_error_string(vr);
				err = EKEYREJECTED;
				break;
			}

			err = EPROTO;
			break;
		}
]=]
"tls_connect: report a rejected certificate as EKEYREJECTED")

# ---------------------------------------------------------------------------
# AB. sip/transp.c, http/client.c — server certificate verification per account
#
# libre verifies a TLS server against the one struct tls every SIP transport
# shares, so verification was all-or-nothing for the whole stack and the
# account config's verify_tls had nothing to act on.  The SDK now registers a
# handler (sip_transp_set_verify_handler) that, given the host name a
# connection is for, says whether to verify it: the setting of the accounts
# that use that server, or the stack-wide one.  It goes by host, not by the
# message, because a request's text is written only after its connection is
# picked (the Via and Contact need its local address).  Every connection to
# one host therefore gets the same decision, and a connection is still only
# reused for the same decision, so one opened before the accounts changed is
# never handed to a message that wants the other.
#
# In-dialog requests go to the peer's Contact, which a PBX usually gives as
# its IP address: a host no account names.  So each decision made for a host
# an account claims is also recorded against the address it resolved to, on
# the SIP stack rather than on a connection (a handover flushes those before
# the call's re-INVITE goes out), and a host no account claims takes the
# decision recorded for its address — verify if any recorded host there
# verifies — and the stack-wide one only when nothing is recorded.
#
# WSS connects through the transport's HTTP client.  The client is shared,
# and the connection may open later than websock_connect() returns (the SDK
# usually rewrites the URI to the server's host name, so DNS comes first);
# http_client_set_verify_next() therefore stamps the decision on the request
# websock_connect() creates, and the connection reads it from there.
# ---------------------------------------------------------------------------
medut_patch("${SOURCE_DIR}/include/re_sip.h"
[=[
int  sip_transp_add_ccert(struct sip *sip, const struct uri *uri,
			  const char *ccertfile);
]=]
[=[
int  sip_transp_add_ccert(struct sip *sip, const struct uri *uri,
			  const char *ccertfile);
/* Medut-patched: per-account server certificate verification.  Sets
 * *verify for a TLS/WSS connection to host (NULL if unnamed), and returns
 * true when an account claims host — false leaves the decision to what was
 * recorded for the address, *verify being the fallback. */
typedef bool (sip_transp_verify_h)(const char *host, bool *verify,
				   void *arg);
void sip_transp_set_verify_handler(struct sip *sip, sip_transp_verify_h *h,
				   void *arg);
]=]
"sip_transp_set_verify_handler() declaration")

medut_patch("${SOURCE_DIR}/src/sip/sip.h"
[=[
	uint8_t tos;
	enum sip_transp tp_def;
};
]=]
[=[
	uint8_t tos;
	enum sip_transp tp_def;
	/* Medut-patched: see sip_transp_set_verify_handler() */
	sip_transp_verify_h *medut_verifyh;
	void *medut_verify_arg;
	struct list medut_verifyl;  /* decisions by address and host */
};
]=]
"struct sip: verify handler")

medut_patch("${SOURCE_DIR}/src/sip/transp.c"
[=[
	enum sip_transp tp;
	struct websock_conn *websock_conn;
};
]=]
[=[
	enum sip_transp tp;
	struct websock_conn *websock_conn;
	bool medut_verify;  /* Medut-patched: server cert was verified */
};
]=]
"struct sip_conn: verification decision")

medut_patch("${SOURCE_DIR}/src/sip/transp.c"
[=[
static struct sip_conn *conn_find(struct sip *sip, const struct sa *paddr,
				  bool secure)
{
	struct le *le;

	le = list_head(hash_list(sip->ht_conn, sa_hash(paddr, SA_ALL)));

	for (; le; le = le->next) {

		struct sip_conn *conn = le->data;

		if (secure && !conn->sc)
			continue;

		if (!secure && conn->sc)
			continue;

		if (!sa_cmp(&conn->paddr, paddr, SA_ALL))
			continue;

		return conn;
	}
]=]
[=[
/* Medut-patched: per-account server certificate verification */
void sip_transp_set_verify_handler(struct sip *sip, sip_transp_verify_h *h,
				   void *arg)
{
	if (!sip)
		return;

	sip->medut_verifyh    = h;
	sip->medut_verify_arg = arg;
}


/* Medut-patched: a decision made for a claimed host, kept against the
 * address it was sent to. */
struct medut_verify_rec {
	struct le le;
	struct sa addr;
	char *host;
	bool verify;
};


static void medut_verify_rec_destructor(void *arg)
{
	struct medut_verify_rec *rec = arg;

	list_unlink(&rec->le);
	mem_deref(rec->host);
}


/* Medut-patched: whether a TLS/WSS connection to host at dst verifies the
 * server.  A host an account claims decides, and the decision is recorded
 * for dst; any other host (a Contact's IP address) takes what is recorded
 * for dst — verify if any recorded host there does — else the handler's
 * fallback.  Without a handler, libre's own behaviour: verify. */
static bool medut_conn_verify(struct sip *sip, const char *host,
			      const struct sa *dst)
{
	struct medut_verify_rec *rec = NULL;
	bool verify = true, claimed, recorded = false, any = false;
	struct le *le;

	if (!sip->medut_verifyh)
		return true;

	claimed = sip->medut_verifyh(host, &verify, sip->medut_verify_arg);

	for (le = sip->medut_verifyl.head; le; ) {
		struct medut_verify_rec *r = le->data;
		le = le->next;

		if (!sa_cmp(&r->addr, dst, SA_ALL))
			continue;

		if (str_isset(host) && 0 == str_casecmp(r->host, host)) {
			if (!claimed) {
				/* no account sends to this name any more */
				mem_deref(r);
				continue;
			}
			rec = r;
		}

		recorded = true;
		any |= r->verify;
	}

	if (claimed) {
		if (!rec) {
			rec = mem_zalloc(sizeof(*rec),
					 medut_verify_rec_destructor);
			if (rec && str_dup(&rec->host, host))
				rec = mem_deref(rec);
			if (rec) {
				rec->addr = *dst;
				list_append(&sip->medut_verifyl, &rec->le, rec);
			}
		}
		if (rec)
			rec->verify = verify;

		return verify;
	}

	return recorded ? any : verify;
}


static struct sip_conn *conn_find(struct sip *sip, const struct sa *paddr,
				  bool secure, bool verify)
{
	struct le *le;

	le = list_head(hash_list(sip->ht_conn, sa_hash(paddr, SA_ALL)));

	for (; le; le = le->next) {

		struct sip_conn *conn = le->data;

		if (secure && !conn->sc)
			continue;

		if (!secure && conn->sc)
			continue;

		if (!sa_cmp(&conn->paddr, paddr, SA_ALL))
			continue;

		/* Medut-patched: never share across verification settings */
		if (secure && conn->medut_verify != verify)
			continue;

		return conn;
	}
]=]
"conn_find: match the verification decision")

medut_patch("${SOURCE_DIR}/src/sip/transp.c"
[=[
static struct sip_conn *ws_conn_find(struct sip *sip, const struct sa *paddr,
				     enum sip_transp tp)
{
	struct le *le;
	(void) tp;

	le = list_head(hash_list(sip->ht_conn, sa_hash(paddr, SA_ALL)));

	for (; le; le = le->next) {

		struct sip_conn *conn = le->data;

		/* if (tp != conn->tp)
		   continue; */

		if (!sa_cmp(&conn->paddr, paddr, SA_ALL))
			continue;

		return conn;
	}
]=]
[=[
static struct sip_conn *ws_conn_find(struct sip *sip, const struct sa *paddr,
				     enum sip_transp tp, bool verify)
{
	struct le *le;
	(void) tp;

	le = list_head(hash_list(sip->ht_conn, sa_hash(paddr, SA_ALL)));

	for (; le; le = le->next) {

		struct sip_conn *conn = le->data;

		/* if (tp != conn->tp)
		   continue; */

		if (!sa_cmp(&conn->paddr, paddr, SA_ALL))
			continue;

		/* Medut-patched: never share across verification settings */
		if (conn->tp == SIP_TRANSP_WSS &&
		    conn->medut_verify != verify)
			continue;

		return conn;
	}
]=]
"ws_conn_find: match the verification decision")

medut_patch("${SOURCE_DIR}/src/sip/transp.c"
[=[
#ifndef USE_TLS
	(void) host;
#endif

	conn = conn_find(sip, dst, secure);
]=]
[=[
	bool verify = true;

#ifndef USE_TLS
	(void) host;
#endif

	/* Medut-patched: per-account server certificate verification */
	if (secure)
		verify = medut_conn_verify(sip, host, dst);

	conn = conn_find(sip, dst, secure, verify);
]=]
"conn_send: decide verification before picking a connection")

medut_patch("${SOURCE_DIR}/src/sip/transp.c"
[=[
		err |= tls_set_verify_server(conn->sc, host);
		if (err)
			goto out;
]=]
[=[
		/* Medut-patched: verify only when the account wants it */
		conn->medut_verify = verify;
		if (verify)
			err |= tls_set_verify_server(conn->sc, host);
		if (err)
			goto out;
]=]
"conn_send: verify the server only when asked to")

medut_patch("${SOURCE_DIR}/src/sip/transp.c"
[=[
	conn = ws_conn_find(sip, dst, tp);
]=]
[=[
	/* Medut-patched: per-account server certificate verification */
	bool verify = secure ? medut_conn_verify(sip, host, dst) : true;

	conn = ws_conn_find(sip, dst, tp, verify);
]=]
"ws_conn_send: decide verification before picking a connection")

medut_patch("${SOURCE_DIR}/src/sip/transp.c"
[=[
	re_printf("websock: connecting to '%s'\n", ws_uri);
]=]
[=[
	/* Medut-patched: websock_connect() makes its HTTP request with the
	 * decision set here; the request keeps it until its connection
	 * opens. */
	conn->medut_verify = verify;
	http_client_set_verify_next(transp->http_cli, verify);

	re_printf("websock: connecting to '%s'\n", ws_uri);
]=]
"ws_conn_send: pass the decision to the HTTP client")

medut_patch("${SOURCE_DIR}/include/re_http.h"
[=[
int http_client_disable_verify_server(struct http_cli *cli);
]=]
[=[
int http_client_disable_verify_server(struct http_cli *cli);
/* Medut-patched: whether requests made from now on verify the server */
void http_client_set_verify_next(struct http_cli *cli, bool verify);
]=]
"http_client_set_verify_next() declaration")

medut_patch("${SOURCE_DIR}/src/http/client.c"
[=[
	struct sa laddr6;
	size_t bufsize_max;
};
]=]
[=[
	struct sa laddr6;
	size_t bufsize_max;
	bool medut_noverify;  /* Medut-patched: http_client_set_verify_next */
};
]=]
"struct http_cli: per-connection verification")

medut_patch("${SOURCE_DIR}/src/http/client.c"
[=[
	bool secure;
	bool close;
	http_bodyh *bodyh;
};
]=]
[=[
	bool secure;
	bool close;
	http_bodyh *bodyh;
	bool medut_noverify;  /* Medut-patched: copied from the client */
};
]=]
"struct http_req: verification decision")

medut_patch("${SOURCE_DIR}/src/http/client.c"
[=[
	req->cli    = cli;
]=]
[=[
	req->cli    = cli;
	/* Medut-patched: fixed when the request is made, not when its
	 * connection opens — that can be after DNS, by which time the
	 * client may have been set for another connection. */
	req->medut_noverify = cli->medut_noverify;
]=]
"http_request: take the verification decision from the client")

medut_patch("${SOURCE_DIR}/src/http/client.c"
[=[
		if (req->cli->tlshn)
			err  = tls_set_verify_server(conn->sc,
					req->cli->tlshn);
		else
			err  = tls_set_verify_server(conn->sc, req->host);
]=]
[=[
		/* Medut-patched: see http_client_set_verify_next() */
		if (req->medut_noverify)
			err  = 0;
		else if (req->cli->tlshn)
			err  = tls_set_verify_server(conn->sc,
					req->cli->tlshn);
		else
			err  = tls_set_verify_server(conn->sc, req->host);
]=]
"conn_connect: skip verification when asked to")

medut_patch("${SOURCE_DIR}/src/http/client.c"
[=[
int http_client_disable_verify_server(struct http_cli *cli)
{
]=]
[=[
/* Medut-patched: whether the requests made from here on verify the server
 * on the connection they open.  Each request keeps the value it was made
 * with, so set it before each request it should apply to. */
void http_client_set_verify_next(struct http_cli *cli, bool verify)
{
	if (cli)
		cli->medut_noverify = !verify;
}


int http_client_disable_verify_server(struct http_cli *cli)
{
]=]
"http_client_set_verify_next()")

medut_patch("${SOURCE_DIR}/src/sip/sip.c"
[=[
	list_flush(&sip->transpl);
	list_flush(&sip->lsnrl);
]=]
[=[
	list_flush(&sip->transpl);
	list_flush(&sip->lsnrl);
	list_flush(&sip->medut_verifyl);  /* Medut-patched */
]=]
"sip destructor: free the recorded verification decisions")

# ---------------------------------------------------------------------------
# v14 (M16): sip/auth.c — tolerate ONE failed authentication attempt
#
# Stock libre fails a 401/407 challenge outright (EAUTH) when it is not
# marked stale.  A registrar that rejects the first response — a
# clock-skewed nonce, a realm the client answered slightly wrong — then
# never gets a second chance, and REGISTER fails until the next retry
# cycle.  Only a second consecutive failure (realm->nc == 2) is a hard
# refusal.  The normal REGISTER flow is unchanged: the first 401 arrives
# with nc == 1 and falls through to build the response.  (Recipe patch
# from the v6.4 reference AAR.)  Voice-neutral, registration robustness;
# CI has no SIP-auth test, so the phone test with a real registrar is
# the proof.
# ---------------------------------------------------------------------------
medut_patch("${SOURCE_DIR}/src/sip/auth.c"
[=[
	else {
		if (!pl_isset(&ch.stale) || pl_strcasecmp(&ch.stale, "true")) {
			err = EAUTH;
			goto out;
		}
]=]
[=[
	else {
		/* Medut-patched (v14, M16): tolerate ONE failed attempt
		 * (nc == 1) even when the challenge is not marked stale —
		 * a registrar that rejects the first response gets a
		 * second chance with a fresh challenge.  Only a second
		 * consecutive failure (nc == 2) is a hard refusal. */
		if ((!pl_isset(&ch.stale) || pl_strcasecmp(&ch.stale, "true")) &&
		    realm->nc == 2) {
			err = EAUTH;
			goto out;
		}
]=]
"sip/auth.c: tolerate one failed auth attempt (nc == 2)")
