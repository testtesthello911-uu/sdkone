package com.softstudio.sdkone.internal

import com.softstudio.sdkone.AccountConfig
import com.softstudio.sdkone.SdkOneConfig
import java.nio.ByteBuffer

/**
 * One native method per medut.h function (sdkone_jni.c).  Handles cross as
 * `Long`; out-parameters as one-element arrays or Raw* holders.  Nothing
 * here checks lifetimes: callers go through [Gate].
 */
internal object Native {
    init {
        NativeLoader.load()
    }

    // Lifecycle
    @JvmStatic external fun version(): String
    @JvmStatic external fun strerror(err: Int): String
    @JvmStatic external fun configDefaults(out: RawConfig)
    @JvmStatic external fun stackInit(config: SdkOneConfig): Int
    @JvmStatic external fun setEventHandler(): Int
    @JvmStatic external fun isInitialized(): Boolean
    @JvmStatic external fun shutdown()
    @JvmStatic external fun eventRelease(ev: Long)

    // Accounts
    @JvmStatic external fun accountCreate(config: AccountConfig, out: LongArray): Int
    @JvmStatic external fun accountDestroy(account: Long)
    @JvmStatic external fun accountRegister(account: Long): Int
    @JvmStatic external fun accountUnregister(account: Long): Int
    @JvmStatic external fun accountCancelRetry(account: Long): Int
    @JvmStatic external fun accountRetryNow(account: Long): Int
    @JvmStatic external fun accountKeepaliveNow(account: Long): Int
    @JvmStatic external fun accountRefreshRegistration(account: Long): Int
    @JvmStatic external fun accountSetRetryPolicy(
        account: Long, initialMs: Int, maxMs: Int, backoff: Float, maxAttempts: Int): Int
    @JvmStatic external fun accountSetIceServers(account: Long, servers: RawIceServers, policy: Int): Int
    @JvmStatic external fun accountSetIceEnabled(account: Long, on: Boolean): Int
    @JvmStatic external fun accountSetPushToken(account: Long, token: String?): Int
    @JvmStatic external fun accountAddHeader(account: Long, name: String, value: String): Int
    @JvmStatic external fun accountAddRegisterHeader(account: Long, name: String, value: String): Int
    @JvmStatic external fun accountSubscribePresence(account: Long, uri: String): Int
    @JvmStatic external fun accountUnsubscribePresence(account: Long, uri: String): Int
    @JvmStatic external fun accountPublishPresence(account: Long, status: Int): Int
    @JvmStatic external fun accountSet100rel(account: Long, mode: Int): Int
    @JvmStatic external fun accountForeach(): LongArray
    @JvmStatic external fun accountGetAor(account: Long): String?
    @JvmStatic external fun accountGetRegState(account: Long): Int
    @JvmStatic external fun messageSend(account: Long, to: String, body: String, contentType: String?): Int

    // Calls
    @JvmStatic external fun callInvite(account: Long, uri: String, out: LongArray): Int
    @JvmStatic external fun callAnswer(call: Long): Int
    @JvmStatic external fun callHangup(call: Long): Int
    @JvmStatic external fun callReject(call: Long, statusCode: Int, reason: String?): Int
    @JvmStatic external fun callHold(call: Long): Int
    @JvmStatic external fun callResume(call: Long): Int
    @JvmStatic external fun callIsHeld(call: Long): Boolean
    @JvmStatic external fun callSendDtmf(call: Long, digit: Char): Int
    @JvmStatic external fun callTransfer(call: Long, uri: String): Int
    @JvmStatic external fun callAddHeader(call: Long, name: String, value: String): Int
    @JvmStatic external fun callTransferAccept(call: Long, out: LongArray): Int
    @JvmStatic external fun callTransferReject(call: Long, statusCode: Int, reason: String?): Int
    @JvmStatic external fun callAttendedTransfer(call: Long, consultation: Long): Int
    @JvmStatic external fun callForeach(): LongArray
    @JvmStatic external fun callGetAccount(call: Long): Long
    @JvmStatic external fun callGetState(call: Long): Int
    @JvmStatic external fun callIceState(call: Long): Int
    @JvmStatic external fun callGetInfo(call: Long, out: RawCallInfo): Int
    @JvmStatic external fun callGetStats(call: Long, out: RawStats): Int
    @JvmStatic external fun callSetMediaTap(call: Long, on: Boolean): Int
    @JvmStatic external fun callSetDscpRtp(call: Long, dscp: Int): Int
    @JvmStatic external fun callSetRtpTimeout(call: Long, seconds: Int): Int
    @JvmStatic external fun callSetBitrate(call: Long, bps: Int): Int
    @JvmStatic external fun callRecordStart(call: Long, path: String): Int
    @JvmStatic external fun callRecordStop(call: Long): Int

