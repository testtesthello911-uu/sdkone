package com.softstudio.sdkone

/**
 * The unified app-settings surface: [SdkOne.applySettings].
 *
 * One settings object drives this SDK and SDK 7 alike (same field
 * names, same types, same timing classes), because the app builds its
 * settings once and applies them to both AARs.  Nothing here carries a
 * value of its own: every field starts unset, the AAR ships no server
 * address, resolver, proxy or credential as a default, and the app
 * supplies all of them at runtime.
 *
 * A null field means "not managed by this object" — applying leaves
 * that setting exactly as it is.  (Clearing a value back to unset is
 * done with the individual runtime setter, e.g.
 * [SdkOneNetwork.setOutboundProxy] with null.)
 *
 * Timing classes, identical in both SDKs:
 *  - T2 fields apply live, with a visible trigger (next REGISTER, next
 *    gather, next probe, next call) and never touch a call already up.
 *  - T1 fields are start-time settings.  Applying one while the stack
 *    is running, with a value different from the one the stack started
 *    with, is REJECTED (SdkOneException, INVALID_STATE) — never
 *    silently queued or clamped.  Applying while stopped records the
 *    settings as pending: the next [SdkOne.start] must carry the same
 *    T1 values in its [SdkOneConfig] (a mismatch is rejected before
 *    the stack starts), and the T2 fields are then applied live.
 *
 * Validation is reject, never silent-clamp: an invalid value makes
 * applySettings throw IllegalArgumentException and nothing is applied.
 */
data class SdkSettings(
    // ── T2: live-apply ────────────────────────────────────────────────
    /** S33 — outbound proxy ("sip:host[:port]" or a full SIP URI). */
    val outboundProxy: String? = null,
    /** S1 — global STUN server ("stun:host[:port]"). */
    val stunServer: String? = null,
    /** S2 — global TURN server + credentials. */
    val turnServer: IceServer? = null,
    /** S3 — ICE on/off, globally. */
    val iceEnabled: Boolean? = null,
    /** S5 — keep-alive probe interval in ms; 0 disables the probe. */
    val keepaliveIntervalMs: Int? = null,
    /** S8 — media encryption (SRTP) mode. */
    val srtpMode: MediaEncryption? = null,
    /** DNS SRV failover on/off (companion of S5/S7). */
    val dnsSrvFailover: Boolean? = null,

    // ── T1: start-time (reject-if-changed while running) ─────────────
    /** S7 — DNS nameservers to pin ("ip[:port]"); an empty list pins
     *  nothing, i.e. the system DNS. */
    val dnsServers: List<String>? = null,
    /** S43 — RTP port range; both ends set together, or both null.
     *  0/0 = unset (the engine range). */
    val rtpPortMin: Int? = null,
    val rtpPortMax: Int? = null,
    /** S50 — address-family preference; false = IPv4 only. */
    val preferIpv6: Boolean? = null,
)

/** The runtime the unified surface calls.  Swapped by the JVM SmokeTest
 *  for a recording fake, like [SdkOneSettings.Backend]; production
 *  always uses [RealSettingsBackend]. */
internal interface SettingsBackend {
    val isRunning: Boolean
    fun setOutboundProxy(proxy: String?)
    fun setStunServer(server: String?)
    fun setTurnServer(server: IceServer?)
    fun setIceEnabled(on: Boolean)
    fun setDnsSrvFailover(on: Boolean)
    fun setKeepaliveIntervalMs(ms: Int)
    fun setMediaEncryption(mode: MediaEncryption)
    fun setDnsServers(servers: List<String>)
    fun setPreferIpv6(prefer: Boolean)
    fun setRtpPortRange(min: Int, max: Int)
}

