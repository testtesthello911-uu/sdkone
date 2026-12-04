/* runtime_control_test.c — host proof for the runtime STUN/ICE/DNS setters
 * and the S-settings setters (outbound proxy, global TURN, keep-alive
 * interval, media encryption, prefer-IPv6).
 *
 * medut_set_stun_server() is global, next-call scope: the next call's
 * gather reads it live through bsdk_ice_servers_for_account().  This test
 * inits the engine, flips the server twice, and asserts the snapshot the
 * next gather would use follows each flip — and that clearing it leaves
 * no STUN entry.  medut_set_ice_enabled() / medut_set_dns_srv_failover() /
 * medut_set_rnnoise() have no snapshot to read back (their reads are per
 * call / per failover / per frame), so they are exercised for crash-freedom
 * and their log lines; the live gather check is CI's (host UDP send is not
 * available in this sandbox).
 *
 * The snapshot read runs on the test thread, not re_main — safe here only
 * because every setter above is dispatch_sync, so the write has landed
 * before the read.  Do not copy this pattern into production code.
 *
 * Exit 0 = PASS. No network, no Android. */
#include <stdio.h>
#include <string.h>
#include <medut.h>
#include "api/bsdk.h"

static void on_event(const medut_event_t *ev, void *userdata)
{
	(void)ev; (void)userdata;  /* the test reads state directly, not events */
}

static int snap_has_url(struct bsdk_ice_server_snap *snap, const char *url)
{
	uint32_t i;
	for (i = 0; i < snap->n; i++) {
		if (snap->v[i].url && strcmp(snap->v[i].url, url) == 0)
			return 1;
	}
	return 0;
}

