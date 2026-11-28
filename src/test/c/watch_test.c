/* ss_watch_test.c — unit test for the hangup watcher (ss_watch.c).
 * No SIP, no network: the watcher runs on a stub ops table with a
 * fake clock (ss_watch_poll is called with explicit times). This proves
 * the DECISION logic deterministically; the loopback call test
 * (call_test.c phases 4-5) proves the real Medut ops on CI.
 *
 * Exit 0 = ALL PASSED.
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>

#include "ss_watch.h"

/* ---- stub ops ---- */
static struct {
	uint32_t rx;
	int onhold;
	int modify_count;
	int hangup_count;
	int loss;
	uint32_t jit_ms, rtt_ms;
} stub;

static int stub_modify(void *arg)
{
	(void)arg;
	stub.modify_count++;
	return 0;
}

static int stub_hangup(void *arg)
{
	(void)arg;
	stub.hangup_count++;
	return 0;
}

static int stub_rx(void *arg, uint32_t *rx)
{
	(void)arg;
	*rx = stub.rx;
	return 0;
}

static int stub_rtcp(void *arg, int *loss, uint32_t *jit_ms, uint32_t *rtt_ms)
{
	(void)arg;
	*loss = stub.loss;
	*jit_ms = stub.jit_ms;
	*rtt_ms = stub.rtt_ms;
	return 0;
}

static int stub_onhold(void *arg)
{
	(void)arg;
	return stub.onhold;
}

static const char *stub_call_id(void *arg)
{
	(void)arg;
	return "test-call-id-123";
}

static const struct ss_watch_ops stub_ops = {
	stub_modify, stub_hangup, stub_rx, stub_rtcp, stub_onhold, stub_call_id
};

/* ---- event capture ---- */
static int ev_count;
static int gone_count;
static int stats_count;
static int ev_last;
static char ev_text[256];

static void on_event(int ev, const char *text, void *arg)
{
	(void)arg;
	ev_count++;
	ev_last = ev;
	if (ev == SS_WATCH_EV_PEER_GONE)
		gone_count++;
	if (ev == SS_WATCH_EV_STATS)
		stats_count++;
	if (text) {
		strncpy(ev_text, text, sizeof(ev_text) - 1);
		ev_text[sizeof(ev_text) - 1] = '\0';
	}
	else
		ev_text[0] = '\0';
}

static int passed = 0, failed = 0;

static void check(const char *name, int ok, const char *detail)
{
	if (ok) {
		passed++;
		printf("PASS %s%s%s\n", name, detail ? " - " : "",
		       detail ? detail : "");
	}
	else {
		failed++;
		printf("FAIL %s%s%s\n", name, detail ? " - " : "",
		       detail ? detail : "");
	}
}

static void reset_stub(void)
{
	memset(&stub, 0, sizeof(stub));
	stub.rx = 100;
	ev_count = 0;
	gone_count = 0;
	stats_count = 0;
	ev_last = 0;
	ev_text[0] = '\0';
}

