/* @file softstudio_jni.c
 *
 * SoftStudio JNI extensions — the part of the JNI layer that SdkOne's own
 * bindings (sdkone_jni.c, Native.kt) do not have:
 *
 *   - v6.4 hangup watcher: driven from sdkone_jni.c's on_event() via
 *     ss_jni_on_event(); a 500 ms poll thread advances the state
 *     machine; the watcher ops are SdkOne calls (medut_call_reinvite /
 *     medut_call_hangup / medut_call_get_stats / medut_call_is_held /
 *     medut_call_get_info).
 *   - video push/display: videoPushFrame() hands a Java I420 frame to
 *     mdt_video_push_frame() (zero-copy via GetPrimitiveArrayCritical);
 *     the RX frame handler copies each decoded frame into a Java
 *     byte[] and calls VideoFrameListener.onVideoFrame().
 *   - audio conference: conferenceCreate/AddCall/RemoveCall/Destroy
 *     over ss_conf (mixminus), keyed by the call's mdt_audio.
 *   - additive voice runtime toggle: setAdditiveVoice() switches the
 *     APM chain (AEC3 + NS + AGC) on, or the built-in suppressor with
 *     NS/AGC off.
 *   - event forwarding to the Java SoftStudioListener (for Java callers
 *     that do not use the Kotlin bindings).
 *
 * Threading: the watcher ops run on the poll thread (medut_* calls are
 * dispatch_sync — safe from any thread); the video frame handler runs
 * on the RTP receive thread and attaches to the JVM as a daemon;
 * the event hook runs on SdkOne's event dispatch thread.  The watch
 * list is protected by s_watch_lock; the ops callbacks are invoked
 * WITH the watcher lock held (ss_watch.c does that) and must not call
 * back into the watcher — the SdkOne ops below do not.
 *
 * No JNI_OnLoad here: sdkone_jni.c owns it.  The JavaVM is cached from
 * the first native call.
 */
#define _POSIX_C_SOURCE 200809L   /* clock_gettime / nanosleep with -std=c11 */
#include <errno.h>
#include <jni.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "medut.h"
#include "softstudio_jni.h"
#include "ss_watch.h"

/* SdkOne internals (the JNI is part of the SDK build, so it may use
 * them): struct medut_call { struct mdt_call *ec; }, mdt_call_audio /
 * mdt_call_video, mdt_video_* . */
#include "api/bsdk.h"
#include "sip/mdt_call.h"
#include "media/ss_video.h"
#include "media/ss_conf.h"
#ifdef SOFTSTUDIO_HW_VIDEO
#include "media/ss_hw_video.h"
#endif
#ifdef SOFTSTUDIO_VAD
#include "audio/ss_vad.h"
#endif

/* Compiled-in feature flags (SS_FEATURE_*), passed by the JNI
 * CMakeLists from the ss_* workflow parameters.  The #ifndef
 * fallbacks keep this file compiling without the CMake defines
 * (e.g. in a host test build): every feature defaults to 0, i.e.
 * "not in this build". */
#ifndef SS_FEATURE_VIDEO
#define SS_FEATURE_VIDEO 0
#endif
#ifndef SS_FEATURE_VP8
#define SS_FEATURE_VP8 0
#endif
#ifndef SS_FEATURE_VP9
#define SS_FEATURE_VP9 0
#endif
#ifndef SS_FEATURE_HW_VIDEO
#define SS_FEATURE_HW_VIDEO 0
#endif
#ifndef SS_FEATURE_AV1
#define SS_FEATURE_AV1 0
#endif
#ifndef SS_FEATURE_H264
#define SS_FEATURE_H264 0
#endif
#ifndef SS_FEATURE_CONFERENCE
#define SS_FEATURE_CONFERENCE 0
#endif
#ifndef SS_FEATURE_RNNOISE
#define SS_FEATURE_RNNOISE 0
#endif
#ifndef SS_FEATURE_VAD
#define SS_FEATURE_VAD 0
#endif
#ifndef SS_FEATURE_WATCHER
#define SS_FEATURE_WATCHER 0
#endif
#ifndef SS_FEATURE_ADDITIVE_VOICE
#define SS_FEATURE_ADDITIVE_VOICE 0
#endif
#ifndef SS_FEATURE_G722
#define SS_FEATURE_G722 0
#endif
#ifndef SS_FEATURE_AMR
#define SS_FEATURE_AMR 0
#endif
#ifndef SS_FEATURE_CODEC2
#define SS_FEATURE_CODEC2 0
#endif
#ifndef SS_FEATURE_CHAT
#define SS_FEATURE_CHAT 0
#endif
#ifndef SS_FEATURE_HANDOVER
#define SS_FEATURE_HANDOVER 0
#endif
#ifndef SS_FEATURE_WSS
#define SS_FEATURE_WSS 0
#endif
#ifndef SS_FEATURE_SRV
#define SS_FEATURE_SRV 0
#endif
#ifndef SS_FEATURE_PUSH
#define SS_FEATURE_PUSH 0
#endif
#ifndef SS_FEATURE_TELECOM
#define SS_FEATURE_TELECOM 0
#endif
#ifndef SS_FEATURE_TRANSFER
#define SS_FEATURE_TRANSFER 0
#endif
#ifndef SS_FEATURE_ADAPTIVE_OPUS
#define SS_FEATURE_ADAPTIVE_OPUS 0
#endif
#ifndef SS_FEATURE_ICE
#define SS_FEATURE_ICE 0
#endif
#ifndef SS_FEATURE_ICE_RESTART
#define SS_FEATURE_ICE_RESTART 0
#endif
#ifndef SS_FEATURE_TURN
#define SS_FEATURE_TURN 0
#endif
#ifndef SS_FEATURE_JITTER_BUFFER
#define SS_FEATURE_JITTER_BUFFER 0
#endif
#ifndef SS_FEATURE_RTCP_FEEDBACK
#define SS_FEATURE_RTCP_FEEDBACK 0
#endif
#ifndef SS_FEATURE_RTP_TIMEOUT
#define SS_FEATURE_RTP_TIMEOUT 0
#endif
#ifndef SS_FEATURE_TRANSCODE
#define SS_FEATURE_TRANSCODE 0
#endif
#ifndef SS_FEATURE_PRESENCE
#define SS_FEATURE_PRESENCE 0
#endif
/* RTP/RTCP have no off switch (no call works without them) — always 1.
 * cli_tools is a host test tool, never in the AAR — always 0. */
