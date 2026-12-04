package com.softstudio.sdkone

import android.content.Context
import com.softstudio.sdkone.SdkOne
import com.softstudio.sdkone.SdkOneConfig
import com.softstudio.sdkone.android.SdkOneAndroid

/**
 * SoftStudio — the Java/Kotlin API of the SoftStudio AAR.
 *
 * The calling API itself is SdkOne's Kotlin binding (com.softstudio.sdkone.SdkOne,
 * Account, Call, SdkOneAndroid for the Android start, SdkOneTelecom for
 * the system call UI, SdkOnePush for push wake-up).  This object adds
 * the SoftStudio-specific surface that SdkOne does not have:
 *
 *   - video (VP8/VP9): videoSetEnabled / videoSetPreferredCodec /
 *     videoHasVideo / videoPushFrame (the camera pushes I420 frames) /
 *     videoSetFrameListener (decoded frames arrive here) /
 *     getVideoStats.  The camera helper is VideoCamera (Java).
 *   - audio conference (mixminus): conferenceCreate / AddCall /
 *     RemoveCall / MemberCount / Destroy.
 *   - v6.4 hangup watcher: setHangupWatch / getHangupWatchConfig.
 *     The watcher is driven automatically from SdkOne's events once
 *     the engine is up.  init() enables it ONLY when the app has
 *     supplied timings through the hangupWatch*Ms properties below
 *     — the SDK ships no timings of its own (an earlier doc claimed
 *     "default ON: refresh 20 s, quiet 3.5 s, ack 9 s"; those were
 *     the SoftDial voice-engine AAR's values, never this code's).
 *   - VAD: isVoiceActive() — the latest TX frame voiced/unvoiced.
 *     The VAD never modifies the audio; Opus DTX is the app's own
 *     choice via SdkOneConfig.opus (init() does not switch it).
 *   - additive voice runtime toggle: setAdditiveVoice (APM AEC3 +
 *     NS + AGC on, or all echo control off — the backend is fixed
 *     at init, so off does not switch to the suppressor; a build
 *     with ss_additive_voice=off starts on the suppressor instead).
 *   - features(): the compiled-in feature list ("name=0/1;...").
 *
 * init() starts SdkOne with the app-supplied policies held in the
 * properties below (app-control rule: the app supplies every value;
 * the SDK bakes none).  Shipped state is neutral: SIP trace OFF,
 * stats interval 0 (engine default), RTP timeout 0 (off), watcher
 * not enabled.  Two compiled-in feature gates still apply on top:
 * the rtp_timeout gate caps the app's RTP-timeout value (a build
 * without the feature always runs 0), and the TURN server from the
 * app's config is passed only when the turn feature is compiled in.
 * Note: the hangup watcher needs the SIP trace to see BYE/CANCEL
 * and in-dialog INVITE failures — an app that enables the watcher
 * should also set sipTraceEnabled.
 */
object SoftStudio {

    init {
        // The natives that need no engine (version, features,
        // hwVideoProbe, isVoiceActive) must work before init() — and
        // the SmokeTest calls version() with no Context — so load the
        // library when the class is first used, not in init().
        System.loadLibrary("sdkone")
    }

    // ---- App-supplied policies (set BEFORE init(); the SDK ships
    // neutral values and never overrides the app). ----

    /** SIP trace on/off.  Default false (off).  The hangup watcher
     *  needs the trace; see the class doc. */
    @JvmStatic
    var sipTraceEnabled: Boolean = false

    /** Stats callback interval in ms; 0 = engine default.  The SDK
     *  previously forced 2000 ms; the value is the app's now. */
    @JvmStatic
    var statsIntervalMs: Int = 0

    /** RTP inactivity timeout in seconds; 0 = off.  Still capped by
     *  the compiled-in rtp_timeout feature gate. */
    @JvmStatic
    var rtpTimeoutSeconds: Int = 0

    /** Hangup-watcher timings in ms.  All zero (the shipped state)
     *  means init() does not enable the watcher; the app supplies
     *  refresh/quiet/ack to enable it (and should also enable the
     *  SIP trace).  The SDK previously forced 300 s / 8 s / 15 s. */
    @JvmStatic
    var hangupWatchRefreshMs: Int = 0

    /** See [hangupWatchRefreshMs]. */
    @JvmStatic
    var hangupWatchQuietMs: Int = 0

    /** See [hangupWatchRefreshMs]. */
    @JvmStatic
    var hangupWatchAckMs: Int = 0

    /** Start the engine.  Must be called once, from the main thread. */
    @JvmStatic
    @JvmOverloads
    fun init(context: Context, config: SdkOneConfig = SdkOneConfig()) {
        // Probe the device for hardware video codecs and register the
        // ones it reports (before the first call can allocate video,
        // so the HW codec wins over the software one with the same
        // name).  Returns 0 on a device with no hardware video.
        hwVideoProbe()
        // App-control rule: every policy value comes from the app —
        // the properties above and the SdkOneConfig it passed.  The
        // SDK forces nothing.  Only two compiled-in feature gates
        // remain: rtp_timeout caps the app's RTP-timeout value, and
        // the app's TURN server is passed only when the turn feature
        // is compiled in.  Jitter-buffer type and Opus DTX are the
        // app's config values, passed through untouched.
        val f = Features.map
        val trace = sipTraceEnabled
        val stats = statsIntervalMs
        val rtpTimeout =
            if (f["rtp_timeout"] == true) rtpTimeoutSeconds else 0
        val cfg = config.copy(
            traceSip = trace,
            statsIntervalMs = stats,
            rtpTimeoutSeconds = rtpTimeout,
            turnServer = if (f["turn"] == true) config.turnServer else null,
        )
        SdkOneAndroid.start(context, cfg)
        // Watcher: enabled only when the app supplied timings (and
        // the watcher feature is compiled in).  Zero timings = the
        // app did not ask for it; the SDK enables nothing itself.
        if (f["watcher"] == true && hangupWatchRefreshMs > 0) {
            setHangupWatch(
                true,
                hangupWatchRefreshMs,
                hangupWatchQuietMs,
                hangupWatchAckMs,
            )
        }
    }

