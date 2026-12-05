/**
 * SmokeTest.kt — JVM smoke test for the SoftStudio JNI surface (host only).
 *
 * Loads libsdkone.so (via SoftStudio's static init, which calls
 * System.loadLibrary("sdkone") — run with -Djava.library.path pointing
 * at the host jni dir) and calls the natives that need no engine, no
 * Context and no call:
 *   version()       — the engine version string, non-empty.
 *   features()      — "name=0/1;..." — must parse, and the core keys
 *                     (video, watcher, additive_voice, conference, ...)
 *                     must be present.  Their VALUES depend on the
 *                     build's SS_* options, so the test checks presence
 *                     + that each value is 0 or 1, not a fixed value.
 *   hwVideoProbe()  — 0 on the host (no MediaCodec there; the host
 *                     build forces HW video off).
 *   isVoiceActive() — false before any call (no VAD frames yet).
 *
 * Exit 0 = ALL PASSED.  Compiled with the Gradle distribution's
 * embedded kotlinc (see build_host_jni.sh) against android.jar +
 * kotlin-stdlib; the full facade + binding sources are compiled with
 * it (36 .kt files) so the test exercises the real classes.
 */
import com.softstudio.sdkone.AutoRecord
import com.softstudio.sdkone.Call
import com.softstudio.sdkone.CallState
import com.softstudio.sdkone.Conference
import com.softstudio.sdkone.IceServer
import com.softstudio.sdkone.JitterBufferType
import com.softstudio.sdkone.MediaEncryption
import com.softstudio.sdkone.SdkOneConfig
import com.softstudio.sdkone.SdkOneEvent
import com.softstudio.sdkone.SdkOneException
import com.softstudio.sdkone.SdkOneSettings
import com.softstudio.sdkone.SdkSettings
import com.softstudio.sdkone.SettingsBackend
import com.softstudio.sdkone.SettingsCore
import com.softstudio.sdkone.SoftStudio
import com.softstudio.sdkone.internal.Native