#ifndef SS_FEATURE_RTP
#define SS_FEATURE_RTP 1
#endif
#ifndef SS_FEATURE_RTCP
#define SS_FEATURE_RTCP 1
#endif
#ifndef SS_FEATURE_CLI_TOOLS
#define SS_FEATURE_CLI_TOOLS 0
#endif

#define SS_MAX_WATCHES 64

/* ── Globals ───────────────────────────────────────────────────────────── */

static JavaVM *s_vm;                  /* cached on first native call */
static jobject s_listener;            /* global ref, SoftStudioListener */
static jmethodID s_mOnCallState;
static jmethodID s_mOnIncomingCall;
static jmethodID s_mOnRegState;
static jmethodID s_mOnMessage;
static jmethodID s_mOnPeerGone;
static jmethodID s_mOnStats;
#ifdef SOFTSTUDIO_VIDEO
static jobject s_video_listener;      /* global ref, VideoFrameListener */
static jmethodID s_mOnVideoFrame;
#endif

/* Event-thread detach (same pattern as sdkone_jni.c). */
static pthread_key_t s_detach_key;
static pthread_once_t s_detach_once = PTHREAD_ONCE_INIT;

static void detach_dtor(void *p)
{
	(void)p;
	if (s_vm)
		(*s_vm)->DetachCurrentThread(s_vm);
}

static void detach_init(void)
{
	pthread_key_create(&s_detach_key, detach_dtor);
}

/* JNIEnv for a native thread, attaching it as a daemon on first use. */
static JNIEnv *thread_env(void)
{
	JNIEnv *env = NULL;

	if (!s_vm)
		return NULL;

	pthread_once(&s_detach_once, detach_init);
	if ((*s_vm)->GetEnv(s_vm, (void **)&env, JNI_VERSION_1_6) == JNI_OK)
		return env;

	JavaVMAttachArgs args = { JNI_VERSION_1_6, "softstudio-events", NULL };
	if ((*s_vm)->AttachCurrentThreadAsDaemon(s_vm, (void *)&env,
						 &args) != JNI_OK)
		return NULL;

	pthread_setspecific(s_detach_key, env);
	return env;
}

static uint64_t ss_now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static jstring new_jstr(JNIEnv *env, const char *s)
{
	return s ? (*env)->NewStringUTF(env, s) : NULL;
}

/* ── Watcher ops (SdkOne) ───────────────────────────────────────────────── */

static int wop_modify(void *arg)
{
	return medut_call_reinvite((medut_call_handle_t)arg);
}

static int wop_hangup(void *arg)
{
	return medut_call_hangup((medut_call_handle_t)arg);
}

static int wop_rx_packets(void *arg, uint32_t *rx)
{
	medut_ev_media_stats_t st;

	if (medut_call_get_stats((medut_call_handle_t)arg, &st) != 0)
		return -1;

	*rx = st.packets_received;
	return 0;
}

static int wop_rtcp_stats(void *arg, int *loss, uint32_t *jit_ms,
			  uint32_t *rtt_ms)
{
	medut_ev_media_stats_t st;

	if (medut_call_get_stats((medut_call_handle_t)arg, &st) != 0)
		return -1;

	*loss = (int)st.packets_lost;
	*jit_ms = (uint32_t)(st.jitter_ms + 0.5f);
	*rtt_ms = (uint32_t)(st.rtt_ms + 0.5f);
	return 0;
}

static int wop_is_onhold(void *arg)
{
	return medut_call_is_held((medut_call_handle_t)arg) ? 1 : 0;
}

static const char *wop_call_id(void *arg)
{
	static __thread char buf[128];
	medut_call_info_t info;

	if (medut_call_get_info((medut_call_handle_t)arg, &info) != 0)
		return NULL;

	strncpy(buf, info.call_id, sizeof(buf) - 1);
	buf[sizeof(buf) - 1] = '\0';
	return buf[0] ? buf : NULL;
}

static const struct ss_watch_ops s_watch_ops = {
	.modify = wop_modify,
	.hangup = wop_hangup,
	.rx_packets = wop_rx_packets,
	.rtcp_stats = wop_rtcp_stats,
	.is_onhold = wop_is_onhold,
	.call_id = wop_call_id,
};

/* ── Watch list + poll thread ──────────────────────────────────────────── */

typedef struct {
	medut_call_handle_t call;
	struct ss_watch *watch;
	char call_id[128];
} ss_watch_entry_t;

static ss_watch_entry_t s_watches[SS_MAX_WATCHES];
static int s_watch_count;
static pthread_mutex_t s_watch_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int s_watch_enabled = 1;  /* default ON */
static pthread_t s_poll_thread;
static volatile int s_poll_running;
static volatile int s_poll_stop;

/* The watcher's own event callback: PEER_GONE -> Java listener;
 * CLOSED -> detach the watch (the ENDED event may arrive later and
 * then finds nothing — detach is idempotent). */
