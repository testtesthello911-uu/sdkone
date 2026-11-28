/* runtime_control_test.c — host proof for the runtime STUN/ICE/DNS setters.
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

	medut_shutdown();

	/* Post-shutdown: same safe no-op as pre-init (queue is gone). */
	medut_set_stun_server("stun:post.example.com:19302");
	medut_set_ice_enabled(false);
	medut_set_dns_srv_failover(false);
	medut_set_rnnoise(false);
	printf("PASS runtime.post_shutdown_no_crash: setters after medut_shutdown\n");

	printf("runtime_control_test: %s\n", ok ? "ALL PASSED" : "FAILED");
	return ok ? 0 : 1;
}
