/**
 * @file core.c  Singleton lifecycle — medut_init / medut_shutdown
 */

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#endif
#include "bsdk.h"

/* ── Global singleton ────────────────────────────────────────────────────── */

struct bsdk_ctx g_bsdk;

#define MEDUT_EV_QUEUE_MAX 4096

/* Cached result of getenv("MEDUT_DEBUG_INIT"); set on first call. */
int bsdk_trace_enabled(void)
{
	static int cached = -1;
	if (cached == -1) {
		const char *v = getenv("MEDUT_DEBUG_INIT");
		cached = (v && *v && *v != '0') ? 1 : 0;
	}
	return cached;
}

/* ── Deep-copy helpers ───────────────────────────────────────────────────── */

char *bsdk_strdup(const char *s)
{
	if (!s) return NULL;
	size_t len = strlen(s);
	char *dup = mem_alloc(len + 1, NULL);
	if (dup) {
		memcpy(dup, s, len + 1);
	}
	return dup;
}


static char **bsdk_strdup_strv(const char * const *src)
{
	if (!src) return NULL;
	size_t count = 0;
	while (src[count]) count++;
	char **dst = mem_alloc((count + 1) * sizeof(char *), NULL);
	if (!dst) return NULL;
	for (size_t i = 0; i < count; i++) {
		dst[i] = bsdk_strdup(src[i]);
		if (!dst[i]) {
			for (size_t j = 0; j < i; j++) mem_deref(dst[j]);
			mem_deref(dst);
			return NULL;
		}
	}
	dst[count] = NULL;
	return dst;
}

static void bsdk_free_strv(char **arr)
{
	if (!arr) return;
	for (size_t i = 0; arr[i]; i++)
		mem_deref(arr[i]);
	mem_deref(arr);
}

void bsdk_cfg_deep_copy(medut_config_t *dst, const medut_config_t *src,
                         struct bsdk_ctx *ctx)
{
	memcpy(dst, src, sizeof(*src));

	ctx->cfg_local_ip         = bsdk_strdup(src->local_ip);
	ctx->cfg_sip_domain       = bsdk_strdup(src->sip_domain);
	ctx->cfg_server_url       = bsdk_strdup(src->server_url);
	ctx->cfg_server_host      = bsdk_strdup(src->server_host);
	ctx->cfg_outbound_proxy   = bsdk_strdup(src->outbound_proxy);
	ctx->cfg_ca_cert_path     = bsdk_strdup(src->ca_cert_path);
	ctx->cfg_client_cert      = bsdk_strdup(src->client_cert);
	ctx->cfg_client_key       = bsdk_strdup(src->client_key);
	ctx->cfg_sni_hostname     = bsdk_strdup(src->sni_hostname);
	ctx->cfg_user_agent       = bsdk_strdup(src->user_agent);
	ctx->cfg_ws_origin        = bsdk_strdup(src->ws_origin);
	ctx->cfg_ws_extra_headers = bsdk_strdup_strv(src->ws_extra_headers);
	ctx->cfg_stun_server      = bsdk_strdup(src->stun_server);
	ctx->cfg_turn_server      = bsdk_strdup(src->turn_server);
	ctx->cfg_turn_user        = bsdk_strdup(src->turn_user);
	ctx->cfg_turn_pass        = bsdk_strdup(src->turn_pass);
	ctx->cfg_pcap_path        = bsdk_strdup(src->pcap_path);
	ctx->cfg_tmp_dir          = bsdk_strdup(src->tmp_dir);
	(void)bsdk_ice_servers_copy(&ctx->cfg_ice_srvv, &ctx->cfg_ice_srv_api,
	                            &ctx->cfg_ice_srvc, src->ice_servers,
	                            src->ice_server_count);

	dst->local_ip         = ctx->cfg_local_ip;
	dst->sip_domain       = ctx->cfg_sip_domain;
	dst->server_url       = ctx->cfg_server_url;
	dst->server_host      = ctx->cfg_server_host;
	dst->outbound_proxy   = ctx->cfg_outbound_proxy;
	dst->ca_cert_path     = ctx->cfg_ca_cert_path;
	dst->client_cert      = ctx->cfg_client_cert;
	dst->client_key       = ctx->cfg_client_key;
	dst->sni_hostname     = ctx->cfg_sni_hostname;
	dst->user_agent       = ctx->cfg_user_agent;
	dst->ws_origin        = ctx->cfg_ws_origin;
	dst->ws_extra_headers = (const char **)ctx->cfg_ws_extra_headers;
	dst->stun_server      = ctx->cfg_stun_server;
	dst->turn_server      = ctx->cfg_turn_server;
	dst->turn_user        = ctx->cfg_turn_user;
	dst->turn_pass        = ctx->cfg_turn_pass;
	dst->pcap_path        = ctx->cfg_pcap_path;
	dst->tmp_dir          = ctx->cfg_tmp_dir;
	dst->ice_servers      = ctx->cfg_ice_srv_api;
	dst->ice_server_count = ctx->cfg_ice_srvc;
}