    /** Stop the engine: ends every call, unregisters, frees the
     *  watcher poll thread.  Accounts and calls from before this
     *  call stop working. */
    @JvmStatic
    fun shutdown() {
        ssJniShutdown()
        SdkOne.shutdown()
    }

    /** SdkOne library version string. */
    @JvmStatic
    external fun version(): String

    /** Compiled-in features, "name=0/1;name=0/1;...".  See Features. */
    @JvmStatic
    external fun features(): String

    /** The Java event listener (for callers that do not use the
     *  Kotlin SdkOne listeners).  May be null to clear it. */
    @JvmStatic
    external fun setListener(listener: SoftStudioListener?)

    /** Hangup watcher: on/off + timings in ms.  Refresh 5000–300000,
     *  quiet 1500–30000, ack 3000–30000; out-of-range values are
     *  rejected (returns false, old config kept).  Applies to the
     *  NEXT call, never mid-call.  v14 defaults: refresh 300 s,
     *  quiet-probe 8 s, ack 15 s. */
    @JvmStatic
    external fun setHangupWatch(
        on: Boolean,
        refreshMs: Int,
        quietMs: Int,
        ackMs: Int,
    ): Boolean

    /** Current watcher config: [enabled, refreshMs, quietMs, ackMs]. */
    @JvmStatic
    external fun getHangupWatchConfig(): IntArray

    /** Video on/off for the whole engine (default on).  Returns the
     *  new state. */
    @JvmStatic
    external fun videoSetEnabled(on: Boolean): Boolean

    /** Preferred video codec for the SDP offer ORDER ("VP8" default,
     *  or "VP9").  Only the order changes: both codecs stay offered,
     *  PT96 is always VP8 and PT97 always VP9, and the peer's answer
     *  still decides the negotiated codec.  Set before the first call.
     *  Returns 0, or an error code for a null/unknown name. */
    @JvmStatic
    external fun videoSetPreferredCodec(name: String): Int

    /** True when this call negotiated a video stream. */
    @JvmStatic
    external fun videoHasVideo(call: Long): Boolean

    /** Push one packed I420 frame (w x h, timestamp in microseconds)
     *  into the call's video encoder.  Called from the camera thread;
     *  drops the frame when the encoder is busy. */
    @JvmStatic
    external fun videoPushFrame(
        call: Long,
        data: ByteArray,
        w: Int,
        h: Int,
        tsUs: Long,
    ): Boolean

    /** Decoded remote frames arrive here.  May be null to clear it. */
    @JvmStatic
    external fun videoSetFrameListener(listener: VideoFrameListener?)

    /** Video counters for a call:
     *  "video=1;enabled=..;frames_tx=..;frames_rx=..;packets_rx=..;fir=..;pli=..;"
     *  (fir/pli are the RTCP feedback packets sent on this call). */
    @JvmStatic
    external fun getVideoStats(call: Long): String

    /** Probe the device for hardware video codecs (VP8/VP9/H.264/AV1)
     *  and register the ones it reports.  Returns the bitmask of the
     *  registered codecs (SS_HW_VP8=1, VP9=2, H264=4, AV1=8); 0 means
     *  no hardware video on this device — the software VP8/VP9 are
     *  used instead.  Called from init() before the first call. */
    @JvmStatic
    external fun hwVideoProbe(): Int

    /** VAD: true when the latest TX frame was voiced.  False when
     *  the VAD is not in this build.  The VAD never modifies the
     *  audio — it only reports (Opus DTX is what suppresses the
     *  silence, and it is switched on by init() when the VAD is
     *  in the build). */
    @JvmStatic
    external fun isVoiceActive(): Boolean

    /** Create an audio conference (mixminus).  Returns the handle. */
    @JvmStatic
    external fun conferenceCreate(): Long

    /** Add a call (its mdt_audio) to a conference. */
    @JvmStatic
    external fun conferenceAddCall(conf: Long, call: Long): Boolean

    /** Remove a call from a conference. */
    @JvmStatic
    external fun conferenceRemoveCall(conf: Long, call: Long): Boolean

    /** Number of calls currently in the conference. */
    @JvmStatic
    external fun conferenceMemberCount(conf: Long): Int

    /** Destroy a conference (does not end its calls). */
    @JvmStatic
    external fun conferenceDestroy(conf: Long)

    /** Additive voice: the full APM chain (AEC3 + NS + AGC) on, or
     *  the built-in half-duplex suppressor with NS/AGC off.  Returns
     *  false when the build has no APM (AEC3 unavailable) — the
     *  suppressor is used instead, so the call still works. */
    @JvmStatic
    external fun setAdditiveVoice(on: Boolean): Boolean

    @JvmStatic
    private external fun ssJniShutdown()
}
