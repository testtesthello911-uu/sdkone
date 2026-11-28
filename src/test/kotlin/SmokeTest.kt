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
import com.softstudio.sdkone.JitterBufferType
import com.softstudio.sdkone.SdkOneSettings
import com.softstudio.sdkone.SoftStudio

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
            val wantOrder = listOf("rnnoise", "ice", "stun", "dns", "adaptive",
                "aec", "ns", "agc", "jbuf")
            println("  autoBest calls=$calls state=$state")
            check("settings.autobest_order", calls == wantOrder)
            val wantState = mapOf<String, Any?>(
                "rnnoise" to true, "ice" to true,
                "stun" to SdkOneSettings.DEFAULT_STUN_SERVER,
                "dns" to true, "adaptive" to true, "aec" to true,
                "ns" to true, "agc" to true,
                "jbuf" to JitterBufferType.ADAPTIVE)
            check("settings.autobest_state", state == wantState)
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

    println("SmokeTest: $passed passed, $failed failed")
    if (failed > 0) kotlin.system.exitProcess(1)
}