void bsdk_cfg_deep_free(struct bsdk_ctx *ctx)
{
	bsdk_ice_servers_free(&ctx->cfg_ice_srvv, &ctx->cfg_ice_srv_api,
	                      &ctx->cfg_ice_srvc);
	ctx->cfg.ice_servers = NULL;
	ctx->cfg.ice_server_count = 0;
	mem_deref(ctx->cfg_local_ip);         ctx->cfg_local_ip = NULL;
	mem_deref(ctx->cfg_sip_domain);       ctx->cfg_sip_domain = NULL;
	mem_deref(ctx->cfg_server_url);       ctx->cfg_server_url = NULL;
	mem_deref(ctx->cfg_server_host);      ctx->cfg_server_host = NULL;
	mem_deref(ctx->cfg_outbound_proxy);   ctx->cfg_outbound_proxy = NULL;
	mem_deref(ctx->cfg_ca_cert_path);     ctx->cfg_ca_cert_path = NULL;
	mem_deref(ctx->cfg_client_cert);      ctx->cfg_client_cert = NULL;
	mem_deref(ctx->cfg_client_key);       ctx->cfg_client_key = NULL;
	mem_deref(ctx->cfg_sni_hostname);     ctx->cfg_sni_hostname = NULL;
	mem_deref(ctx->cfg_user_agent);       ctx->cfg_user_agent = NULL;
	mem_deref(ctx->cfg_ws_origin);        ctx->cfg_ws_origin = NULL;
	bsdk_free_strv(ctx->cfg_ws_extra_headers); ctx->cfg_ws_extra_headers = NULL;
	mem_deref(ctx->cfg_stun_server);      ctx->cfg_stun_server = NULL;
	mem_deref(ctx->cfg_turn_server);      ctx->cfg_turn_server = NULL;
	mem_deref(ctx->cfg_turn_user);        ctx->cfg_turn_user = NULL;
	mem_deref(ctx->cfg_turn_pass);        ctx->cfg_turn_pass = NULL;
	mem_deref(ctx->cfg_pcap_path);        ctx->cfg_pcap_path = NULL;
	mem_deref(ctx->cfg_tmp_dir);          ctx->cfg_tmp_dir   = NULL;
}

/* ── medut_config_init ─────────────────────────────────────────────────── */