static void ss_watch_event_cb(int ev, const char *text, void *arg)
{
	medut_call_handle_t call = (medut_call_handle_t)arg;

	if (ev == SS_WATCH_EV_PEER_GONE) {
		JNIEnv *env = thread_env();
		if (env && s_listener && s_mOnPeerGone) {
			jstring reason = new_jstr(env, text);
			(*env)->CallVoidMethod(env, s_listener, s_mOnPeerGone,
					       (jlong)(intptr_t)call, reason);
			(*env)->DeleteLocalRef(env, reason);
			if ((*env)->ExceptionCheck(env))
				(*env)->ExceptionClear(env);
		}
	}
}

static void *poll_thread_fn(void *arg)
{
	(void)arg;

	while (!s_poll_stop) {
		struct timespec ts = { 0, SS_WATCH_TICK_MS * 1000 * 1000 };
		uint64_t now;
		int i;

		nanosleep(&ts, NULL);
		now = ss_now_ms();
		pthread_mutex_lock(&s_watch_lock);
		for (i = 0; i < s_watch_count; i++)
			ss_watch_poll(s_watches[i].watch, now);
		pthread_mutex_unlock(&s_watch_lock);
	}

	s_poll_running = 0;
	return NULL;
}

static void poll_thread_start(void)
{
	if (s_poll_running)
		return;

	s_poll_stop = 0;
	if (pthread_create(&s_poll_thread, NULL, poll_thread_fn, NULL) == 0) {
		pthread_detach(s_poll_thread);
		s_poll_running = 1;
	}
}

/* Caller must hold s_watch_lock. */
static int watch_find_locked(medut_call_handle_t call)
{
	int i;

	for (i = 0; i < s_watch_count; i++) {
		if (s_watches[i].call == call)
			return i;
	}

	return -1;
}

static void watch_attach(medut_call_handle_t call)
{
	medut_call_info_t info;
	struct ss_watch *w;
	uint64_t now = ss_now_ms();

	pthread_mutex_lock(&s_watch_lock);
	if (watch_find_locked(call) >= 0 || s_watch_count >= SS_MAX_WATCHES) {
		pthread_mutex_unlock(&s_watch_lock);
		return;
	}

	/* Snapshot the Call-ID now: the trace matcher needs it. */
	if (medut_call_get_info(call, &info) != 0)
		info.call_id[0] = '\0';

	w = ss_watch_create(&s_watch_ops, (void *)call,
			    ss_watch_event_cb, (void *)call);
	if (!w) {
		pthread_mutex_unlock(&s_watch_lock);
		return;
	}

	s_watches[s_watch_count].call = call;
	s_watches[s_watch_count].watch = w;
	strncpy(s_watches[s_watch_count].call_id, info.call_id,
		sizeof(s_watches[0].call_id) - 1);
	s_watches[s_watch_count].call_id[sizeof(s_watches[0].call_id) - 1]
		= '\0';
	s_watch_count++;
	ss_watch_start(w, now);
	poll_thread_start();
	pthread_mutex_unlock(&s_watch_lock);
}

static void watch_detach(medut_call_handle_t call)
{
	int i;

	pthread_mutex_lock(&s_watch_lock);
	i = watch_find_locked(call);
	if (i < 0) {
		pthread_mutex_unlock(&s_watch_lock);
		return;
	}

	ss_watch_stop(s_watches[i].watch);
	ss_watch_destroy(s_watches[i].watch);
	s_watches[i] = s_watches[s_watch_count - 1];
	s_watch_count--;
	pthread_mutex_unlock(&s_watch_lock);
}

/* ── SIP trace parsing (BYE/CANCEL + in-dialog INVITE failures) ───────── */

static int extract_call_id(const char *msg, char *out, size_t outsize)
{
	const char *p = strstr(msg, "Call-ID:");
	const char *e;
	size_t n;

	if (!p)
		p = strstr(msg, "call-id:");
	if (!p)
		return -1;

	p += 8;
	while (*p == ' ' || *p == '\t')
		p++;

	e = p;
	while (*e && *e != '\r' && *e != '\n' && *e != ' ')
		e++;

	n = (size_t)(e - p);
	if (n == 0 || n >= outsize)
		return -1;

	memcpy(out, p, n);
	out[n] = '\0';
	return 0;
}

static void trace_handle(const char *msg, uint64_t now)
{
	char cid[128];

	/* BYE / CANCEL from the peer: give the core 300 ms to close
	 * the call first (the watcher does that internally). */
	if (strncmp(msg, "BYE ", 4) == 0 || strncmp(msg, "CANCEL ", 7) == 0) {
		int i;

		if (extract_call_id(msg, cid, sizeof(cid)) != 0)
			return;

		pthread_mutex_lock(&s_watch_lock);
		for (i = 0; i < s_watch_count; i++) {
			if (s_watches[i].call_id[0] &&
			    strcmp(s_watches[i].call_id, cid) == 0)
				ss_watch_notify_bye(s_watches[i].watch, now);
		}
		pthread_mutex_unlock(&s_watch_lock);
		return;
	}

	/* Failure response to our in-dialog INVITE (refresh probe). */
	if (strncmp(msg, "SIP/2.0 ", 8) == 0) {
		int sc = atoi(msg + 8);
		int i;

		if (sc != 481 && sc != 408 && sc != 404 && sc != 410)
			return;
		if (!strstr(msg, " INVITE"))
			return;
		if (extract_call_id(msg, cid, sizeof(cid)) != 0)
			return;

		pthread_mutex_lock(&s_watch_lock);
		for (i = 0; i < s_watch_count; i++) {
			if (s_watches[i].call_id[0] &&
			    strcmp(s_watches[i].call_id, cid) == 0)
				ss_watch_notify_sip_failure(s_watches[i].watch,
							    sc, now);
		}
		pthread_mutex_unlock(&s_watch_lock);
	}
}