    // Video, per call (sdkone_jni.c; defined in BOTH builds — OFF
    // returns ENOTSUP / false instead of throwing).
    @JvmStatic external fun callSetVideo(call: Long, enabled: Boolean): Int
    @JvmStatic external fun callHasVideo(call: Long): Boolean
    @JvmStatic external fun callOfferHasVideo(call: Long): Boolean
    @JvmStatic external fun videoSetEnabled(on: Boolean): Boolean
    @JvmStatic external fun audioMute(call: Long, on: Boolean): Int
    @JvmStatic external fun audioIsMuted(call: Long): Boolean
    @JvmStatic external fun audioMuteRx(call: Long, on: Boolean): Int

    // Audio, stack-wide
    @JvmStatic external fun setAec(on: Boolean)
    @JvmStatic external fun setAecMode(mode: Int): Int
    @JvmStatic external fun setAecSuppressionLevel(level: Float)
    /** Live AEC backend (v5.18): 0 off, 1 suppressor, 2 WebRTC, 3 WebRTC requested but fell back to suppressor. */
    @JvmStatic external fun getAecBackend(): Int
    @JvmStatic external fun setNs(on: Boolean)
    @JvmStatic external fun setRnnoise(on: Boolean)
    /** v14 (H-S1-1): RNNoise mode — 0 off, 1 encode-only, 2 encode+decode. */
    @JvmStatic external fun setRnnoiseMode(mode: Int)
    /** v14 (H-S1-3/G10): APM NS level — 0 kLow, 1 kModerate (default), 2 kHigh. */
    @JvmStatic external fun setNsLevel(level: Int)
    /** v14 (C8): G.711 <-> 48 kHz live-path transcode on/off (default true). */
    @JvmStatic external fun setTranscode(on: Boolean)
    /** v14 (S1-1): VAD on/off (default ON; AUTO maps to ON). */
    @JvmStatic external fun setVad(on: Boolean)
    /** v14 (S1-2): RTP port range; 0/0 restores the default 1024..49152. */
    @JvmStatic external fun setRtpPortRange(minPort: Int, maxPort: Int)
    @JvmStatic external fun setAgc(on: Boolean)
    @JvmStatic external fun setMicGainDb(db: Float)
    @JvmStatic external fun setSpeakerGainDb(db: Float)
    @JvmStatic external fun setJitterBuffer(minMs: Int, maxMs: Int)
    @JvmStatic external fun setJitterBufferType(type: Int)
    /** v14 (B-05 A3): initial JB depth in ms (0 = the minimum depth). */
    @JvmStatic external fun setJitterBufferInitMs(ms: Int)
    /** v14 (C2): audio driver — "auto", "aaudio" or "opensles".  Returns 0, or ENOENT when the driver is not registered. */
    @JvmStatic external fun setAudioDriver(name: String): Int
    @JvmStatic external fun getAudioDriver(): String?
    /** v14 (G5): driver buffer latency in ms — play, rec.  0 restores defaults (160/100). */
    @JvmStatic external fun setAudioLatencyMs(playMs: Int, recMs: Int)
    @JvmStatic external fun getAudioLatencyMs(out: IntArray): Int
    @JvmStatic external fun setAdaptiveBitrate(on: Boolean, minBps: Int, maxBps: Int)
    @JvmStatic external fun setOpusFecMinPct(pct: Int)
    @JvmStatic external fun audioListInputDevices(): Array<String?>
    @JvmStatic external fun audioListOutputDevices(): Array<String?>
    @JvmStatic external fun audioSetInputDevice(name: String?): Int
    @JvmStatic external fun audioSetOutputDevice(name: String?): Int
    @JvmStatic external fun audioUseExternal(on: Boolean): Int
    @JvmStatic external fun audioExternalPush(buf: ByteBuffer, samples: Int): Int
    @JvmStatic external fun audioExternalPull(buf: ByteBuffer, samples: Int): Int
    @JvmStatic external fun audioExternalFormat(out: IntArray): Int
    @JvmStatic external fun audioExternalIsActive(): Boolean
    @JvmStatic external fun audioExternalSetVoicePath(active: Boolean)