void medut_config_init(medut_config_t *cfg)
{
	if (!cfg)
		return;
	memset(cfg, 0, sizeof(*cfg));
	cfg->version     = MEDUT_CONFIG_VERSION;
	cfg->struct_size = sizeof(medut_config_t);

	cfg->transport             = MEDUT_TRANSPORT_UDP;
	cfg->verify_server         = true;
	cfg->reg_expires           = 3600;
	cfg->reg_refresh_pct       = 75;
	cfg->keepalive_interval    = 30000;
	cfg->reg_retry_initial_ms  = 2000;
	cfg->reg_retry_max_ms      = 300000;
	cfg->reg_retry_backoff     = 2.0f;
	cfg->reg_retry_jitter      = 0.2f;
	cfg->sip_t1_ms             = 500;
	cfg->sip_t2_ms             = 4000;
	cfg->sip_timer_b_ms        = 32000;
	cfg->ice_gathering_timeout_ms = 2000;
	cfg->sip_timer_f_ms        = 32000;
	cfg->session_timer_enabled = true;
	cfg->session_expires_s     = 1800;
	cfg->session_min_se_s      = 90;
	cfg->mos_method            = MEDUT_MOS_EMODEL;
	cfg->log_level             = 1;
	cfg->rtcp_mux              = true;
	/* SoftStudio patch #15 (2026-11-25): the init echo backend.  The
	 * backend is fixed at init — SUPPRESSOR <-> WEBRTC cannot switch
	 * at runtime (medut_set_aec_mode allows only OFF <-> init-mode),
	 * so the default must already be WEBRTC when the APM is in the
	 * build, or the APM never runs in a SoftStudio call (the mobile
	 * profile used to default to SUPPRESSOR and the desktop-only
	 * guards in processing.c/audio.c rejected WEBRTC outright).
	 * Without the APM the default stays SUPPRESSOR. */
#ifdef MEDUT_HAS_WEBRTC_AEC
	cfg->aec_mode              = MEDUT_AEC_WEBRTC;
#else
	cfg->aec_mode              = MEDUT_AEC_SUPPRESSOR;
#endif
	cfg->aec_suppression_level = 1.0f;
	/* Activate the platform audio session at init (iOS only). CallKit apps
	 * must set this to false — see the field docs. */
	cfg->platform_audio_activate = true;
	cfg->opus.complexity       = -1;
	/* v14: Opus 64k default (was 32k).  Where Opus speech quality levels
	 * off: PESQ-WB 4.53, against 4.56 at the 50-99 kbps it picks by
	 * itself.  Also the adaptive ceiling (adapt_max_bitrate), so a call
	 * starts where it can return to, and a sudden bandwidth drop costs
	 * less before the first RTCP report.  R1 ("64k audio" v6.4) ran
	 * opus_bitrate 64000; the app tier (Pz3k opusTarget) caps at 64k
	 * Wi-Fi / 48k mobile, so the engine default must not sit below it. */
	cfg->opus.bitrate          = 64000;
	/* Ask the peer for in-band FEC.  Our own redundancy then follows the
	 * loss it reports (adapt.c) while opus_expected_loss_pct stays 0. */
	cfg->opus.fec              = true;
	/* v14 (C7): FEC floor 12% by default (was 0 = no floor), clamped
	 * to 25% at medut_init and in the runtime setter.  A floor never
	 * turns FEC on by itself — on a clean link the level stays 0 — it
	 * only lifts the level while FEC is already active, so a lossy
	 * link never drops to a token redundancy that repairs nothing. */
	cfg->opus_fec_min_pct       = 12;
	/* opus_expected_loss_pct defaults to 0 from memset: FEC switched
	 * with the link. */
	/* mic_gain_db and speaker_gain_db default to 0.0f (unity) from memset */

	/* Degraded-link handling.  Stats polling is on by default because
	 * everything below reads from it: with stats_interval_ms at 0 the stack
	 * does not even accumulate RTCP, so quality alerts, media-stall
	 * detection and bitrate adaptation all silently do nothing.  The three
	 * alert thresholds are set to the values the field docs recommend.
	 *
	 * rtp_timeout_s stays 0 — ending a call is destructive and belongs to
	 * the app.  media_stall_ms gives the same information without it. */
	cfg->stats_interval_ms     = 2000;
	cfg->mos_alert_threshold   = 3.5f;
	cfg->loss_alert_threshold  = 5.0f;
	cfg->jitter_alert_threshold = 40.0f;
	cfg->media_stall_ms        = 4000;
	cfg->keepalive_reregister  = true;
	cfg->dns_srv_failover      = true;
	/* v14 (H-S1-1/D1): RNNoise defaults OFF (mode 0).  The user's
	 * standing rule, and the reference smooth build forced the mic
	 * cleaner off; the app turns it on only when the user asks
	 * (setRnnoise(true) -> encode-only mode 1). */
	cfg->rnnoise               = false;
	/* v14 (C8): G.711 legs run the DSP chain at 48 kHz by default. */
	cfg->transcode             = true;
	/* v14 (S1-2): RTP port range; 0/0 in the config means the
	 * default 1024..49152 (applied in media/config.c). */
	cfg->rtp_min_port          = 0;
	cfg->rtp_max_port          = 0;
	cfg->adaptive_bitrate      = true;
	/* v14: the adaptation floor is 20000 (was 12000).  At 12k the
	 * in-band FEC cannot be coded at all (adapt.c: BSDK_FEC_MIN_BR),
	 * so backing off for loss switched off the one thing that repairs
	 * it; 20k is the lowest rate libopus still codes FEC at.  The
	 * ceiling follows the Opus default: 64000 (was 32000), so the
	 * ladder can return to the negotiated rate. */
	cfg->adapt_min_bitrate     = 20000;
	cfg->adapt_max_bitrate     = 64000;
	cfg->adapt_loss_down_pct   = 5.0f;
	cfg->adapt_loss_up_pct     = 1.0f;
	cfg->adapt_recover_ticks   = 5;
	/* v14 (G5, S1-A4): driver buffer latency, the refzip Pz3k
	 * sndPlayLatency 160 / sndRecLatency 100 ms.  See the field docs
	 * in medut.h — play depth is mouth-to-ear delay, capture depth
	 * is headroom. */
	cfg->audio_play_latency_ms = 160;
	cfg->audio_rec_latency_ms  = 100;
	/* rtp_timeout_s, opus_expected_loss_pct (= switched with the link) and
	 * net_ice_handover (= BEST_EFFORT) all default to 0/false from memset */

	/* Network handover — poll as a safety net on platforms with no OS
	 * connectivity callback; mobile apps should set this to 0 and drive
	 * medut_network_changed() from ConnectivityManager / NWPathMonitor. */
	cfg->net_monitor_interval_s = 10;
	cfg->net_settle_ms          = 1500;
	cfg->net_reinvite_calls     = true;
	cfg->net_verify_ms          = 4000;
	cfg->net_max_attempts       = 6;
	/* net_hangup_on_migration_failure defaults to false from memset */
}

/* ── Platform temp-dir helper ────────────────────────────────────────────── */

static void bsdk_resolve_tmpdir(const char *override, char *buf, size_t sz)
{
	if (override && *override) {
		str_ncpy(buf, override, sz);
		return;
	}
#if defined(_WIN32)
	DWORD n = GetTempPath((DWORD)sz, buf);
	if (n > 0 && n < (DWORD)sz)
		return;
	str_ncpy(buf, "C:\\Temp", sz);
#else
	/* $TMPDIR is set by iOS for the app sandbox and may be set on Android */
	const char *t = getenv("TMPDIR");
	str_ncpy(buf, (t && *t) ? t : "/tmp", sz);
#endif
}

/* ── medut_init ────────────────────────────────────────────────────────── */