/* ── Video RX frame handler (C -> Java) ────────────────────────────────── */

#ifdef SOFTSTUDIO_VIDEO
/* Runs on the RTP receive thread.  Copies the decoded I420 frame into
 * a Java byte[] (packed, no stride padding) and calls
 * VideoFrameListener.onVideoFrame(call, i420, w, h, tsUs).  The
 * decoder's buffers are reused by the next decode, so the copy is
 * synchronous here. */
static void ss_video_frame_handler(const struct vidframe *frame,
				   uint64_t ts_us, void *arg)
{
	medut_call_handle_t call = (medut_call_handle_t)arg;
	JNIEnv *env;
	int w, h, cw, ch;
	jbyteArray arr;
	jbyte *buf;
	int y;

	if (!s_video_listener || !s_mOnVideoFrame)
		return;

	env = thread_env();
	if (!env)
		return;

	w = (int)frame->size.w;
	h = (int)frame->size.h;
	if (w <= 0 || h <= 0 || (w & 1) || (h & 1))
		return;

	cw = w / 2;
	ch = h / 2;
	arr = (*env)->NewByteArray(env, w * h * 3 / 2);
	if (!arr)
		return;

	buf = (*env)->GetPrimitiveArrayCritical(env, arr, NULL);
	if (buf) {
		const uint8_t *src;
		uint8_t *dst = (uint8_t *)buf;

		/* Y plane, row by row (linesize may exceed w). */
		src = frame->data[0];
		for (y = 0; y < h; y++) {
			memcpy(dst, src, (size_t)w);
			src += frame->linesize[0];
			dst += w;
		}
		/* U plane. */
		src = frame->data[1];
		for (y = 0; y < ch; y++) {
			memcpy(dst, src, (size_t)cw);
			src += frame->linesize[1];
			dst += cw;
		}
		/* V plane. */
		src = frame->data[2];
		for (y = 0; y < ch; y++) {
			memcpy(dst, src, (size_t)cw);
			src += frame->linesize[2];
			dst += cw;
		}
		(*env)->ReleasePrimitiveArrayCritical(env, arr, buf, 0);
	}

	(*env)->CallVoidMethod(env, s_video_listener, s_mOnVideoFrame,
			       (jlong)(intptr_t)call, arr, (jint)w, (jint)h,
			       (jlong)ts_us);
	(*env)->DeleteLocalRef(env, arr);
	if ((*env)->ExceptionCheck(env))
		(*env)->ExceptionClear(env);
}
#endif /* SOFTSTUDIO_VIDEO */

static void video_register_frame_handler(medut_call_handle_t call)
{
#ifdef SOFTSTUDIO_VIDEO
	struct medut_call *lc = (struct medut_call *)call;
	struct mdt_video *v;

	if (!lc || !lc->ec)
		return;

	v = mdt_call_video(lc->ec);
	if (v)
		mdt_video_set_frame_handler(v, ss_video_frame_handler,
					    (void *)call);
#else
	(void)call;
#endif
}

/* ── Event hook (called from sdkone_jni.c's on_event) ──────────────────── */

void ss_jni_on_event(const medut_event_t *ev)
{
	uint64_t now = ss_now_ms();

	switch (ev->type) {
	case MEDUT_EV_CALL_STATE: {
		const medut_ev_call_state_t *p = &ev->u.call_state;

		if (p->state == MEDUT_CALL_ESTABLISHED) {
			if (s_watch_enabled)
				watch_attach(p->call);
			video_register_frame_handler(p->call);
		}
		else if (p->state == MEDUT_CALL_ENDED ||
			 p->state == MEDUT_CALL_CANCELLED ||
			 p->state == MEDUT_CALL_FAILED) {
			watch_detach(p->call);
		}
		break;
	}
	case MEDUT_EV_SDP_NEGOTIATION: {
		const medut_ev_sdp_negotiation_t *p = &ev->u.sdp;
		int i;

		pthread_mutex_lock(&s_watch_lock);
		i = watch_find_locked(p->call);
		if (i >= 0)
			ss_watch_notify_remote_sdp(s_watches[i].watch, now);
		pthread_mutex_unlock(&s_watch_lock);
		break;
	}
	case MEDUT_EV_SIP_TRACE: {
		const medut_ev_sip_trace_t *p = &ev->u.sip_trace;

		if (p->raw_message)
			trace_handle(p->raw_message, now);
		break;
	}
	case MEDUT_EV_NETWORK: {
		int i;

		pthread_mutex_lock(&s_watch_lock);
		for (i = 0; i < s_watch_count; i++)
			ss_watch_net_changed(s_watches[i].watch, now);
		pthread_mutex_unlock(&s_watch_lock);
		break;
	}
	default:
		break;
	}
}