    // Network, pcap
    @JvmStatic external fun networkChanged(): Int
    @JvmStatic external fun networkSetInterfaceHandle(ifname: String, handle: Long): Int
    @JvmStatic external fun networkClearInterfaceHandle(ifname: String): Int
    @JvmStatic external fun networkSetMonitorInterval(seconds: Int): Int
    @JvmStatic external fun networkSetHandoverPolicy(reinviteCalls: Boolean, hangupOnFailure: Boolean): Int
    @JvmStatic external fun setStunServer(server: String?)
    @JvmStatic external fun setIceEnabled(on: Boolean)
    @JvmStatic external fun setDnsSrvFailover(on: Boolean)
    /** Global outbound proxy — null clears it.  Next-REGISTER scope. */
    @JvmStatic external fun setOutboundProxy(proxy: String?)
    /** Global TURN server + credentials — null server clears all three. */
    @JvmStatic external fun setTurnServer(server: String?, user: String?, pass: String?)
    /** Keep-alive probe interval; 0 disables the probe. */
    @JvmStatic external fun setKeepaliveIntervalMs(ms: Int)
    /** Global SRTP mode (MediaEncryption.value).  Returns 0 or an errno/state code. */
    @JvmStatic external fun setMediaEncryption(mode: Int): Int
    /** Address-family preference.  Start-time setting (see medut.h). */
    @JvmStatic external fun setPreferIpv6(prefer: Boolean)
    /** v14: pinned nameservers — null clears the pin.  Returns 0, or an errno. */
    @JvmStatic external fun setDnsNameservers(csv: String?): Int
    @JvmStatic external fun getDnsNameservers(): String?
    @JvmStatic external fun dnsRefresh()
    /** v14 (C9): global codec lock — null clears it.  Returns 0, or an errno. */
    @JvmStatic external fun setCodecLock(csv: String?): Int
    /** v14 (C9): per-call codec list — null clears it.  Returns 0, or an errno. */
    @JvmStatic external fun callSetCodecList(call: Long, csv: String?): Int
    /** v14 (C8): in-engine transcode — one object per call direction-pair. */
    @JvmStatic external fun transcodeCreate(): Long
    @JvmStatic external fun transcodeDestroy(handle: Long)
    @JvmStatic external fun transcodeG711ToPcm48(handle: Long, g711: ByteArray, alaw: Boolean): ShortArray?
    @JvmStatic external fun transcodePcm48ToG711(handle: Long, pcm48: ShortArray, alaw: Boolean): ByteArray?
    /** v14 (L1-A1): app-usable conference (merge calls).  Create fills
     *  out[0] with the native handle; add/remove take a call handle. */
    @JvmStatic external fun conferenceCreate(out: LongArray): Int
    @JvmStatic external fun conferenceDestroy(conference: Long)
    @JvmStatic external fun conferenceAddCall(conference: Long, call: Long): Int
    @JvmStatic external fun conferenceRemoveCall(conference: Long, call: Long): Int
    @JvmStatic external fun conferenceMemberCount(conference: Long): Int
    @JvmStatic external fun networkLocalAddr(): String?
    @JvmStatic external fun networkIsUp(): Boolean
    @JvmStatic external fun pcapStart(path: String): Int
    @JvmStatic external fun pcapStop(): Int
}

/**
 * Loads libsdkone + libsdkone_jni.  On Android they ship in the AAR.  Elsewhere
 * (desktop tests against the Linux build) set the system property
 * `com.softstudio.sdkone.jniLibrary` to the absolute path of the JNI library; it finds
 * the core next to it.
 */
internal object NativeLoader {
    @Volatile private var loaded = false

    @Synchronized
    fun load() {
        if (loaded) return
        val path = System.getProperty("com.softstudio.sdkone.jniLibrary")
        if (path != null) {
            System.load(path)
        } else {
            System.loadLibrary("sdkone")  /* one .so: core + JNI */
        }
        loaded = true
    }
}
