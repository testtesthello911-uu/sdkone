package com.softstudio.sdkone

/**
 * One-tap best-quality settings, and the individual runtime setters behind
 * them: [SdkOne.settings].
 *
 * Kotlin-only: every setter here delegates to the runtime API
 * ([SdkOneAudio] / [SdkOneNetwork]) — there is no native work of its own.
 * The audio toggles reach calls already up, from their next frame; the
 * network ones are global, next-call scope (see [SdkOneNetwork]).
 *
 * [applyAutoBest] is a quality preset for a voice call: RNNoise + ICE +
 * SRV failover + adaptive bitrate + AEC/NS/AGC + adaptive jitter
 * buffer.  It applies only on/off toggles — never a server address:
 * STUN/TURN/proxy/DNS values are the app's to supply (see
 * [SdkSettings]), and no default server exists anywhere in this SDK.
 */
object SdkOneSettings {

    /** The runtime the setters call.  Swapped by the JVM SmokeTest for a
     *  recording fake so the call order and final state are assertable
     *  without a running engine; production always uses [RealBackend]. */
    interface Backend {
        fun setRnnoise(enabled: Boolean)
        fun setIceEnabled(enabled: Boolean)
        fun setStunServer(server: String?)
        fun setDnsSrvFailover(enabled: Boolean)
        fun setAdaptiveBitrate(enabled: Boolean)
        fun setEchoCancellation(enabled: Boolean)
        fun setNoiseSuppression(enabled: Boolean)
        fun setAutoGainControl(enabled: Boolean)
        fun setJitterBufferType(type: JitterBufferType)
    }

    internal object RealBackend : Backend {
        override fun setRnnoise(enabled: Boolean) = SdkOne.audio.setRnnoise(enabled)
        override fun setIceEnabled(enabled: Boolean) = SdkOne.network.setIceEnabled(enabled)
        override fun setStunServer(server: String?) = SdkOne.network.setStunServer(server)
        override fun setDnsSrvFailover(enabled: Boolean) = SdkOne.network.setDnsSrvFailover(enabled)
        override fun setAdaptiveBitrate(enabled: Boolean) = SdkOne.audio.setAdaptiveBitrate(enabled)
        override fun setEchoCancellation(enabled: Boolean) = SdkOne.audio.setEchoCancellation(enabled)
        override fun setNoiseSuppression(enabled: Boolean) = SdkOne.audio.setNoiseSuppression(enabled)
        override fun setAutoGainControl(enabled: Boolean) = SdkOne.audio.setAutoGainControl(enabled)
        override fun setJitterBufferType(type: JitterBufferType) = SdkOne.audio.setJitterBufferType(type)
    }

    @Volatile
    internal var backend: Backend = RealBackend

    /**
     * Apply the best-quality preset, in this order: RNNoise on, ICE on,
     * DNS SRV failover on, adaptive bitrate on, AEC on, NS on,
     * AGC on, adaptive jitter buffer.  The order is part of the contract:
     * the denoiser and the NAT path are settled before the bitrate
     * controller starts adapting to the link they produce.
     *
     * The preset deliberately sets NO STUN/TURN server: which server to
     * use is the app's decision (its own settings, or the account's),
     * and an SDK-shipped "recommended" server would be a baked-in
     * default.  Use [setStunServer] / [SdkOneNetwork.setTurnServer]
     * with the app's values.
     */
    fun applyAutoBest() {
        setRnnoise(true)
        setIceEnabled(true)
        setDnsSrvFailover(true)
        setAdaptiveBitrate(true)
        setEchoCancellation(true)
        setNoiseSuppression(true)
        setAutoGainControl(true)
        setJitterBufferType(JitterBufferType.ADAPTIVE)
    }

    /** RNNoise neural denoiser; off is a bit-exact pass-through. */
    fun setRnnoise(enabled: Boolean) = backend.setRnnoise(enabled)

    /** ICE gathering, globally.  Next-call scope. */
    fun setIceEnabled(enabled: Boolean) = backend.setIceEnabled(enabled)

    /** Global STUN server ("stun:host[:port]"); null clears it. */
    fun setStunServer(server: String?) = backend.setStunServer(server)

    /** DNS SRV failover for registration retries, globally. */
    fun setDnsSrvFailover(enabled: Boolean) = backend.setDnsSrvFailover(enabled)

    /** Link-adaptive Opus bitrate, with the configured bounds. */
    fun setAdaptiveBitrate(enabled: Boolean) = backend.setAdaptiveBitrate(enabled)

    /** Echo control off, or back to the mode chosen at start. */
    fun setEchoCancellation(enabled: Boolean) = backend.setEchoCancellation(enabled)

    /** Noise suppression (gate, or WebRTC's when that backend runs). */
    fun setNoiseSuppression(enabled: Boolean) = backend.setNoiseSuppression(enabled)

    /** Automatic gain control. */
    fun setAutoGainControl(enabled: Boolean) = backend.setAutoGainControl(enabled)

    /** Jitter buffer type (adaptive is the default). */
    fun setJitterBufferType(type: JitterBufferType) = backend.setJitterBufferType(type)
}