void ss_jni_forward_to_java(JNIEnv *env, const medut_event_t *ev)
{
	if (!s_listener)
		return;

	switch (ev->type) {
	case MEDUT_EV_CALL_STATE: {
		const medut_ev_call_state_t *p = &ev->u.call_state;
		jstring reason;

		if (!s_mOnCallState)
			break;
		reason = new_jstr(env, p->reason);
		(*env)->CallVoidMethod(env, s_listener, s_mOnCallState,
				       (jlong)(intptr_t)p->call, (jint)p->state,
				       (jint)p->error, reason);
		(*env)->DeleteLocalRef(env, reason);
		break;
	}
	case MEDUT_EV_INCOMING_CALL: {
		const medut_ev_incoming_call_t *p = &ev->u.incoming;
		jstring from, name;

		if (!s_mOnIncomingCall)
			break;
		from = new_jstr(env, p->from_uri);
		name = new_jstr(env, p->display_name);
		(*env)->CallVoidMethod(env, s_listener, s_mOnIncomingCall,
				       (jlong)(intptr_t)p->account,
				       (jlong)(intptr_t)p->call, from, name);
		(*env)->DeleteLocalRef(env, from);
		(*env)->DeleteLocalRef(env, name);
		break;
	}
	case MEDUT_EV_REG_STATE: {
		const medut_ev_reg_state_t *p = &ev->u.reg;

		if (!s_mOnRegState)
			break;
		(*env)->CallVoidMethod(env, s_listener, s_mOnRegState,
				       (jlong)(intptr_t)p->account,
				       (jint)p->state, (jint)p->error);
		break;
	}
	case MEDUT_EV_MESSAGE: {
		const medut_ev_message_t *p = &ev->u.msg;
		jstring from, body, ct;

		if (!s_mOnMessage)
			break;
		from = new_jstr(env, p->from_uri);
		body = new_jstr(env, p->body);
		ct = new_jstr(env, p->content_type);
		(*env)->CallVoidMethod(env, s_listener, s_mOnMessage,
				       (jlong)(intptr_t)p->account, from,
				       body, ct);
		(*env)->DeleteLocalRef(env, from);
		(*env)->DeleteLocalRef(env, body);
		(*env)->DeleteLocalRef(env, ct);
		break;
	}
	case MEDUT_EV_MEDIA_STATS: {
		const medut_ev_media_stats_t *p = &ev->u.stats;

		if (!s_mOnStats)
			break;
		(*env)->CallVoidMethod(env, s_listener, s_mOnStats,
				       (jlong)(intptr_t)p->call,
				       (jfloat)p->mos_lq,
				       (jfloat)p->loss_pct,
				       (jfloat)p->jitter_ms,
				       (jfloat)p->rtt_ms);
		break;
	}
	default:
		break;
	}

	if ((*env)->ExceptionCheck(env))
		(*env)->ExceptionClear(env);
}

void ss_jni_shutdown(void)
{
	s_poll_stop = 1;
}

/* ── JNI natives (com.softstudio.sdkone.SoftStudio) ─────────────── */

#define SS_JNI_CLASS "com/softstudio/sdkone/SoftStudio"

static void cache_vm(JNIEnv *env)
{
	if (!s_vm)
		(*env)->GetJavaVM(env, &s_vm);
}

JNIEXPORT jstring JNICALL
Java_com_softstudio_sdkone_SoftStudio_version(JNIEnv *env,
						     jclass clazz)
{
	(void)clazz;
	return new_jstr(env, medut_version());
}

/* Compiled-in feature list, one "name=0/1" pair per feature, from the
 * SS_FEATURE_* defines the CMakeLists passes (0 in an OFF build). */
JNIEXPORT jstring JNICALL
Java_com_softstudio_sdkone_SoftStudio_features(JNIEnv *env,
						      jclass clazz)
{
	char buf[1024];
	size_t n = 0;
	(void)clazz;

#define F(name, def)							\
	do {								\
		n += (size_t)snprintf(buf + n, sizeof(buf) - n,	\
				      "%s=%d;", name,			\
				      (def) ? 1 : 0);			\
	} while (0)

	F("video", SS_FEATURE_VIDEO);
	F("vp8", SS_FEATURE_VP8);
	F("vp9", SS_FEATURE_VP9);
	F("hw_video", SS_FEATURE_HW_VIDEO);
	F("av1", SS_FEATURE_AV1);
	F("h264", SS_FEATURE_H264);
	F("conference", SS_FEATURE_CONFERENCE);
	F("rnnoise", SS_FEATURE_RNNOISE);
	F("vad", SS_FEATURE_VAD);
	F("watcher", SS_FEATURE_WATCHER);
	F("additive_voice", SS_FEATURE_ADDITIVE_VOICE);
	F("g722", SS_FEATURE_G722);
	F("amr", SS_FEATURE_AMR);
	F("codec2", SS_FEATURE_CODEC2);
	F("chat", SS_FEATURE_CHAT);
	F("handover", SS_FEATURE_HANDOVER);
	F("wss", SS_FEATURE_WSS);
	F("srv", SS_FEATURE_SRV);
	F("push", SS_FEATURE_PUSH);
	F("telecom", SS_FEATURE_TELECOM);
	F("transfer", SS_FEATURE_TRANSFER);
	F("adaptive_opus", SS_FEATURE_ADAPTIVE_OPUS);
	F("ice", SS_FEATURE_ICE);
	F("ice_restart", SS_FEATURE_ICE_RESTART);
	F("turn", SS_FEATURE_TURN);
	F("jitter_buffer", SS_FEATURE_JITTER_BUFFER);
	F("rtcp_feedback", SS_FEATURE_RTCP_FEEDBACK);
	F("rtp_timeout", SS_FEATURE_RTP_TIMEOUT);
	F("transcode", SS_FEATURE_TRANSCODE);
	F("rtp", SS_FEATURE_RTP);
	F("rtcp", SS_FEATURE_RTCP);
	F("silence_detection", SS_FEATURE_WATCHER || SS_FEATURE_VAD);
	F("cli_tools", SS_FEATURE_CLI_TOOLS);
	F("presence", SS_FEATURE_PRESENCE);
#undef F

	return new_jstr(env, buf);
}

