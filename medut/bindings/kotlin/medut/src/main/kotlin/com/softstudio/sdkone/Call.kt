package com.softstudio.sdkone

import com.softstudio.sdkone.internal.EventReleaser
import com.softstudio.sdkone.internal.Native
import com.softstudio.sdkone.internal.RawCallInfo
import com.softstudio.sdkone.internal.RawStats
import java.util.UUID

/**
 * A call, incoming or outgoing.
 *
 * Safe to keep for as long as you hold it, including after it has ended: an
 * ended call keeps its terminal state event, which owns the native call's last
 * reference, until this object becomes unreachable.  Don't keep ended calls
 * around in bulk; keep a [CallInfo].
 *
 * Operations on an ended call throw [SdkOneError.Code.CALL_ENDED], except
 * [hangup], which is a no-op then.  After [SdkOne.shutdown] everything throws
 * [SdkOneError.Code.NOT_RUNNING].
 */
class Call internal constructor(
    internal val handle: Long,
    internal val generation: Long,
    val account: Account?,
    initialState: CallState,
    val isOutgoing: Boolean,
    /** The far end: the dialled URI for an outgoing call, the From URI for an
     *  incoming one. */
    val remoteUri: String,
    val remoteDisplayName: String?,
) {
    /** Stable identity, e.g. for a Telecom connection or a notification. */
    val id: UUID = UUID.randomUUID()

    /** The state from the latest call-state event. */
    @Volatile var state: CallState = initialState
        private set

    val isEnded: Boolean get() = state.isTerminal

    /** Why the call ended, once it has: the error the terminal event carried
     *  (null for a normal hangup) and the reason text. */
    @Volatile var endError: SdkOneError? = null
        private set
    @Volatile var endReason: String? = null
        private set

    private var holdsTerminalEvent = false

    /** The installed media tap; read on the audio thread (MediaTapSink). */
    @Volatile internal var mediaTap: MediaTapListener? = null

    /** This side asked to end the call ([hangup] / [reject]), so a terminal
     *  state is local, not the far end's doing.  Telecom reports it so. */
    @Volatile internal var endRequestedLocally = false

    /** This side placed the call as video ([Account.callVideo]). */
    @Volatile var videoRequested = false
        internal set

    /** The peer offered video on this call — the incoming offer, or a
     *  re-INVITE upgrade; set from [SdkOneEvent.VideoOffer].  For an
     *  outgoing video call this stays false: we offered, the peer did
     *  not — read [hasVideo] after the call is established instead. */
    @Volatile var videoOffered = false
        internal set

    /** The camera attached to this call, if any. */
    @Volatile private var attachedCamera: VideoCamera? = null

    override fun toString() = "Call($remoteUri, $state)"

    internal fun update(newState: CallState) {
        state = newState
    }

    /** Keep the terminal event until this object is unreachable.  Returns
     *  false if one is already held (the caller then releases it). */
    @Synchronized
    internal fun takeTerminalEvent(ev: Long, newState: CallState, error: SdkOneError?,
                                   reason: String?): Boolean {
        state = newState
        endError = error
        endReason = reason
        if (holdsTerminalEvent) return false
        holdsTerminalEvent = true
        EventReleaser.releaseWhenUnreachable(this, ev)
        return true
    }

    // ── Control ──────────────────────────────────────────────────────────

    /** Answer an incoming call.  With Telecom, call it from
     *  `Connection.onAnswer`, once Telecom has set the audio mode. */
    fun answer() {
        SdkOne.platform?.onCallStarting(this)
        perform("medut_call_answer") { Native.callAnswer(it) }
    }

    /** Answer an incoming video call audio-only: video is switched off
     *  for this call first (best-effort — a failure to switch it off
     *  never blocks the answer) and the call is answered.  The answer
     *  still carries the video m-line, marked inactive, so a
     *  standards-compliant peer must not send video. */
    fun answerAudioOnly() {
        runCatching { setVideo(false) }
        answer()
    }

    /** End the call (BYE, or CANCEL while it is being set up).  A no-op on a
     *  call that already ended. */
    fun hangup() {
        if (isEnded) return
        endRequestedLocally = true
        perform("medut_call_hangup") { Native.callHangup(it) }
    }

    /** End with a SIP status: for an unanswered incoming call this is the
     *  final response, e.g. 486 Busy Here or 603 Decline. */
    @JvmOverloads
    fun reject(statusCode: Int = 486, reason: String? = null) {
        endRequestedLocally = true
        perform("medut_call_reject") { Native.callReject(it, statusCode, reason) }
    }

    fun hold() = perform("medut_call_hold") { Native.callHold(it) }

    fun resume() = perform("medut_call_resume") { Native.callResume(it) }

    /** True while the call is on hold, either side. */
    val isHeld: Boolean
        get() = runCatching { read("medut_call_is_held") { Native.callIsHeld(it) } }.getOrDefault(false)

    /** Send one DTMF digit: 0-9, *, #, A-D. */
    fun sendDtmf(digit: Char) {
        if (digit !in "0123456789*#ABCDabcd") {
            throw SdkOneException(SdkOneError.fromRaw(-1)!!, "medut_call_send_dtmf")
        }
        perform("medut_call_send_dtmf") { Native.callSendDtmf(it, digit) }
    }

    /** Add a header to later requests in this dialog (re-INVITE, BYE, REFER). */
    fun addHeader(name: String, value: String) =
        perform("medut_call_add_header") { Native.callAddHeader(it, name, value) }

    // ── Transfer ─────────────────────────────────────────────────────────

    /** Blind transfer (REFER).  If refused, a [SdkOneEvent.TransferFailed]
     *  arrives and this call stays up. */
    fun transfer(uri: String) = perform("medut_call_transfer") { Native.callTransfer(it, uri) }

    /** Attended transfer: REFER with Replaces, bridging this call to
     *  [consultation], an established call to the transfer target. */
    fun attendedTransfer(consultation: Call) {
        if (consultation.generation != generation) {
            throw SdkOneException(SdkOneError(SdkOneError.Code.NOT_RUNNING), "medut_call_attended_transfer")
        }
        perform("medut_call_attended_transfer") {
            Native.callAttendedTransfer(it, consultation.handle)
        }
    }

    /** Follow an incoming REFER ([SdkOneEvent.TransferRequest]): place the
     *  call to the target, linked so the transferor learns the outcome.  This
     *  call stays up; end it when the new one connects. */
    fun acceptTransfer(): Call = read("medut_call_transfer_accept") { h ->
        if (isEnded) throw SdkOneException(SdkOneError(SdkOneError.Code.CALL_ENDED), "medut_call_transfer_accept")
        val out = LongArray(1)
        check(Native.callTransferAccept(h, out), "medut_call_transfer_accept")
        if (out[0] == 0L) throw SdkOneException(SdkOneError.fromRaw(-2)!!, "medut_call_transfer_accept")
        SdkOne.registry.trackCall(out[0], account, CallState.CALLING, isOutgoing = true,
            remoteUri = "", remoteDisplayName = null)
    }

    /** Refuse an incoming REFER; this call stays up.  603 is "declined",
     *  486 "busy". */
    @JvmOverloads
    fun rejectTransfer(statusCode: Int = 603, reason: String? = null) =
        perform("medut_call_transfer_reject") { Native.callTransferReject(it, statusCode, reason) }

    // ── Audio ────────────────────────────────────────────────────────────

    /** Mute the microphone for this call. */
    fun setMuted(muted: Boolean) = perform("medut_audio_mute") { Native.audioMute(it, muted) }

    val isMuted: Boolean
        get() = runCatching { read("medut_audio_is_muted") { Native.audioIsMuted(it) } }.getOrDefault(false)

    /** Silence the far end's audio for this call. */
    fun setReceiveMuted(muted: Boolean) =
        perform("medut_audio_mute_rx") { Native.audioMuteRx(it, muted) }

    /**
     * Tap this call's PCM in both directions, or remove the tap with null.
     * See [MediaTapListener] for the threading rules.  The tap goes away
     * with the call.
     */
    fun setMediaTap(listener: MediaTapListener?) {
        mediaTap = listener
        try {
            perform("medut_call_set_media_tap") { Native.callSetMediaTap(it, listener != null) }
        } catch (e: SdkOneException) {
            mediaTap = null
            throw e
        }
    }

    /** Record both directions, mixed, to a WAV file. */
    fun startRecording(path: String) =
        perform("medut_call_record_start") { Native.callRecordStart(it, path) }

    fun stopRecording() =
        perform("medut_call_record_stop", allowEnded = true) { Native.callRecordStop(it) }

    // ── Media tuning ─────────────────────────────────────────────────────

    /** DSCP for this call's RTP, e.g. 46 (EF). */
    fun setDscp(dscp: Int) = perform("medut_call_set_dscp_rtp") { Native.callSetDscpRtp(it, dscp) }

    /** End the call after this long without inbound RTP; 0 disables. */
    fun setRtpTimeout(seconds: Int) =
        perform("medut_call_set_rtp_timeout") { Native.callSetRtpTimeout(it, seconds) }

    /** Encoder bit rate in bps; 0 returns to the negotiated rate. */
    fun setBitrate(bps: Int) = perform("medut_call_set_bitrate") { Native.callSetBitrate(it, bps) }

    /**
     * Per-call codec list (v14, C9), "name[/srate[/ch]],..." in offer
     * order — e.g. "opus/48000/1" for Opus-only.  null clears it.  The
     * list is consulted at the next media build (a re-INVITE that
     * rebuilds media): the initial offer is built before the app holds
     * the call, so for the first offer use [SdkOne.setCodecLock].
     */
    fun setCodecList(codecs: String?) =
        perform("medut_call_set_codec_list") { Native.callSetCodecList(it, codecs) }

    // ── Video ────────────────────────────────────────────────────────────

    /**
     * Add video to this call, or remove it: the direction flips and a
     * re-INVITE goes out; the change takes effect when the peer
     * answers it — watch [SdkOneEvent.VideoOffer] or read [hasVideo].
     * Throws on an OFF build (no video stream) and when the call has
     * no dialog yet.
     */
    fun setVideo(enabled: Boolean) =
        perform("medut_call_set_video") { Native.callSetVideo(it, enabled) }

    /** True when this call negotiated a video stream — a video codec is
     *  set in either direction.  False while the call is only offered
     *  video, or after the peer removes it. */
    val hasVideo: Boolean
        get() = runCatching { read("medut_call_has_video") { Native.callHasVideo(it) } }.getOrDefault(false)

    /** True when the peer's latest SDP offers video on this call —
     *  readable from ringing on, before the call is answered, where
     *  [hasVideo] is still false because nothing is negotiated yet. */
    val offerHasVideo: Boolean
        get() = runCatching { read("medut_call_offer_has_video") { Native.callOfferHasVideo(it) } }.getOrDefault(false)

    /** Video counters for this call:
     *  `"video=1;enabled=..;frames_tx=..;frames_rx=..;packets_rx=..;fir=..;pli=..;"`.
     *  Returns `"video=0;"` when there is no video (OFF build,
     *  audio-only call).  Never throws. */
    fun videoStats(): String =
        runCatching { SoftStudio.getVideoStats(handle) }.getOrDefault("video=0;")

    /**
     * Attach the camera to this call, or detach it with null.  The
     * camera pushes its I420 frames into this call's encoder; a
     * camera attached here before is detached first (its frames stop).
     * The camera itself is started/stopped by the app
     * ([VideoCamera.open] / [VideoCamera.close]); this only routes its
     * frames.  Pure routing, so it is safe to call in an OFF build —
     * the frames simply never flow there.
     */
    fun attachCamera(camera: VideoCamera?) {
        val prev = attachedCamera
        attachedCamera = camera
        if (prev != null && prev !== camera) prev.setCall(0)
        camera?.setCall(handle)
    }

    /**
     * Receive decoded remote frames.  Engine-wide, not per call: the
     * frames carry the call handle, so one listener serves all calls;
     * pass null to clear it.  The app renders them — the SDK provides
     * no renderer (use a Surface/TextureView).  Throws
     * [UnsatisfiedLinkError] in an OFF build, like the other
     * video natives.
     */
    fun setRemoteFrameListener(listener: VideoFrameListener?) =
        SoftStudio.videoSetFrameListener(listener)

    // ── Observability ────────────────────────────────────────────────────

    val iceState: IceState
        get() = runCatching { read("medut_call_ice_state") { IceState.of(Native.callIceState(it)) } }
            .getOrDefault(IceState.CLOSED)

    /** Facts about the call: peer, Call-ID, direction, duration.  After the
     *  call ends only state and duration are still filled in. */
    fun info(): CallInfo = read("medut_call_get_info") { h ->
        val raw = RawCallInfo()
        check(Native.callGetInfo(h, raw), "medut_call_get_info")
        CallInfo.from(raw)
    }

    /** Current media statistics. */
    fun stats(): MediaStats = read("medut_call_get_stats") { h ->
        val raw = RawStats()
        check(Native.callGetStats(h, raw), "medut_call_get_stats")
        MediaStats.from(raw)
    }

    // ── Internal ─────────────────────────────────────────────────────────

    private fun <T> read(operation: String, body: (Long) -> T): T =
        SdkOne.gate.read(generation, operation) { body(handle) }

    private fun perform(operation: String, allowEnded: Boolean = false, fn: (Long) -> Int) {
        read(operation) { h ->
            if (!allowEnded && isEnded) {
                throw SdkOneException(SdkOneError(SdkOneError.Code.CALL_ENDED), operation)
            }
            check(fn(h), operation)
        }
    }
}