int medut_init(const medut_config_t *cfg)
{
	int err;

	if (!cfg || !cfg->event_cb)
		return MEDUT_ERR_INVAL;
	if (cfg->version != MEDUT_CONFIG_VERSION)
		return MEDUT_ERR_INVAL;
	if (cfg->struct_size != sizeof(medut_config_t))
		return MEDUT_ERR_INVAL;
	if (cfg->audio_codec_count < 0 || cfg->audio_codec_count > 8)
		return MEDUT_ERR_INVAL;
	if (cfg->audio_codec_name_count < 0 || cfg->audio_codec_name_count > 8)
		return MEDUT_ERR_INVAL;

	static bool once = false;
	if (!once) {
		once = true;
		mtx_init(&g_bsdk.lock, mtx_plain);
	}

	mtx_lock(&g_bsdk.lock);

	if (g_bsdk.initialized) {
		mtx_unlock(&g_bsdk.lock);
		return MEDUT_ERR_ALREADY;
	}

	BSDK_TRACE("[bsdk] step 1: deep_copy\n");
	bsdk_cfg_deep_copy(&g_bsdk.cfg, cfg, &g_bsdk);

	/* Clamp the FEC floor to the top band: a floor above 25% is the
	 * same 25%.  (The runtime setter clamps the same way.) */
	if (g_bsdk.cfg.opus_fec_min_pct > 25u)
		g_bsdk.cfg.opus_fec_min_pct = 25u;

	/* v14: a failed network migration must never hang up a call.
	 * net_hangup_on_migration_failure is forced false here, in the JNI
	 * config conversion, and in medut_network_set_handover_policy():
	 * a call that survives on a degraded path is worth more than a
	 * clean teardown, and the re-INVITE retry (net_max_attempts) is the
	 * recovery.  A caller that explicitly asks for hangup-on-failure
	 * gets a log line and silence instead of a hangup. */
	if (g_bsdk.cfg.net_hangup_on_migration_failure) {
		MDT_INFO("Medut: net_hangup_on_migration_failure forced off "
			 "(v14: migration failure never hangs up)\n");
		g_bsdk.cfg.net_hangup_on_migration_failure = false;
	}

	list_init(&g_bsdk.ev_queue);
	list_init(&g_bsdk.accounts);
	g_bsdk.ev_queue_max = MEDUT_EV_QUEUE_MAX;
	g_bsdk.ev_queue_len = 0;
	mtx_init(&g_bsdk.ev_lock, mtx_plain);
	cnd_init(&g_bsdk.ev_cond);
	cnd_init(&g_bsdk.ev_idle_cond);
	g_bsdk.ev_delivering = false;
	mtx_init(&g_bsdk.acct_lock, mtx_plain);
	mtx_init(&g_bsdk.pcap_lock, mtx_plain);
	bsdk_call_global_init();

	BSDK_TRACE("[bsdk] step 2: log_init\n");
	err = bsdk_log_init();
	if (err)
		goto fail;

	BSDK_TRACE("[bsdk] step 3: libre_init\n");
	err = libre_init();
	if (err)
		goto fail;

	BSDK_TRACE("[bsdk] step 4: conf_path\n");
	/* A private working directory: the engine keeps its state there (the
	 * instance UUID WSS/outbound needs) and never reads a user's softphone
	 * config.  All SDK configuration comes from medut_config_t. */
	char confdir[640];
	{
		char _tmpbase[512];
		bsdk_resolve_tmpdir(g_bsdk.cfg.tmp_dir, _tmpbase, sizeof(_tmpbase));
		(void)re_snprintf(confdir, sizeof(confdir), "%s/.medut", _tmpbase);
		(void)fs_mkdir(confdir, 0700);

		/* No CAfile means an empty X509_STORE: libre never calls
		 * SSL_CTX_set_default_verify_paths(), so unless the app named
		 * a bundle every TLS/WSS handshake fails verification with
		 * "unable to get local issuer certificate" (surfacing as
		 * "Register: Protocol error [100]").  Fall back to whatever
		 * the platform can offer — see platform/<os>/ca_*.c. */
		if (!g_bsdk.cfg.ca_cert_path)
			g_bsdk.cfg.ca_cert_path =
				bsdk_platform_ca_bundle(confdir);
	}

	BSDK_TRACE("[bsdk] step 5: engine init\n");
	err = mdt_stack_init(confdir);
	BSDK_TRACE("[bsdk] step 5 done: err=%d\n", err);
	if (err)
		goto fail;

	BSDK_TRACE("[bsdk] step 6: dns_init\n");
	err = bsdk_dns_init();
	if (err)
		goto fail;

	BSDK_TRACE("[bsdk] step 7: engine SIP init\n");
	err = mdt_sip_init();
	if (err)
		goto fail;

	BSDK_TRACE("[bsdk] step 8: event_init\n");
	err = bsdk_event_init();
	if (err)
		goto fail;

	if (g_bsdk.cfg.trace_sip) {
		err = bsdk_trace_init();
		if (err)
			goto fail;
	}

	BSDK_TRACE("[bsdk] step 9: engine media init\n");
	err = mdt_media_init();
	if (err)
		goto fail;
	BSDK_TRACE("[bsdk] step 9 done\n");

	/* After the engine's media init (its media-NAT registry exists) and
	 * before any account can ask for medianat "ice": register Medut's own
	 * ICE agent. */
	if (bsdk_ice_module_init() == 0)
		BSDK_TRACE("[bsdk] step 9b: medut-ice media-NAT registered\n");

	/* Platform audio session setup (iOS AVAudioSession; no-op elsewhere).
	 * Non-fatal: a session category the OS refuses right now (e.g. during
	 * a CallKit-owned activation) still leaves the stack usable. */
	if (bsdk_platform_audio_init(g_bsdk.cfg.platform_audio_activate))
		MDT_WARN("Medut: platform audio init failed\n");

	BSDK_TRACE("[bsdk] step 10: audio_processing_init\n");
	bsdk_audio_processing_init(g_bsdk.cfg.ns, g_bsdk.cfg.agc,
	                           g_bsdk.cfg.aec_mode,
	                           g_bsdk.cfg.aec_suppression_level,
	                           g_bsdk.cfg.mic_gain_db,
	                           g_bsdk.cfg.speaker_gain_db,
	                           g_bsdk.cfg.rnnoise);
	bsdk_tap_global_init();

	if (g_bsdk.cfg.pcap_path) {
		err = bsdk_pcap_open(g_bsdk.cfg.pcap_path);
		if (err)
			goto fail;
	}

	if (g_bsdk.cfg.stats_interval_ms > 0) {
		err = bsdk_stats_init();
		if (err)
			goto fail;
	}

	BSDK_TRACE("[bsdk] step 13: netmon_init\n");
	err = bsdk_netmon_init();
	if (err)
		goto fail;

	BSDK_TRACE("[bsdk] step 14: re_loop_start\n");
	err = bsdk_re_loop_start();
	if (err)
		goto fail;

	BSDK_TRACE("[bsdk] step 15: done\n");
	g_bsdk.initialized = true;
	mtx_unlock(&g_bsdk.lock);
	return MEDUT_OK;

fail:
	BSDK_TRACE("[bsdk] fail: cleanup start\n");
	MDT_WARN("Medut: init failed: %m\n", err);
	bsdk_re_loop_stop();
	bsdk_netmon_close();
	bsdk_call_setup_watch_close();
	bsdk_stats_close();
	bsdk_trace_close();
	bsdk_event_close();
	mdt_ua_close_all();
	bsdk_call_global_reset();
	/* Before the engine's media close: a retry re-registers the engine's
	 * own filters (auconv/auresamp), and ours must go back in after them,
	 * not stay linked ahead. */
	bsdk_audio_processing_close();
	bsdk_ice_module_close();
	mdt_media_close();   /* see medut_shutdown(): a retry of init must reload */
	bsdk_dns_close();
	mdt_stack_close();
	libre_close();
	bsdk_log_close();
	bsdk_pcap_close();
	bsdk_cfg_deep_free(&g_bsdk);
	memset(&g_bsdk, 0, sizeof(g_bsdk));
	mtx_unlock(&g_bsdk.lock);
	return err ? err : MEDUT_ERR_STATE;
}