JNIEXPORT void JNICALL
Java_com_softstudio_sdkone_SoftStudio_setListener(
		JNIEnv *env, jclass clazz, jobject listener)
{
	jclass lcls;

	(void)clazz;
	cache_vm(env);
	if (s_listener) {
		(*env)->DeleteGlobalRef(env, s_listener);
		s_listener = NULL;
		s_mOnCallState = s_mOnIncomingCall = s_mOnRegState = NULL;
		s_mOnMessage = s_mOnPeerGone = s_mOnStats = NULL;
	}
	if (!listener)
		return;

	s_listener = (*env)->NewGlobalRef(env, listener);
	lcls = (*env)->GetObjectClass(env, listener);
	s_mOnCallState = (*env)->GetMethodID(
		env, lcls, "onCallState", "(JIILjava/lang/String;)V");
	s_mOnIncomingCall = (*env)->GetMethodID(
		env, lcls, "onIncomingCall",
		"(JJLjava/lang/String;Ljava/lang/String;)V");
	s_mOnRegState = (*env)->GetMethodID(
		env, lcls, "onRegState", "(JII)V");
	s_mOnMessage = (*env)->GetMethodID(
		env, lcls, "onMessage",
		"(JLjava/lang/String;Ljava/lang/String;Ljava/lang/String;)V");
	s_mOnPeerGone = (*env)->GetMethodID(
		env, lcls, "onPeerGone", "(JLjava/lang/String;)V");
	s_mOnStats = (*env)->GetMethodID(
		env, lcls, "onStats", "(JFFFF)V");
}

JNIEXPORT jboolean JNICALL
Java_com_softstudio_sdkone_SoftStudio_setHangupWatch(
		JNIEnv *env, jclass clazz, jboolean on,
		jint refreshMs, jint quietMs, jint ackMs)
{
	struct ss_watch_config cfg;
	(void)env;
	(void)clazz;

	cfg.enabled = on ? 1 : 0;
	cfg.refresh_ms = (uint32_t)refreshMs;
	cfg.quiet_ms = (uint32_t)quietMs;
	cfg.ack_ms = (uint32_t)ackMs;
	if (ss_watch_config_set(&cfg) != 0)
		return JNI_FALSE;

	s_watch_enabled = cfg.enabled;
	return JNI_TRUE;
}

JNIEXPORT jintArray JNICALL
Java_com_softstudio_sdkone_SoftStudio_getHangupWatchConfig(
		JNIEnv *env, jclass clazz)
{
	struct ss_watch_config cfg;
	jintArray arr;
	jint v[4];
	(void)clazz;

	ss_watch_config_get(&cfg);
	v[0] = cfg.enabled;
	v[1] = (jint)cfg.refresh_ms;
	v[2] = (jint)cfg.quiet_ms;
	v[3] = (jint)cfg.ack_ms;
	arr = (*env)->NewIntArray(env, 4);
	if (arr)
		(*env)->SetIntArrayRegion(env, arr, 0, 4, v);
	return arr;
}

/* ── Video JNI ─────────────────────────────────────────────────────────── */
/* These four natives are guarded as DEFINITIONS, not just their bodies:
 * the AAR verify script forbids these symbols when video is off, and a
 * stub-bodied JNI function still exports its symbol.  SOFTSTUDIO_VIDEO
 * is defined ONLY when SS_VIDEO is on (Android CMakeLists), so #ifdef
 * is false when off.  getVideoStats/hwVideoProbe below are NOT guarded
 * this way on purpose: verify does not forbid them and their stubs are
 * useful diagnostics ("video=0;" / 0). */