internal object RealSettingsBackend : SettingsBackend {
    override val isRunning: Boolean get() = SdkOne.isRunning
    override fun setOutboundProxy(proxy: String?) = SdkOne.network.setOutboundProxy(proxy)
    override fun setStunServer(server: String?) = SdkOne.network.setStunServer(server)
    override fun setTurnServer(server: IceServer?) = SdkOne.network.setTurnServer(server)
    override fun setIceEnabled(on: Boolean) = SdkOne.network.setIceEnabled(on)
    override fun setDnsSrvFailover(on: Boolean) = SdkOne.network.setDnsSrvFailover(on)
    override fun setKeepaliveIntervalMs(ms: Int) = SdkOne.network.setKeepaliveIntervalMs(ms)
    override fun setMediaEncryption(mode: MediaEncryption) = SdkOne.network.setMediaEncryption(mode)
    override fun setDnsServers(servers: List<String>) = SdkOne.network.setDnsServers(servers)
    override fun setPreferIpv6(prefer: Boolean) = SdkOne.network.setPreferIpv6(prefer)
    override fun setRtpPortRange(min: Int, max: Int) = SdkOne.audio.setRtpPortRange(min, max)
}

/**
 * The applySettings state machine: validation, the T1 reject rule, and
 * the pending-until-start record.  Kept engine-free (everything goes
 * through [backend]) so the SmokeTest can drive the whole contract
 * with a fake.
 */
internal object SettingsCore {
    @Volatile
    internal var backend: SettingsBackend = RealSettingsBackend

    /** Settings applied while stopped; consumed by the next start. */
    @Volatile
    private var pending: SdkSettings? = null

    // The T1 values the running stack started with (or the C defaults
    // before the first start).
    @Volatile private var startRtpMin: Int = 0
    @Volatile private var startRtpMax: Int = 0
    @Volatile private var startPreferIpv6: Boolean = false

    /** The DNS pin this surface last applied; empty = system DNS. */
    @Volatile
    private var appliedDns: List<String> = emptyList()

    fun apply(settings: SdkSettings) {
        validate(settings)
        val b = backend
        if (!b.isRunning) {
            // Nothing can be applied to a stopped stack (the runtime
            // setters would only throw NOT_RUNNING): record the whole
            // object as pending for the next start instead of faking
            // an apply.  A later apply replaces the record.
            pending = settings
            return
        }
        rejectChangedT1(settings)
        applyLive(b, settings, includeT1 = true)
    }

    /** Called by [SdkOne.start] BEFORE the native stack starts: a
     *  pending T1 value that disagrees with the config about to be
     *  used rejects the start (the app must start with the config its
     *  settings describe). */
    fun checkPendingAgainst(config: SdkOneConfig) {
        val p = pending ?: return
        if (p.rtpPortMin != null &&
            (p.rtpPortMin != config.rtpMinPort || p.rtpPortMax != config.rtpMaxPort)
        ) {
            throw t1Rejected("rtpPortRange",
                "pending ${p.rtpPortMin}-${p.rtpPortMax}, start config ${config.rtpMinPort}-${config.rtpMaxPort}")
        }
        if (p.preferIpv6 != null && p.preferIpv6 != config.preferIpv6) {
            throw t1Rejected("preferIpv6",
                "pending ${p.preferIpv6}, start config ${config.preferIpv6}")
        }
    }

    /** Called by [SdkOne.start] after the stack is up: record the T1
     *  start values, then apply a pending record's live fields. */
    fun onStarted(config: SdkOneConfig) {
        startRtpMin = config.rtpMinPort
        startRtpMax = config.rtpMaxPort
        startPreferIpv6 = config.preferIpv6
        val p = pending ?: return
        pending = null
        // T1 fields were checked against this config by
        // checkPendingAgainst(); the DNS pin has no config counterpart
        // and is applied live here, like the T2 fields.
        applyLive(backend, p, includeT1 = true)
    }

    /** Called by [SdkOne.shutdown]: the native DNS pin dies with the
     *  stack, and so does this surface's record of it. */
    fun onStopped() {
        appliedDns = emptyList()
    }