/* ── Runtime STUN / ICE / DNS ──────────────────────────────────────────────
 *
 * Global, next-call scope: the values land in g_bsdk.cfg on the re thread
 * (dispatched, like the audio setters in audio.c), and every call-setup
 * reads them live — account.c reads cfg->ice_enabled per call, the STUN /
 * TURN lists are re-read per gather via bsdk_ice_servers_for_account(),
 * and dns_srv_failover is read live at failover time.  Calls already up
 * keep the servers they gathered from; only the next call (or an ICE
 * restart's re-gather) sees the change.
 *
 * The legacy single-server field only: when a global or per-account
 * ice_servers list is configured it wins over stun_server (see
 * bsdk_ice_servers_for_account).  An empty string clears the server. */

typedef struct {
	const char *server;  /* caller-owned; dispatch_sync blocks the caller */
} set_stun_ctx_t;

static void set_stun_fn(void *arg)
{
	set_stun_ctx_t *ctx = arg;
	const char *s = ctx->server;

	/* The deep copy owns the string; the config pointer follows it. */
	mem_deref(g_bsdk.cfg_stun_server);
	g_bsdk.cfg_stun_server = (s && s[0]) ? bsdk_strdup(s) : NULL;
	g_bsdk.cfg.stun_server = g_bsdk.cfg_stun_server;
	MDT_INFO("Medut: STUN server set to %s — applies to the next gather\n",
	         g_bsdk.cfg.stun_server ? g_bsdk.cfg.stun_server : "(none)");
}

void medut_set_stun_server(const char *server)
{
	set_stun_ctx_t ctx = { .server = server };
	bsdk_dispatch_sync(set_stun_fn, &ctx);
}

static void set_ice_enabled_fn(void *arg)
{
	g_bsdk.cfg.ice_enabled = *(bool *)arg;
	MDT_INFO("Medut: ICE %s — applies to the next call\n",
	         g_bsdk.cfg.ice_enabled ? "enabled" : "disabled");
}