int main(void)
{
	struct ss_watch_config cfg;
	struct ss_watch *w;

	/* 1. config validation */
	cfg.enabled = 1; cfg.refresh_ms = 20000; cfg.quiet_ms = 3500; cfg.ack_ms = 9000;
	check("config.valid", ss_watch_config_validate(&cfg) == 0, NULL);
	cfg.refresh_ms = 1000;
	check("config.refresh_too_small", ss_watch_config_validate(&cfg) != 0, NULL);
	cfg.refresh_ms = 120001;
	check("config.refresh_too_big", ss_watch_config_validate(&cfg) != 0, NULL);
	cfg.refresh_ms = 20000; cfg.quiet_ms = 100;
	check("config.quiet_too_small", ss_watch_config_validate(&cfg) != 0, NULL);
	cfg.quiet_ms = 3500; cfg.ack_ms = 1000;
	check("config.ack_too_small", ss_watch_config_validate(&cfg) != 0, NULL);
	cfg.ack_ms = 9000;
	check("config.set_get",
	      ss_watch_config_set(&cfg) == 0 &&
	      ss_watch_config_get(&cfg) == 0 &&
	      cfg.refresh_ms == 20000 && cfg.quiet_ms == 3500 && cfg.ack_ms == 9000,
	      NULL);

	/* 2. silence -> refresh -> no answer in 9 s -> PEER_GONE -> hangup -> backup */
	reset_stub();
	w = ss_watch_create(&stub_ops, NULL, on_event, NULL);
	check("watch.create", w != NULL, NULL);
	ss_watch_start(w, 0);
	/* rx frozen at 100 from t=0 */
	ss_watch_poll(w, 1000); ss_watch_poll(w, 2000); ss_watch_poll(w, 3000);
	check("silence.no_refresh_before_quiet", stub.modify_count == 0, NULL);
	ss_watch_poll(w, 3500);
	check("silence.refresh_at_quiet", stub.modify_count == 1, NULL);
	ss_watch_poll(w, 5000);
	check("silence.no_gone_before_ack", stub.hangup_count == 0 && gone_count == 0, NULL);
	/* refresh sent at 3500, ack deadline 3500+9000=12500 */
	ss_watch_poll(w, 12499);
	check("silence.no_gone_before_deadline", stub.hangup_count == 0, NULL);
	ss_watch_poll(w, 12500);
	check("silence.peer_gone_at_ack_deadline",
	      stub.hangup_count == 1 && gone_count == 1 && ev_last == SS_WATCH_EV_PEER_GONE, ev_text);
	/* backup hangup 1.5 s later */
	ss_watch_poll(w, 13999);
	check("silence.no_backup_before_1500", stub.hangup_count == 1, NULL);
	ss_watch_poll(w, 14000);
	check("silence.backup_hangup", stub.hangup_count == 2, NULL);
	ss_watch_notify_closed(w);
	ss_watch_poll(w, 20000);
	check("silence.no_more_after_close", stub.hangup_count == 2, NULL);
	ss_watch_destroy(w);

	/* 3. refresh ack clears the pending refresh; live RTP after that
	 * means no further refresh until the 20 s periodic one. */
	reset_stub();
	w = ss_watch_create(&stub_ops, NULL, on_event, NULL);
	ss_watch_start(w, 0);
	ss_watch_poll(w, 3500);
	check("ack.refresh_sent", stub.modify_count == 1, NULL);
	ss_watch_notify_remote_sdp(w, 4000);
	{
		uint64_t t;
		for (t = 5000; t <= 23000; t += 1000) {
			stub.rx += 50;  /* live RTP: silence probe stays quiet */
			ss_watch_poll(w, t);
		}
	}
	check("ack.no_second_refresh_before_periodic", stub.modify_count == 1, NULL);
	stub.rx += 50;
	ss_watch_poll(w, 23500);  /* last refresh 3500 + 20000 */
	check("ack.periodic_refresh_at_20s", stub.modify_count == 2, NULL);
	check("ack.no_false_gone", stub.hangup_count == 0 && gone_count == 0, NULL);
	ss_watch_destroy(w);

	/* 4. live call: RTP flowing, periodic refresh every 20 s, acked,
	 * never a false PEER_GONE. */
	reset_stub();
	w = ss_watch_create(&stub_ops, NULL, on_event, NULL);
	ss_watch_start(w, 0);
	{
		uint64_t t;
		for (t = 1000; t <= 25000; t += 1000) {
			stub.rx += 50;  /* ~50 RTP packets per second */
			ss_watch_poll(w, t);
			if (stub.modify_count == 1) {
				/* answer the re-INVITE at once */
				ss_watch_notify_remote_sdp(w, t);
				stub.modify_count = 1;  /* keep count, ack cleared */
			}
		}
	}
	check("live.periodic_refresh_once", stub.modify_count == 1, NULL);
	check("live.no_false_gone", stub.hangup_count == 0 && gone_count == 0, NULL);
	ss_watch_destroy(w);

	/* 5. hold pauses the probe; resuming restarts the quiet clock. */
	reset_stub();
	w = ss_watch_create(&stub_ops, NULL, on_event, NULL);
	ss_watch_start(w, 0);
	ss_watch_poll(w, 3000);
	ss_watch_set_onhold(w, 1, 3000);
	ss_watch_poll(w, 6000);
	ss_watch_poll(w, 10000);
	check("hold.no_refresh_while_held", stub.modify_count == 0, NULL);
	ss_watch_set_onhold(w, 0, 10000);
	ss_watch_poll(w, 13000);
	check("hold.no_refresh_right_after_resume", stub.modify_count == 0, NULL);
	ss_watch_poll(w, 13500);
	check("hold.refresh_quiet_after_resume", stub.modify_count == 1, NULL);
	ss_watch_destroy(w);

	/* 6. network change: no verdicts for 6 s. */
	reset_stub();
	w = ss_watch_create(&stub_ops, NULL, on_event, NULL);
	ss_watch_start(w, 0);
	ss_watch_poll(w, 3000);
	ss_watch_net_changed(w, 3000);
	ss_watch_poll(w, 8000);
	check("net.no_refresh_during_grace", stub.modify_count == 0, NULL);
	ss_watch_poll(w, 10000);
	check("net.no_refresh_right_after_grace", stub.modify_count == 0, NULL);
	ss_watch_poll(w, 12500);
	check("net.refresh_quiet_after_grace", stub.modify_count == 1, NULL);
	ss_watch_destroy(w);

	/* 7. BYE on trace: 300 ms grace, then hangup if still up. */
	reset_stub();
	w = ss_watch_create(&stub_ops, NULL, on_event, NULL);
	ss_watch_start(w, 0);
	ss_watch_notify_bye(w, 2000);
	ss_watch_poll(w, 2200);
	check("bye.no_hangup_inside_grace", stub.hangup_count == 0, NULL);
	ss_watch_poll(w, 2300);
	check("bye.hangup_after_300ms",
	      stub.hangup_count == 1 && gone_count == 1 && ev_last == SS_WATCH_EV_PEER_GONE, ev_text);
	ss_watch_destroy(w);

	/* 8. 481 to an in-dialog INVITE: close at once. */
	reset_stub();
	w = ss_watch_create(&stub_ops, NULL, on_event, NULL);
	ss_watch_start(w, 0);
	ss_watch_notify_sip_failure(w, 481, 1000);
	check("sip481.immediate_gone",
	      stub.hangup_count == 1 && gone_count == 1 && ev_last == SS_WATCH_EV_PEER_GONE, ev_text);
	ss_watch_destroy(w);

	/* 9. CALL_STATS every 2 s. */
	reset_stub();
	stub.loss = 3; stub.jit_ms = 7; stub.rtt_ms = 42;
	w = ss_watch_create(&stub_ops, NULL, on_event, NULL);
	ss_watch_start(w, 0);
	ss_watch_poll(w, 1000);
	check("stats.none_before_2s", stats_count == 0, NULL);
	ss_watch_poll(w, 2000);
	check("stats.emitted_at_2s",
	      stats_count == 1 && ev_last == SS_WATCH_EV_STATS &&
	      strcmp(ev_text, "loss=3;jitter=7;rtt=42") == 0, ev_text);
	ss_watch_destroy(w);

	printf("ss_watch_test: %d passed, %d failed\n", passed, failed);
	return failed == 0 ? 0 : 1;
}