    private fun rejectChangedT1(s: SdkSettings) {
        if (s.rtpPortMin != null &&
            (s.rtpPortMin != startRtpMin || s.rtpPortMax != startRtpMax)
        ) {
            throw t1Rejected("rtpPortRange",
                "wanted ${s.rtpPortMin}-${s.rtpPortMax}, stack started with $startRtpMin-$startRtpMax")
        }
        if (s.preferIpv6 != null && s.preferIpv6 != startPreferIpv6) {
            throw t1Rejected("preferIpv6",
                "wanted ${s.preferIpv6}, stack started with $startPreferIpv6")
        }
        if (s.dnsServers != null && s.dnsServers != appliedDns) {
            throw t1Rejected("dnsServers",
                "wanted ${s.dnsServers}, facade pin is $appliedDns")
        }
    }

    private fun t1Rejected(field: String, detail: String): SdkOneException =
        SdkOneException(
            SdkOneError.fromRaw(-3)!!,
            "applySettings: $field is a start-time (T1) setting and cannot change while running ($detail)",
        )

    /** Apply every set field, in identity-first order (the route and
     *  the NAT path settle before the timers that use them).  With
     *  [includeT1] the T1 fields are applied too — the caller has
     *  already proven they are unchanged (running) or just started. */
    private fun applyLive(b: SettingsBackend, s: SdkSettings, includeT1: Boolean) {
        s.outboundProxy?.let { b.setOutboundProxy(it) }
        s.stunServer?.let { b.setStunServer(it) }
        s.turnServer?.let { b.setTurnServer(it) }
        s.iceEnabled?.let { b.setIceEnabled(it) }
        s.dnsSrvFailover?.let { b.setDnsSrvFailover(it) }
        s.keepaliveIntervalMs?.let { b.setKeepaliveIntervalMs(it) }
        s.srtpMode?.let { b.setMediaEncryption(it) }
        if (includeT1) {
            s.dnsServers?.let { b.setDnsServers(it); appliedDns = it }
            if (s.rtpPortMin != null) b.setRtpPortRange(s.rtpPortMin, s.rtpPortMax!!)
            s.preferIpv6?.let { b.setPreferIpv6(it) }
        }
    }

    private fun validate(s: SdkSettings) {
        fun bad(field: String, why: String): Nothing =
            throw IllegalArgumentException("SdkSettings.$field: $why")

        s.outboundProxy?.let {
            if (it.isBlank() || it.any { c -> c.isWhitespace() })
                bad("outboundProxy", "must be a non-blank host[:port] or SIP URI without spaces")
        }
        s.stunServer?.let {
            if (!(it.startsWith("stun:") || it.startsWith("stuns:")))
                bad("stunServer", "must start with stun: or stuns:")
        }
        s.turnServer?.let {
            if (!(it.url.startsWith("turn:") || it.url.startsWith("turns:")))
                bad("turnServer", "url must start with turn: or turns:")
        }
        s.keepaliveIntervalMs?.let {
            if (it != 0 && it !in 1000..600000)
                bad("keepaliveIntervalMs", "must be 0 (off) or 1000..600000 ms, was $it")
        }
        s.dnsServers?.forEach {
            if (it.isBlank() || it.any { c -> c.isWhitespace() } || it.contains("://"))
                bad("dnsServers", "entries must be ip[:port] addresses, was '$it'")
        }
        if ((s.rtpPortMin == null) != (s.rtpPortMax == null))
            bad("rtpPortRange", "rtpPortMin and rtpPortMax must be set together")
        if (s.rtpPortMin != null) {
            val min = s.rtpPortMin
            val max = s.rtpPortMax!!
            val unset = min == 0 && max == 0
            if (!unset && (min !in 1024..65535 || max !in 1024..65535 || max - min + 1 < 100))
                bad("rtpPortRange", "must be 0/0 (unset) or 1024..65535 spanning at least 100 ports, was $min-$max")
        }
    }
}