void medut_set_ice_enabled(bool enabled)
{
	bsdk_dispatch_sync(set_ice_enabled_fn, &enabled);
}

static void set_dns_srv_failover_fn(void *arg)
{
	g_bsdk.cfg.dns_srv_failover = *(bool *)arg;
	MDT_INFO("Medut: DNS SRV failover %s\n",
	         g_bsdk.cfg.dns_srv_failover ? "enabled" : "disabled");
}

void medut_set_dns_srv_failover(bool enabled)
{
	bsdk_dispatch_sync(set_dns_srv_failover_fn, &enabled);
}

/* ── Global runtime setters: proxy / TURN / keep-alive / SRTP / AF ──────
 *
 * Same shape as the STUN setter above: the write lands in g_bsdk.cfg on
 * the re thread (dispatched), string values move into the deep copy the
 * ctx owns (the config pointer follows it), and every consumer reads
 * the config live at its own scope — outbound proxy at (re-)REGISTER,
 * TURN at the next gather, keep-alive at the next probe arm, media_enc
 * at the next call setup.  Nothing here touches a call already up. */

typedef struct {
	const char *proxy;  /* caller-owned; dispatch_sync blocks the caller */
} set_proxy_ctx_t;

static void set_outbound_proxy_fn(void *arg)
{
	set_proxy_ctx_t *ctx = arg;
	const char *s = ctx->proxy;

	mem_deref(g_bsdk.cfg_outbound_proxy);
	g_bsdk.cfg_outbound_proxy = (s && s[0]) ? bsdk_strdup(s) : NULL;
	g_bsdk.cfg.outbound_proxy = g_bsdk.cfg_outbound_proxy;
	MDT_INFO("Medut: outbound proxy set to %s — applies to the next REGISTER\n",
	         g_bsdk.cfg.outbound_proxy ? g_bsdk.cfg.outbound_proxy : "(none)");
}

void medut_set_outbound_proxy(const char *proxy)
{
	set_proxy_ctx_t ctx = { .proxy = proxy };
	bsdk_dispatch_sync(set_outbound_proxy_fn, &ctx);
}

typedef struct {
	const char *server;  /* caller-owned; dispatch_sync blocks the caller */
	const char *user;
	const char *pass;
} set_turn_ctx_t;

static void set_turn_server_fn(void *arg)
{
	set_turn_ctx_t *ctx = arg;
	const char *s = ctx->server;

	mem_deref(g_bsdk.cfg_turn_server);
	mem_deref(g_bsdk.cfg_turn_user);
	mem_deref(g_bsdk.cfg_turn_pass);
	g_bsdk.cfg_turn_server = (s && s[0]) ? bsdk_strdup(s) : NULL;
	g_bsdk.cfg_turn_user   = (g_bsdk.cfg_turn_server && ctx->user)
	                       ? bsdk_strdup(ctx->user) : NULL;
	g_bsdk.cfg_turn_pass   = (g_bsdk.cfg_turn_server && ctx->pass)
	                       ? bsdk_strdup(ctx->pass) : NULL;
	g_bsdk.cfg.turn_server = g_bsdk.cfg_turn_server;
	g_bsdk.cfg.turn_user   = g_bsdk.cfg_turn_user;
	g_bsdk.cfg.turn_pass   = g_bsdk.cfg_turn_pass;
	MDT_INFO("Medut: TURN server set to %s — applies to the next gather\n",
	         g_bsdk.cfg.turn_server ? g_bsdk.cfg.turn_server : "(none)");
}

void medut_set_turn_server(const char *server, const char *user,
                           const char *pass)
{
	set_turn_ctx_t ctx = { .server = server, .user = user, .pass = pass };
	bsdk_dispatch_sync(set_turn_server_fn, &ctx);
}

static void set_keepalive_interval_fn(void *arg)
{
	g_bsdk.cfg.keepalive_interval = *(uint32_t *)arg;
	MDT_INFO("Medut: keep-alive interval set to %u ms — applies to the next probe\n",
	         g_bsdk.cfg.keepalive_interval);
}

void medut_set_keepalive_interval_ms(uint32_t ms)
{
	bsdk_dispatch_sync(set_keepalive_interval_fn, &ms);
}

typedef struct {
	medut_media_enc_t enc;
	int               result;
} set_media_enc_ctx_t;

static void set_media_encryption_fn(void *arg)
{
	set_media_enc_ctx_t *ctx = arg;

	if (ctx->enc < MEDUT_MEDIA_ENC_NONE || ctx->enc > MEDUT_MEDIA_ENC_DTLS_SRTP) {
		ctx->result = EINVAL;
		return;
	}
	g_bsdk.cfg.media_enc = ctx->enc;
	ctx->result = 0;
	MDT_INFO("Medut: media encryption set to %d — applies to the next call\n",
	         (int)ctx->enc);
}

int medut_set_media_encryption(medut_media_enc_t enc)
{
	set_media_enc_ctx_t ctx = { .enc = enc, .result = 0 };
	int err = bsdk_dispatch_sync(set_media_encryption_fn, &ctx);
	/* Not initialized: the fn never ran — report state, not success. */
	return err ? err : ctx.result;
}