int main(void)
{
	medut_config_t cfg;
	struct bsdk_ice_server_snap snap;
	int err, ok = 1;

	/* Pre-init: every runtime setter must be a safe no-op (the dispatch
	 * returns MEDUT_ERR_STATE with no queue to push to), never a crash. */
	medut_set_stun_server("stun:pre.example.com:19302");
	medut_set_ice_enabled(false);
	medut_set_dns_srv_failover(false);
	medut_set_rnnoise(false);
	medut_set_outbound_proxy("sip:proxy.example.com:5060");
	medut_set_turn_server("turn:turn.example.com:3478", "u", "p");
	medut_set_keepalive_interval_ms(30000);
	medut_set_prefer_ipv6(true);
	/* media_encryption is the one setter that reports state: pre-init
	 * it must return an error, never fake success. */
	if (medut_set_media_encryption(MEDUT_MEDIA_ENC_SDES) == 0) {
		printf("FAIL runtime.pre_init_media_enc: returned 0 pre-init\n");
		return 1;
	}
	printf("PASS runtime.pre_init_no_crash: setters before medut_init\n");

	medut_config_init(&cfg);
	cfg.log_level = 1;
	cfg.event_cb = on_event;
	/* medut_init needs a local SIP port: the CLI sets
	 * cfg.local_port = g_port from --port (15060 in the CI voice
	 * test); without it init fails with EINVAL. */
	cfg.local_port = 15060;
	err = medut_init(&cfg);
	if (err) {
		printf("FAIL runtime.init: medut_init: %d (%s)\n",
		       err, medut_strerror(err));
		return 1;
	}

	/* STUN A -> the next gather uses A. */
	medut_set_stun_server("stun:stun1.example.com:19302");
	err = bsdk_ice_servers_for_account(NULL, &snap);
	if (err) {
		printf("FAIL runtime.stun_a: snapshot: %d\n", err);
		ok = 0;
	} else {
		if (!snap_has_url(&snap, "stun:stun1.example.com:19302")) {
			printf("FAIL runtime.stun_a: snapshot has no stun1 (n=%u)\n",
			       snap.n);
			ok = 0;
		} else {
			printf("PASS runtime.stun_a: next gather uses stun1\n");
		}
		bsdk_ice_server_snap_clear(&snap);
	}

	/* STUN B -> the next gather uses B, and A is gone. */
	medut_set_stun_server("stun:stun2.example.com:19302");
	err = bsdk_ice_servers_for_account(NULL, &snap);
	if (err) {
		printf("FAIL runtime.stun_b: snapshot: %d\n", err);
		ok = 0;
	} else {
		if (!snap_has_url(&snap, "stun:stun2.example.com:19302")) {
			printf("FAIL runtime.stun_b: snapshot has no stun2 (n=%u)\n",
			       snap.n);
			ok = 0;
		} else if (snap_has_url(&snap, "stun:stun1.example.com:19302")) {
			printf("FAIL runtime.stun_b: snapshot still has stun1\n");
			ok = 0;
		} else {
			printf("PASS runtime.stun_b: next gather uses stun2, stun1 gone\n");
		}
		bsdk_ice_server_snap_clear(&snap);
	}

	/* Clear -> no STUN entry left (no TURN / ice_servers in this config). */
	medut_set_stun_server(NULL);
	err = bsdk_ice_servers_for_account(NULL, &snap);
	if (err) {
		printf("FAIL runtime.stun_clear: snapshot: %d\n", err);
		ok = 0;
	} else {
		if (snap.n != 0) {
			printf("FAIL runtime.stun_clear: snapshot still has %u server(s)\n",
			       snap.n);
			ok = 0;
		} else {
			printf("PASS runtime.stun_clear: no STUN server\n");
		}
		bsdk_ice_server_snap_clear(&snap);
	}

	/* The other runtime setters: no snapshot to read back — exercise them
	 * for crash-freedom (their log lines above are the observable). */
	medut_set_ice_enabled(false);
	medut_set_ice_enabled(true);
	medut_set_dns_srv_failover(false);
	medut_set_dns_srv_failover(true);
	/* Through the PUBLIC setter, and read back through the live atomic:
	 * the value the filter actually gates on. */
	medut_set_rnnoise(false);
	if (bsdk_ap_rnnoise_on()) {
		printf("FAIL runtime.rnnoise_off: atomic still on after medut_set_rnnoise(false)\n");
		ok = 0;
	} else {
		printf("PASS runtime.rnnoise_off: medut_set_rnnoise(false) -> atomic off\n");
	}
	medut_set_rnnoise(true);
	if (!bsdk_ap_rnnoise_on()) {
		printf("FAIL runtime.rnnoise_on: atomic still off after medut_set_rnnoise(true)\n");
		ok = 0;
	} else {
		printf("PASS runtime.rnnoise_on: medut_set_rnnoise(true) -> atomic on\n");
	}
	printf("PASS runtime.setters_no_crash: ice/dns/rnnoise toggled\n");

	/* ── The S-settings runtime setters (this pass).  dispatch_sync
	 * means each write has landed in g_bsdk.cfg before the setter
	 * returns, so the test thread can assert the stored values
	 * directly (same pattern as the snapshot reads above). ── */

	/* Outbound proxy: set, read back, clear. */
	medut_set_outbound_proxy("sip:proxy.example.com:5060");
	if (!g_bsdk.cfg.outbound_proxy ||
	    strcmp(g_bsdk.cfg.outbound_proxy, "sip:proxy.example.com:5060")) {
		printf("FAIL runtime.proxy_set: cfg='%s'\n",
		       g_bsdk.cfg.outbound_proxy ?
		       g_bsdk.cfg.outbound_proxy : "(null)");
		ok = 0;
	} else {
		printf("PASS runtime.proxy_set: next REGISTER uses the proxy\n");
	}
	medut_set_outbound_proxy(NULL);
	if (g_bsdk.cfg.outbound_proxy) {
		printf("FAIL runtime.proxy_clear: cfg still set\n");
		ok = 0;
	} else {
		printf("PASS runtime.proxy_clear: proxy cleared\n");
	}

	/* Global TURN: set with credentials -> the next gather's snapshot
	 * carries the TURN URL; clear -> it is gone. */
	medut_set_turn_server("turn:turn.example.com:3478", "tuser", "tpass");
	if (!g_bsdk.cfg.turn_server ||
	    strcmp(g_bsdk.cfg.turn_server, "turn:turn.example.com:3478") ||
	    !g_bsdk.cfg.turn_user ||
	    strcmp(g_bsdk.cfg.turn_user, "tuser")) {
		printf("FAIL runtime.turn_set: cfg server/user not stored\n");
		ok = 0;
	} else {
		printf("PASS runtime.turn_set: server + credentials stored\n");
	}
	err = bsdk_ice_servers_for_account(NULL, &snap);
	if (err) {
		printf("FAIL runtime.turn_snap: snapshot: %d\n", err);
		ok = 0;
	} else {
		if (!snap_has_url(&snap, "turn:turn.example.com:3478")) {
			printf("FAIL runtime.turn_snap: no TURN in snapshot (n=%u)\n",
			       snap.n);
			ok = 0;
		} else {
			printf("PASS runtime.turn_snap: next gather uses the TURN server\n");
		}
		bsdk_ice_server_snap_clear(&snap);
	}
	medut_set_turn_server(NULL, NULL, NULL);
	if (g_bsdk.cfg.turn_server || g_bsdk.cfg.turn_user) {
		printf("FAIL runtime.turn_clear: cfg still set\n");
		ok = 0;
	} else {
		printf("PASS runtime.turn_clear: TURN + credentials cleared\n");
	}

	/* Keep-alive interval: stored value is what the next probe arms. */
	medut_set_keepalive_interval_ms(45000);
	if (g_bsdk.cfg.keepalive_interval != 45000) {
		printf("FAIL runtime.keepalive_set: cfg=%u\n",
		       g_bsdk.cfg.keepalive_interval);
		ok = 0;
	} else {
		printf("PASS runtime.keepalive_set: next probe arms 45000 ms\n");
	}
	medut_set_keepalive_interval_ms(0);
	if (g_bsdk.cfg.keepalive_interval != 0) {
		printf("FAIL runtime.keepalive_off: cfg=%u\n",
		       g_bsdk.cfg.keepalive_interval);
		ok = 0;
	} else {
		printf("PASS runtime.keepalive_off: 0 disables the probe\n");
	}

	/* Media encryption: valid modes land; out-of-range is EINVAL and
	 * leaves the stored mode untouched. */
	if (medut_set_media_encryption(MEDUT_MEDIA_ENC_DTLS_SRTP) != 0 ||
	    g_bsdk.cfg.media_enc != MEDUT_MEDIA_ENC_DTLS_SRTP) {
		printf("FAIL runtime.media_enc_set: err or cfg wrong\n");
		ok = 0;
	} else {
		printf("PASS runtime.media_enc_set: next call uses DTLS-SRTP\n");
	}
	if (medut_set_media_encryption((medut_media_enc_t)99) == 0 ||
	    g_bsdk.cfg.media_enc != MEDUT_MEDIA_ENC_DTLS_SRTP) {
		printf("FAIL runtime.media_enc_einval: bad value accepted/stored\n");
		ok = 0;
	} else {
		printf("PASS runtime.media_enc_einval: out-of-range rejected\n");
	}
	medut_set_media_encryption(MEDUT_MEDIA_ENC_NONE);

	/* Prefer IPv6: stored for the next start. */
	medut_set_prefer_ipv6(true);
	if (!g_bsdk.cfg.prefer_ipv6) {
		printf("FAIL runtime.ipv6_set: cfg still false\n");
		ok = 0;
	} else {
		printf("PASS runtime.ipv6_set: prefer_ipv6 stored\n");
	}
	medut_set_prefer_ipv6(false);

	medut_shutdown();

	/* Post-shutdown: same safe no-op as pre-init (queue is gone). */
	medut_set_stun_server("stun:post.example.com:19302");
	medut_set_ice_enabled(false);
	medut_set_dns_srv_failover(false);
	medut_set_rnnoise(false);
	medut_set_outbound_proxy("sip:proxy.example.com:5060");
	medut_set_turn_server("turn:turn.example.com:3478", "u", "p");
	medut_set_keepalive_interval_ms(30000);
	medut_set_prefer_ipv6(true);
	if (medut_set_media_encryption(MEDUT_MEDIA_ENC_SDES) == 0) {
		printf("FAIL runtime.post_shutdown_media_enc: returned 0\n");
		ok = 0;
	}
	printf("PASS runtime.post_shutdown_no_crash: setters after medut_shutdown\n");

	printf("runtime_control_test: %s\n", ok ? "ALL PASSED" : "FAILED");
	return ok ? 0 : 1;
}