fun main() {
    var passed = 0
    var failed = 0
    fun check(name: String, ok: Boolean) {
        if (ok) { passed++; println("PASS $name") }
        else { failed++; println("FAIL $name") }
    }

    val version = SoftStudio.version()
    println("  version=$version")
    check("smoke.version", version.isNotEmpty())

    val features = SoftStudio.features()
    println("  features=$features")
    val map = mutableMapOf<String, Int>()
    var parseOk = features.isNotEmpty()
    for (part in features.split(";")) {
        if (part.isEmpty()) continue
        val kv = part.split("=")
        if (kv.size != 2 || (kv[1] != "0" && kv[1] != "1")) {
            parseOk = false
            break
        }
        map[kv[0]] = kv[1].toInt()
    }
    check("smoke.features_parse", parseOk)
    // Core keys that must always be reported (the values depend on
    // the build's SS_* options).
    val required = listOf(
        "video", "vp8", "vp9", "conference", "rnnoise", "vad",
        "watcher", "additive_voice", "g722", "amr", "codec2",
        "chat", "rtp", "rtcp", "silence_detection",
    )
    var missing = ""
    for (k in required) {
        if (!map.containsKey(k)) missing += "$k "
    }
    check("smoke.features_keys", missing.isEmpty())
    if (missing.isNotEmpty()) println("  missing keys: $missing")

    check("smoke.hw_probe_host", SoftStudio.hwVideoProbe() == 0)
    check("smoke.voice_inactive", !SoftStudio.isVoiceActive())

    // Conference (v14, L1-A1): create/destroy/memberCount need no
    // engine; add/remove with a fake (handle 0) call must throw,
    // never crash; close() is idempotent.  In a conference-OFF build
    // create() itself must fail closed with SdkOneException (the
    // engine returns ENOTSUP) — assert that instead of the lifecycle
    // (run 47412753971: the unconditional create() crashed the
    // SmokeTest in the shipped conference=off build).
    if (map["conference"] == 1) {
        run {
            val conf = Conference.create()
            check("conf.create_empty", conf.memberCount() == 0)
            val fake = Call(0L, 0L, null, CallState.RINGING, false, "sip:fake@invalid", null)
            check("conf.fake_addCall_throws",
                runCatching { conf.addCall(fake) }.exceptionOrNull() is SdkOneException)
            check("conf.fake_removeCall_throws",
                runCatching { conf.removeCall(fake) }.exceptionOrNull() is SdkOneException)
            check("conf.still_empty", conf.memberCount() == 0)
            conf.close()
            conf.close()
            check("conf.closed_memberCount_throws",
                runCatching { conf.memberCount() }.exceptionOrNull() is SdkOneException)
            check("conf.closed_addCall_throws",
                runCatching { conf.addCall(fake) }.exceptionOrNull() is SdkOneException)
        }
    } else {
        check("conf.off_create_throws",
            runCatching { Conference.create() }.exceptionOrNull() is SdkOneException)
    }

    // Video API, no engine (a fake Call with handle 0: every read
    // fails closed, never crashes).  Native.videoSetEnabled works
    // pre-init (ON: returns the new state; OFF: false, no throw).
    run {
        val videoOn = runCatching { Native.videoSetEnabled(true) }.getOrDefault(false)
        println("  videoSetEnabled(true)=$videoOn videoFeature=${map["video"]}")
        check("video.setEnabled_matches_feature", videoOn == (map["video"] == 1))
        val fake = Call(0L, 0L, null, CallState.RINGING, false, "sip:fake@invalid", null)
        check("video.fake_hasVideo_false", !fake.hasVideo)
        check("video.fake_offerHasVideo_false", !fake.offerHasVideo)
        check("video.fake_stats", fake.videoStats() == "video=0;")
        check("video.fake_setVideo_throws",
            runCatching { fake.setVideo(true) }.exceptionOrNull() is SdkOneException)
        check("video.fake_answerAudioOnly_throws",
            runCatching { fake.answerAudioOnly() }.exceptionOrNull() is SdkOneException)
        val offer = SdkOneEvent.VideoOffer(fake, offered = true, isUpgrade = false)
        check("video.offer_roundtrip",
            offer == SdkOneEvent.VideoOffer(fake, offered = true, isUpgrade = false) &&
                offer.call == fake && offer.offered && !offer.isUpgrade)
        check("video.fake_videoRequested", !fake.videoRequested && !fake.videoOffered)
    }

    // SdkOneSettings.applyAutoBest() — setter call order + final state, via
    // a recording backend (no engine needed: the real backend would throw
    // NOT_RUNNING before SdkOne.start()).  Order is part of the contract:
    // denoiser + NAT path first, then the bitrate controller.
    run {
        val calls = mutableListOf<String>()
        val state = mutableMapOf<String, Any?>()
        val recording = object : SdkOneSettings.Backend {
            override fun setRnnoise(enabled: Boolean) { calls += "rnnoise"; state["rnnoise"] = enabled }
            override fun setIceEnabled(enabled: Boolean) { calls += "ice"; state["ice"] = enabled }
            override fun setStunServer(server: String?) { calls += "stun"; state["stun"] = server }
            override fun setDnsSrvFailover(enabled: Boolean) { calls += "dns"; state["dns"] = enabled }
            override fun setAdaptiveBitrate(enabled: Boolean) { calls += "adaptive"; state["adaptive"] = enabled }
            override fun setEchoCancellation(enabled: Boolean) { calls += "aec"; state["aec"] = enabled }
            override fun setNoiseSuppression(enabled: Boolean) { calls += "ns"; state["ns"] = enabled }
            override fun setAutoGainControl(enabled: Boolean) { calls += "agc"; state["agc"] = enabled }
            override fun setJitterBufferType(type: JitterBufferType) { calls += "jbuf"; state["jbuf"] = type }
        }
        val prev = SdkOneSettings.backend
        SdkOneSettings.backend = recording
        try {
            SdkOneSettings.applyAutoBest()
            // De-baked: the preset applies toggles only — no STUN call
            // at all (there is no SDK default server anymore).
            val wantOrder = listOf("rnnoise", "ice", "dns", "adaptive",
                "aec", "ns", "agc", "jbuf")
            println("  autoBest calls=$calls state=$state")
            check("settings.autobest_order", calls == wantOrder)
            val wantState = mapOf<String, Any?>(
                "rnnoise" to true, "ice" to true,
                "dns" to true, "adaptive" to true, "aec" to true,
                "ns" to true, "agc" to true,
                "jbuf" to JitterBufferType.ADAPTIVE)
            check("settings.autobest_state", state == wantState)
            check("settings.autobest_no_baked_stun", !state.containsKey("stun"))
            // Individual setters delegate to the same backend.
            calls.clear()
            SdkOneSettings.setRnnoise(false)
            SdkOneSettings.setStunServer(null)
            check("settings.individual_delegate",
                calls == listOf("rnnoise", "stun") &&
                    state["rnnoise"] == false && state["stun"] == null)
        } finally {
            SdkOneSettings.backend = prev
        }
    }

    // SdkSettings / SettingsCore — the unified applySettings contract,
    // driven with a recording fake backend (no engine): validation
    // rejects (never clamps, nothing applied), apply-while-stopped
    // records pending, the pending T1 values must match the start
    // config, and a T1 change while running is rejected.
    run {
        val calls = mutableListOf<String>()
        var running = false
        val fake = object : SettingsBackend {
            override val isRunning: Boolean get() = running
            override fun setOutboundProxy(proxy: String?) { calls += "proxy=$proxy" }
            override fun setStunServer(server: String?) { calls += "stun=$server" }
            override fun setTurnServer(server: IceServer?) { calls += "turn=${server?.url}" }
            override fun setIceEnabled(on: Boolean) { calls += "ice=$on" }
            override fun setDnsSrvFailover(on: Boolean) { calls += "srv=$on" }
            override fun setKeepaliveIntervalMs(ms: Int) { calls += "ka=$ms" }
            override fun setMediaEncryption(mode: MediaEncryption) { calls += "enc=$mode" }
            override fun setAutoRecordCalls(on: Boolean) { calls += "autorecord=$on" }
            override fun setRecordingsDir(dir: String?) { calls += "recdir=$dir" }
            override fun setDnsServers(servers: List<String>) { calls += "dns=$servers" }
            override fun setPreferIpv6(prefer: Boolean) { calls += "ipv6=$prefer" }
            override fun setRtpPortRange(min: Int, max: Int) { calls += "rtp=$min-$max" }
        }
        val prevBackend = SettingsCore.backend
        SettingsCore.backend = fake
        try {
            // Validation: bad values throw IllegalArgumentException.
            check("facade.validation_stun_scheme",
                runCatching {
                    SettingsCore.apply(SdkSettings(stunServer = "http://x"))
                }.exceptionOrNull() is IllegalArgumentException)
            check("facade.validation_keepalive_range",
                runCatching {
                    SettingsCore.apply(SdkSettings(keepaliveIntervalMs = 500))
                }.exceptionOrNull() is IllegalArgumentException)
            check("facade.validation_rtp_pair",
                runCatching {
                    SettingsCore.apply(SdkSettings(rtpPortMin = 20000))
                }.exceptionOrNull() is IllegalArgumentException)
            check("facade.validation_rtp_span",
                runCatching {
                    SettingsCore.apply(SdkSettings(rtpPortMin = 20000, rtpPortMax = 20050))
                }.exceptionOrNull() is IllegalArgumentException)
            check("facade.validation_recdir_blank",
                runCatching {
                    SettingsCore.apply(SdkSettings(recordingsDir = "  "))
                }.exceptionOrNull() is IllegalArgumentException)

            // Stopped: a valid apply records pending, touches nothing.
            val pendingSettings = SdkSettings(
                outboundProxy = "sip:proxy.example.com:5060",
                stunServer = "stun:stun.example.com:19302",
                turnServer = IceServer("turn:turn.example.com:3478", "u", "p"),
                iceEnabled = true,
                keepaliveIntervalMs = 30000,
                srtpMode = MediaEncryption.DTLS_SRTP,
                dnsSrvFailover = true,
                dnsServers = listOf("1.1.1.1"),
                rtpPortMin = 20000, rtpPortMax = 20199,
                preferIpv6 = false,
                autoRecordCalls = true,
                recordingsDir = "/tmp/sdkone-rec",
            )
            SettingsCore.apply(pendingSettings)
            check("facade.pending_no_apply_while_stopped", calls.isEmpty())

            // A start config that disagrees with the pending T1 values
            // is rejected before the stack starts.
            check("facade.pending_mismatch_rejects",
                runCatching {
                    SettingsCore.checkPendingAgainst(
                        SdkOneConfig(rtpMinPort = 30000, rtpMaxPort = 30199))
                }.exceptionOrNull() is SdkOneException)

            // Matching start: pending applies live, T1 included.
            val startCfg = SdkOneConfig(
                rtpMinPort = 20000, rtpMaxPort = 20199, preferIpv6 = false)
            SettingsCore.checkPendingAgainst(startCfg)
            running = true
            SettingsCore.onStarted(startCfg)
            println("  facade onStarted calls=$calls")
            check("facade.pending_applied_on_start",
                calls.containsAll(listOf(
                    "proxy=sip:proxy.example.com:5060",
                    "stun=stun:stun.example.com:19302",
                    "turn=turn:turn.example.com:3478",
                    "ice=true", "srv=true", "ka=30000", "enc=DTLS_SRTP",
                    "dns=[1.1.1.1]", "rtp=20000-20199", "ipv6=false",
                    "autorecord=true", "recdir=/tmp/sdkone-rec")))

            // Running: a T1 change is rejected; the same T1 values with
            // a T2 change apply fine.
            check("facade.t1_change_running_rejects",
                runCatching {
                    SettingsCore.apply(SdkSettings(rtpPortMin = 30000, rtpPortMax = 30199))
                }.exceptionOrNull() is SdkOneException)
            check("facade.dns_change_running_rejects",
                runCatching {
                    SettingsCore.apply(SdkSettings(dnsServers = listOf("8.8.8.8")))
                }.exceptionOrNull() is SdkOneException)
            calls.clear()
            SettingsCore.apply(SdkSettings(
                rtpPortMin = 20000, rtpPortMax = 20199,
                keepaliveIntervalMs = 45000))
            check("facade.same_t1_t2_applies", calls.contains("ka=45000"))

            // S51 is T2: it applies live while running, both ways.
            calls.clear()
            SettingsCore.apply(SdkSettings(autoRecordCalls = false))
            SettingsCore.apply(SdkSettings(recordingsDir = "/tmp/other-rec"))
            check("facade.autorecord_live_applies",
                calls == listOf("autorecord=false", "recdir=/tmp/other-rec"))

            running = false
            SettingsCore.onStopped()
        } finally {
            SettingsCore.backend = prevBackend
        }
    }

    // S51 AutoRecord wiring — driven with swapped starter/stopper
    // fakes (no engine): app OFF never starts a recording, ON starts
    // exactly once on ESTABLISHED, app OFF mid-call stops the
    // in-flight recording, no folder supplied never starts (the SDK
    // bakes no path), and a terminal state never stops twice.
    run {
        val starts = mutableListOf<String>()
        val stops = mutableListOf<Long>()
        val prevStarter = AutoRecord.starter
        val prevStopper = AutoRecord.stopper
        AutoRecord.starter = { _, path -> starts += path }
        AutoRecord.stopper = { c -> stops += c.handle }
        try {
            val fake = Call(0L, 0L, null, CallState.RINGING, false,
                "sip:peer@example.com", null)
            AutoRecord.recordingsDir = "/tmp/sdkone-rec"
            AutoRecord.setEnabled(false)
            AutoRecord.onCallState(fake, CallState.ESTABLISHED)
            check("autorecord.idle_after_off", AutoRecord.awaitIdle())
            check("autorecord.off_never_starts", starts.isEmpty())

            AutoRecord.setEnabled(true)
            AutoRecord.onCallState(fake, CallState.ESTABLISHED)
            check("autorecord.idle_after_on", AutoRecord.awaitIdle())
            check("autorecord.on_starts_once",
                starts.size == 1 && starts[0].startsWith("/tmp/sdkone-rec/call-") &&
                    starts[0].endsWith(".wav"))
            AutoRecord.onCallState(fake, CallState.ESTABLISHED)
            AutoRecord.awaitIdle()
            check("autorecord.no_double_start", starts.size == 1)

            // App OFF mid-call: the in-flight recording stops, and
            // the terminal event afterwards must not stop it again.
            AutoRecord.setEnabled(false)
            AutoRecord.awaitIdle()
            check("autorecord.off_stops_inflight", stops == listOf(0L))
            AutoRecord.onCallState(fake, CallState.ENDED)
            AutoRecord.awaitIdle()
            check("autorecord.no_double_stop", stops.size == 1)

            // ON but no folder supplied: never starts.
            AutoRecord.recordingsDir = null
            AutoRecord.setEnabled(true)
            AutoRecord.onCallState(fake, CallState.ESTABLISHED)
            AutoRecord.awaitIdle()
            check("autorecord.no_dir_no_start", starts.size == 1)
        } finally {
            AutoRecord.starter = prevStarter
            AutoRecord.stopper = prevStopper
            AutoRecord.reset()
        }
    }

    println("SmokeTest: $passed passed, $failed failed")
    if (failed > 0) kotlin.system.exitProcess(1)
}