static void set_prefer_ipv6_fn(void *arg)
{
	g_bsdk.cfg.prefer_ipv6 = *(bool *)arg;
	MDT_INFO("Medut: prefer_ipv6 %s — applies to the next start\n",
	         g_bsdk.cfg.prefer_ipv6 ? "on" : "off");
}

void medut_set_prefer_ipv6(bool prefer)
{
	bsdk_dispatch_sync(set_prefer_ipv6_fn, &prefer);
}

/* ── v14 nameserver pinning ──────────────────────────────────────────────── */

typedef struct {
	const char *csv;
	int         result;
} dns_ns_ctx_t;

static void refresh_dns_fn(void *arg)
{
	(void)arg;
	mdt_net_dns_refresh();
}

static void set_dns_nameservers_fn(void *arg)
{
	dns_ns_ctx_t *ctx = arg;
	ctx->result = mdt_net_dns_set_servers(ctx->csv);
}

int medut_dns_set_nameservers(const char *csv)
{
	dns_ns_ctx_t ctx = { .csv = csv, .result = 0 };
	int err = bsdk_dispatch_sync(set_dns_nameservers_fn, &ctx);
	return err ? err : ctx.result;
}

int medut_dns_get_nameservers(char *buf, size_t sz)
{
	const char *csv = mdt_net_dns_get_servers();
	size_t len;

	if (!buf || sz == 0)
		return EINVAL;

	len = str_len(csv);
	if (len >= sz)
		return ENOMEM;

	str_ncpy(buf, csv, sz);
	return 0;
}

void medut_dns_refresh(void)
{
	bsdk_dispatch_sync(refresh_dns_fn, NULL);
}

/* ── medut_is_initialized ──────────────────────────────────────────────── */

bool medut_is_initialized(void)
{
	/* g_bsdk.lock is only initialized on the first medut_init(); before
	 * that the zeroed struct is answer enough and locking would be UB. */
	if (!g_bsdk.initialized)
		return false;

	mtx_lock(&g_bsdk.lock);
	bool up = g_bsdk.initialized;
	mtx_unlock(&g_bsdk.lock);
	return up;
}

/* ── medut_set_event_handler ───────────────────────────────────────────── */

int medut_set_event_handler(medut_event_cb_t cb, void *userdata,
                               bool deliver_owned_events)
{
	if (!g_bsdk.initialized)
		return MEDUT_ERR_STATE;

	mtx_lock(&g_bsdk.lock);
	if (!g_bsdk.initialized) {
		mtx_unlock(&g_bsdk.lock);
		return MEDUT_ERR_STATE;
	}

	/* ev_lock is the one the event thread holds around its snapshot of
	 * these three fields, so taking it here means a delivery either sees
	 * the whole old handler or the whole new one — never a callback
	 * paired with the wrong userdata or ownership mode. */
	mtx_lock(&g_bsdk.ev_lock);
	g_bsdk.cfg.event_cb             = cb;
	g_bsdk.cfg.event_userdata       = userdata;
	g_bsdk.cfg.deliver_owned_events = deliver_owned_events;

	/* Then wait out a delivery that had already snapshotted the old
	 * handler, so callers can free it (close a Dart NativeCallable, unload
	 * a plugin) the moment this returns.  Skipped when called from inside
	 * the callback itself — that delivery is this thread, and waiting for
	 * it would wait forever. */
	if (!thrd_equal(thrd_current(), g_bsdk.ev_thread)) {
		while (g_bsdk.ev_delivering)
			cnd_wait(&g_bsdk.ev_idle_cond, &g_bsdk.ev_lock);
	}
	mtx_unlock(&g_bsdk.ev_lock);

	mtx_unlock(&g_bsdk.lock);
	return MEDUT_OK;
}

/* ── medut_shutdown ────────────────────────────────────────────────────── */

/* Runs on the re thread: hang up all calls and free the UA. Audio drivers
 * (PulseAudio, CoreAudio, WASAPI, …) must be torn down from the same thread
 * that opened the streams, which is the re thread. */
static void hangup_ua_fn(void *arg)
{
	struct mdt_ua **pea = arg;
	mdt_ua_free(*pea);
	*pea = NULL;
}

static void sip_quiesce_fn(void *arg)
{
	(void)arg;
	mdt_sip_quiesce();
}

/* How long medut_shutdown() lets the UAs' un-REGISTERs finish: a 401
 * round trip and the retry's, over a slow mobile link. */
enum { SHUTDOWN_SIP_WAIT_MS = 2000 };

