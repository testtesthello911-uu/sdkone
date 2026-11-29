package com.softstudio.sdkone

import android.content.Context
import com.softstudio.sdkone.JitterBufferType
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
 *   - v6.4 hangup watcher: setHangupWatch / getHangupWatchConfig
 *     (default ON: refresh 20 s, quiet 3.5 s, ack 9 s).  The watcher
 *     is driven automatically from SdkOne's events once the engine
 *     is up; no app code is needed beyond init().
 *   - VAD: isVoiceActive() — the latest TX frame voiced/unvoiced.
 *     The VAD never modifies the audio; Opus DTX is switched on by
 *     init() when the VAD is in the build.
 *   - additive voice runtime toggle: setAdditiveVoice (APM AEC3 +
 *     NS + AGC on, or all echo control off — the backend is fixed
 *     at init, so off does not switch to the suppressor; a build
 *     with ss_additive_voice=off starts on the suppressor instead).
 *   - features(): the compiled-in feature list ("name=0/1;...").
 *
 * init() starts SdkOne with traceSip=true (the watcher needs the SIP
 * trace to see BYE/CANCEL and in-dialog INVITE failures) and a 2 s
 * stats interval, and applies the config-level gates from the
 * compiled-in feature list: rtpTimeoutSeconds 60/0, jitter buffer
 * adaptive/fixed, TURN server passed only when on, Opus DTX on
 * when the VAD is in the build, watcher enabled only when it is in
 * the build.  The app can pass its own SdkOneConfig; the fields
 * above are forced from the feature list.
 */
object SoftStudio {

    init {
        // The natives that need no engine (version, features,
        // hwVideoProbe, isVoiceActive) must work before init() — and
        // the SmokeTest calls version() with no Context — so load the
        // library when the class is first used, not in init().
        System.loadLibrary("sdkone")
    }

    /** Start the engine.  Must be called once, from the main thread. */
    @JvmStatic
    @JvmOverloads
    fun init(context: Context, config: SdkOneConfig = SdkOneConfig()) {
        // Probe the device for hardware video codecs and register the
        // ones it reports (before the first call can allocate video,
        // so the HW codec wins over the software one with the same
        // name).  Returns 0 on a device with no hardware video.
        hwVideoProbe()
        // The compiled-in feature list decides the config-level gates:
        // rtp_timeout (60 s when on, 0 when off), jitter buffer
        // (adaptive when on, fixed when off), TURN (the configured
        // server is passed only when on), Opus DTX (on when the VAD
        // is in the build — the VAD is what makes DTX safe), and the
        // hangup watcher (enabled only when it is in the build).
        // traceSip=true is forced: the watcher needs the SIP trace
        // to see BYE/CANCEL and in-dialog INVITE failures.
        val f = Features.map
        val cfg = config.copy(
            traceSip = true,
            statsIntervalMs = 2000,
            rtpTimeoutSeconds = if (f["rtp_timeout"] == true) 60 else 0,
            jitterBufferType = if (f["jitter_buffer"] == true)
                JitterBufferType.ADAPTIVE else JitterBufferType.FIXED,
            turnServer = if (f["turn"] == true) config.turnServer else null,
            opus = config.opus.copy(
                discontinuousTransmission = if (f["vad"] == true) true
                    else config.opus.discontinuousTransmission,
            ),
        )
        SdkOneAndroid.start(context, cfg)
        if (f["watcher"] == true) setHangupWatch(true, 300000, 8000, 15000)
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