#ifdef SOFTSTUDIO_VIDEO
JNIEXPORT jboolean JNICALL
Java_com_softstudio_sdkone_SoftStudio_videoSetEnabled(
		JNIEnv *env, jclass clazz, jboolean on)
{
	(void)env;
	(void)clazz;
	medut_video_set_enabled(on ? true : false);
	return medut_video_enabled() ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jint JNICALL
Java_com_softstudio_sdkone_SoftStudio_videoSetPreferredCodec(
		JNIEnv *env, jclass clazz, jstring name)
{
	const char *utf;
	int err;
	(void)clazz;

	if (!name)
		return MEDUT_ERR_INVAL;
	utf = (*env)->GetStringUTFChars(env, name, NULL);
	if (!utf)
		return MEDUT_ERR_INVAL;
	err = medut_video_set_preferred_codec(utf);
	(*env)->ReleaseStringUTFChars(env, name, utf);
	return err;
}

JNIEXPORT jboolean JNICALL
Java_com_softstudio_sdkone_SoftStudio_videoHasVideo(
		JNIEnv *env, jclass clazz, jlong call)
{
	struct medut_call *lc = (struct medut_call *)(intptr_t)call;
	(void)env;
	(void)clazz;

	if (!lc)
		return JNI_FALSE;
	return medut_call_has_video((medut_call_handle_t)call) ?
		JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_com_softstudio_sdkone_SoftStudio_videoPushFrame(
		JNIEnv *env, jclass clazz, jlong call, jbyteArray data,
		jint w, jint h, jlong tsUs)
{
	struct medut_call *lc = (struct medut_call *)(intptr_t)call;
	struct mdt_video *v;
	jbyte *buf;
	int err;
	(void)clazz;

	if (!lc || !lc->ec || !data || w <= 0 || h <= 0)
		return JNI_FALSE;

	v = mdt_call_video(lc->ec);
	if (!v)
		return JNI_FALSE;

	/* Zero-copy: the camera thread's buffer is read directly. */
	buf = (*env)->GetPrimitiveArrayCritical(env, data, NULL);
	if (!buf)
		return JNI_FALSE;

	err = mdt_video_push_frame(v, (const uint8_t *)buf,
				   (const uint8_t *)buf + w * h,
				   (const uint8_t *)buf + w * h * 5 / 4,
				   (uint32_t)w, (uint32_t)(w / 2),
				   (uint32_t)(w / 2),
				   (uint32_t)w, (uint32_t)h,
				   (uint64_t)tsUs);
	(*env)->ReleasePrimitiveArrayCritical(env, data, buf, JNI_ABORT);
	return err == 0 ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL
Java_com_softstudio_sdkone_SoftStudio_videoSetFrameListener(
		JNIEnv *env, jclass clazz, jobject listener)
{
	jclass lcls;
	(void)clazz;

	cache_vm(env);
	if (s_video_listener) {
		(*env)->DeleteGlobalRef(env, s_video_listener);
		s_video_listener = NULL;
		s_mOnVideoFrame = NULL;
	}
	if (!listener)
		return;

	s_video_listener = (*env)->NewGlobalRef(env, listener);
	lcls = (*env)->GetObjectClass(env, listener);
	s_mOnVideoFrame = (*env)->GetMethodID(
		env, lcls, "onVideoFrame", "(J[BIIJ)V");
}
#endif /* SOFTSTUDIO_VIDEO */

JNIEXPORT jstring JNICALL
Java_com_softstudio_sdkone_SoftStudio_getVideoStats(
		JNIEnv *env, jclass clazz, jlong call)
{
#ifdef SOFTSTUDIO_VIDEO
	struct medut_call *lc = (struct medut_call *)(intptr_t)call;
	struct mdt_video *v;
	char buf[256];
	(void)clazz;

	if (!lc || !lc->ec)
		return new_jstr(env, "video=0;");
	v = mdt_call_video(lc->ec);
	if (!v)
		return new_jstr(env, "video=0;");

	snprintf(buf, sizeof(buf),
		 "video=1;enabled=%d;frames_tx=%u;frames_rx=%u;packets_rx=%u;"
		 "fir=%u;pli=%u;",
		 mdt_video_enabled(v) ? 1 : 0,
		 mdt_video_frames_tx(v),
		 mdt_video_frames_rx(v),
		 mdt_video_packets_rx(v),
		 mdt_video_fir_count(v),
		 mdt_video_pli_count(v));
	return new_jstr(env, buf);
#else
	(void)env;
	(void)clazz;
	(void)call;
	return new_jstr(env, "video=0;");
#endif
}

/* Hardware video probe (rows 25/27/28): probe the device for
 * hardware VP8/VP9/H.264/AV1 codecs and register the ones it
 * reports, so the HW codec wins over the software one with the
 * same name.  Returns the registered mask (SS_HW_VP8=1, VP9=2,
 * H264=4, AV1=8); 0 when the build has no HW video or the device
 * reports none.  Called from SoftStudio.init() before the first
 * call. */
JNIEXPORT jint JNICALL
Java_com_softstudio_sdkone_SoftStudio_hwVideoProbe(
		JNIEnv *env, jclass clazz)
{
	(void)env;
	(void)clazz;
#ifdef SOFTSTUDIO_HW_VIDEO
	{
		uint32_t mask = ss_hw_video_probe();
		if (mask)
			(void)ss_hw_video_register(mask);
		return (jint)mask;
	}
#else
	return 0;
#endif
}

JNIEXPORT jlong JNICALL
Java_com_softstudio_sdkone_SoftStudio_conferenceCreate(
		JNIEnv *env, jclass clazz)
{
	struct medut_conf *conf;
	(void)env;
	(void)clazz;

#if SS_FEATURE_CONFERENCE
	if (ss_conf_create(&conf) != 0)
		return 0;
	return (jlong)(intptr_t)conf;
#else
	/* Conference is off in this build: ss_conf_* are not compiled
	 * into the engine.  Fail closed with the same 0 handle a
	 * create failure returns (the facade turns it into an
	 * exception).  Unguarded, this call broke the Android JNI
	 * link with undefined ss_conf_* symbols (run 47415931176). */
	return 0;
#endif
}

/* Transcoding gate (row 31): the conference mixer decodes each call
 * to PCM and re-encodes per the member's TX codec, so a 2-call
 * conference with different codecs IS the G.711<->Opus bridge.
 * When ss_transcode is off, the conference refuses a call whose
 * codec differs from the first member's (the first member's codec
 * is remembered per conference, by conf pointer).  Codec names
 * come from medut_call_get_stats (e.g. "opus", "PCMU") and are
 * compared case-insensitively; a call whose codec is not yet
 * negotiated (NULL) is never refused. */
#define SS_MAX_CONF_CODECS 16
static struct {
	const struct medut_conf *conf;
	char codec[32];
} s_conf_codecs[SS_MAX_CONF_CODECS];

static const char *conf_first_codec(const struct medut_conf *conf)
{
	int i;
	for (i = 0; i < SS_MAX_CONF_CODECS; i++) {
		if (s_conf_codecs[i].conf == conf)
			return s_conf_codecs[i].codec[0] ?
				s_conf_codecs[i].codec : NULL;
	}
	return NULL;
}

static void conf_set_first_codec(const struct medut_conf *conf,
				 const char *codec)
{
	int i;
	for (i = 0; i < SS_MAX_CONF_CODECS; i++) {
		if (s_conf_codecs[i].conf == conf) {
			strncpy(s_conf_codecs[i].codec, codec,
				sizeof(s_conf_codecs[i].codec) - 1);
			s_conf_codecs[i].codec[
				sizeof(s_conf_codecs[i].codec) - 1] = '\0';
			return;
		}
	}
	for (i = 0; i < SS_MAX_CONF_CODECS; i++) {
		if (!s_conf_codecs[i].conf) {
			s_conf_codecs[i].conf = conf;
			strncpy(s_conf_codecs[i].codec, codec,
				sizeof(s_conf_codecs[i].codec) - 1);
			s_conf_codecs[i].codec[
				sizeof(s_conf_codecs[i].codec) - 1] = '\0';
			return;
		}
	}
}

static void conf_forget(const struct medut_conf *conf)
{
	int i;
	for (i = 0; i < SS_MAX_CONF_CODECS; i++) {
		if (s_conf_codecs[i].conf == conf) {
			s_conf_codecs[i].conf = NULL;
			s_conf_codecs[i].codec[0] = '\0';
			return;
		}
	}
}

JNIEXPORT jboolean JNICALL
Java_com_softstudio_sdkone_SoftStudio_conferenceAddCall(
		JNIEnv *env, jclass clazz, jlong conf, jlong call)
{
	struct medut_call *lc = (struct medut_call *)(intptr_t)call;
	struct mdt_audio *au;
	medut_ev_media_stats_t st;
	const char *codec;
	const char *first;
	(void)env;
	(void)clazz;

#if !SS_FEATURE_CONFERENCE
	return JNI_FALSE;  /* conference off in this build — see conferenceCreate */
#endif
	if (!conf || !lc || !lc->ec)
		return JNI_FALSE;
	au = mdt_call_audio(lc->ec);
	if (!au)
		return JNI_FALSE;

	/* Transcoding gate: refuse a cross-codec member when the
	 * feature is off. */
	codec = NULL;
	if (medut_call_get_stats((medut_call_handle_t)call, &st) == 0)
		codec = st.codec_name;
	first = conf_first_codec((const struct medut_conf *)(intptr_t)conf);
	if (codec && codec[0] && first && first[0] &&
	    strcasecmp(codec, first) != 0 &&
	    !SS_FEATURE_TRANSCODE) {
		return JNI_FALSE;
	}
	if (codec && codec[0] && !first)
		conf_set_first_codec(
			(const struct medut_conf *)(intptr_t)conf, codec);

	return ss_conf_add_call((struct medut_conf *)(intptr_t)conf, au) == 0 ?
		JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_com_softstudio_sdkone_SoftStudio_conferenceRemoveCall(
		JNIEnv *env, jclass clazz, jlong conf, jlong call)
{
	struct medut_call *lc = (struct medut_call *)(intptr_t)call;
	struct mdt_audio *au;
	(void)env;
	(void)clazz;

#if !SS_FEATURE_CONFERENCE
	return JNI_FALSE;  /* conference off in this build — see conferenceCreate */
#endif
	if (!conf || !lc || !lc->ec)
		return JNI_FALSE;
	au = mdt_call_audio(lc->ec);
	if (!au)
		return JNI_FALSE;
	return ss_conf_remove_call((struct medut_conf *)(intptr_t)conf, au)
		== 0 ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jint JNICALL
Java_com_softstudio_sdkone_SoftStudio_conferenceMemberCount(
		JNIEnv *env, jclass clazz, jlong conf)
{
	(void)env;
	(void)clazz;

#if !SS_FEATURE_CONFERENCE
	return 0;  /* conference off in this build — see conferenceCreate */
#endif
	if (!conf)
		return 0;
	return (jint)ss_conf_member_count(
		(const struct medut_conf *)(intptr_t)conf);
}

JNIEXPORT void JNICALL
Java_com_softstudio_sdkone_SoftStudio_conferenceDestroy(
		JNIEnv *env, jclass clazz, jlong conf)
{
	(void)env;
	(void)clazz;

	if (conf) {
		conf_forget((const struct medut_conf *)(intptr_t)conf);
#if SS_FEATURE_CONFERENCE
		ss_conf_destroy((struct medut_conf *)(intptr_t)conf);
#endif
	}
}

/* VAD: latest TX-frame result (1 = voiced).  False when the VAD
 * is not in this build. */
JNIEXPORT jboolean JNICALL
Java_com_softstudio_sdkone_SoftStudio_isVoiceActive(
		JNIEnv *env, jclass clazz)
{
	(void)env;
	(void)clazz;
#ifdef SOFTSTUDIO_VAD
	return ss_vad_is_voiced() ? JNI_TRUE : JNI_FALSE;
#else
	return JNI_FALSE;
#endif
}

/* Additive voice: the full APM chain (AEC3 + NS + AGC) on, or off.
 * The echo backend is fixed at init — a build with the APM starts on
 * WEBRTC, a build without it starts on the suppressor (core.c
 * default, patch #15) — and SUPPRESSOR <-> WEBRTC cannot switch at
 * runtime (medut_set_aec_mode allows only OFF <-> init-mode), so
 * "off" disables the init backend rather than switching to the
 * suppressor: the call keeps working, with no echo control, until
 * the app re-inits.  Returns false when the build has no APM (the
 * on-toggle is a no-op there — the suppressor stays as it was). */
JNIEXPORT jboolean JNICALL
Java_com_softstudio_sdkone_SoftStudio_setAdditiveVoice(
		JNIEnv *env, jclass clazz, jboolean on)
{
	int err;
	(void)env;
	(void)clazz;

	if (on) {
#if SS_FEATURE_ADDITIVE_VOICE
		/* Init mode is already WEBRTC in this build, so this
		 * re-enables the APM backend (a no-op mode switch). */
		err = medut_set_aec_mode(MEDUT_AEC_WEBRTC);
		medut_set_ns(true);
		medut_set_agc(true);
		return err == 0 ? JNI_TRUE : JNI_FALSE;
#else
		(void)err;
		return JNI_FALSE;
#endif
	}

	/* Off: disable the init backend (the APM when it is in the
	 * build).  NOT a switch to the suppressor — that switch needs a
	 * re-init.  A build with ss_additive_voice=off starts on the
	 * suppressor instead, so its calls keep echo control. */
	medut_set_aec(false);
	medut_set_ns(false);
	medut_set_agc(false);
	return JNI_TRUE;
}

JNIEXPORT void JNICALL
Java_com_softstudio_sdkone_SoftStudio_ssJniShutdown(
		JNIEnv *env, jclass clazz)
{
	(void)env;
	(void)clazz;
	ss_jni_shutdown();
}