void medut_shutdown(void)
{
	mtx_lock(&g_bsdk.lock);
	if (!g_bsdk.initialized) {
		mtx_unlock(&g_bsdk.lock);
		return;
	}

	/* Stop the handover state machine before anything it touches (UAs,
	 * calls) is torn down.  Timers are cancelled after the re loop stops. */
	bsdk_netmon_stop();

	BSDK_TRACE("[bsdk] shutdown: event_close\n");
	bsdk_event_close();

	BSDK_TRACE("[bsdk] shutdown: stats/trace/audio\n");
	bsdk_stats_close();
	bsdk_trace_close();
	bsdk_audio_processing_close();

	BSDK_TRACE("[bsdk] shutdown: account loop\n");
	/* Hang up all active calls and free UAs on the re thread BEFORE stopping
	 * the event loop.  Hanging up triggers audio stream teardown; audio
	 * drivers interact with their own mainloops and must be called from the
	 * same thread that opened the streams. */
	struct le *le, *le_tmp;
	LIST_FOREACH_SAFE(&g_bsdk.accounts, le, le_tmp) {
		struct medut_account *acct = le->data;
		acct->destroyed = true;
		tmr_cancel(&acct->retry_tmr);
		tmr_cancel(&acct->reg_watch_tmr);
		tmr_cancel(&acct->ka_tmr);
		if (acct->ea)
			bsdk_dispatch_sync(hangup_ua_fn, &acct->ea);
		bsdk_acct_cfg_deep_free(acct);
		list_unlink(&acct->le);
		mem_deref(acct);
	}

	/* Freeing a UA sent its un-REGISTER (and un-SUBSCRIBEs); let them
	 * finish before the loop stops.  One that meets a 401 needs the loop
	 * for its authenticated retry; stopped mid-way, the binding stays at
	 * the registrar, which goes on routing calls to a device that has
	 * shut down.  Bounded: a dead network would hold it for Timer F. */
	BSDK_TRACE("[bsdk] shutdown: SIP quiesce\n");
	bsdk_dispatch_sync(sip_quiesce_fn, NULL);
	{
		const uint64_t until = tmr_jiffies() + SHUTDOWN_SIP_WAIT_MS;

		while (mdt_sip_busy() && tmr_jiffies() < until)
			sys_usleep(10000);
	}

	BSDK_TRACE("[bsdk] shutdown: re_loop_stop\n");
	bsdk_re_loop_stop();

	/* After the loop has stopped so no handover timer can fire mid-teardown. */
	BSDK_TRACE("[bsdk] shutdown: netmon_close\n");
	bsdk_netmon_close();
	bsdk_call_setup_watch_close();

	BSDK_TRACE("[bsdk] shutdown: engine UA close\n");
	mdt_ua_close_all();
	BSDK_TRACE("[bsdk] shutdown: engine app unload\n");
	mdt_app_unload();
	BSDK_TRACE("[bsdk] shutdown: audio_external_close\n");
	/* After the UAs and application modules are gone — every audio stream
	 * is, so no device of ours can still be open — and before the engine
	 * closes, which would strand a driver registration we still believe we
	 * hold. */
	bsdk_audio_external_close();
#ifdef __ANDROID__
	/* Same point: all audio streams are gone, the OpenSLES engine can be
	 * destroyed. */
	bsdk_sles_vc_close();
#endif
	/* Unregister our media-NAT before the engine frees its registry. */
	bsdk_ice_module_close();

	/* Unload the engine's codecs, media encryption and drivers — here, so
	 * that a second medut_init() in the same process reloads them (see
	 * mdt_media_close()). */
	BSDK_TRACE("[bsdk] shutdown: engine media close\n");
	mdt_media_close();

	BSDK_TRACE("[bsdk] shutdown: dns_close\n");
	bsdk_dns_close();
	BSDK_TRACE("[bsdk] shutdown: engine close\n");
	mdt_stack_close();
	BSDK_TRACE("[bsdk] shutdown: cfg_deep_free\n");
	bsdk_cfg_deep_free(&g_bsdk);
	BSDK_TRACE("[bsdk] shutdown: pcap_close\n");
	bsdk_pcap_close();
	BSDK_TRACE("[bsdk] shutdown: libre_close\n");
	libre_close();
	BSDK_TRACE("[bsdk] shutdown: log_close\n");
	bsdk_log_close();

	BSDK_TRACE("[bsdk] shutdown: call/tap reset\n");
	/* C8: the account-loop UA teardown posts "User-Agent deleted"
	 * close events (call_api.c mdt_ua_calls_close) AFTER the first
	 * bsdk_event_close() drained the queue and joined the event
	 * thread.  Drain those now — each holds a reference on its
	 * wrapper via deref_after_deliver — so global_reset below drops
	 * the final reference exactly once.  bsdk_event_close() is
	 * idempotent here (thread already joined; mdt_events_stop() is
	 * a no-op). */
	bsdk_event_close();
	bsdk_call_global_reset();
	bsdk_tap_global_reset();

	BSDK_TRACE("[bsdk] shutdown: done\n");
	g_bsdk.initialized = false;
	mtx_unlock(&g_bsdk.lock);
}

/* ── medut_version ─────────────────────────────────────────────────────── */

/* From the header's MEDUT_VERSION_*: one place to bump. */
#define BSDK_STR_(x) #x
#define BSDK_STR(x)  BSDK_STR_(x)

const char *medut_version(void)
{
	return BSDK_STR(MEDUT_VERSION_MAJOR) "."
	       BSDK_STR(MEDUT_VERSION_MINOR) "."
	       BSDK_STR(MEDUT_VERSION_PATCH);
}
