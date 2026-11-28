package com.softstudio.sdkone

/**
 * Typed view of SoftStudio.features() ("name=0/1;...").  The list is
 * compiled in: an OFF build reports 0 for the features that were
 * left out, so an app can check at runtime what this AAR can do.
 */
object Features {
    val map: Map<String, Boolean>
        get() = SoftStudio.features()
            .split(";")
            .filter { it.contains("=") }
            .associate {
                val kv = it.split("=", limit = 2)
                kv[0] to (kv.getOrNull(1) == "1")
            }

    private fun has(name: String) = map[name] == true

    val video get() = has("video")
    val vp8 get() = has("vp8")
    val vp9 get() = has("vp9")
    val hwVideo get() = has("hw_video")
    val av1 get() = has("av1")
    val h264 get() = has("h264")
    val conference get() = has("conference")
    val rnnoise get() = has("rnnoise")
    val vad get() = has("vad")
    val watcher get() = has("watcher")
    val additiveVoice get() = has("additive_voice")
    val g722 get() = has("g722")
    val amr get() = has("amr")
    val codec2 get() = has("codec2")
    val chat get() = has("chat")
    val handover get() = has("handover")
    val wss get() = has("wss")
    val srv get() = has("srv")
    val push get() = has("push")
    val telecom get() = has("telecom")
    val transfer get() = has("transfer")
    val adaptiveOpus get() = has("adaptive_opus")
    val ice get() = has("ice")
    val iceRestart get() = has("ice_restart")
    val turn get() = has("turn")
    val jitterBuffer get() = has("jitter_buffer")
    val rtcpFeedback get() = has("rtcp_feedback")
    val rtpTimeout get() = has("rtp_timeout")
    val transcode get() = has("transcode")
    val rtp get() = has("rtp")
    val rtcp get() = has("rtcp")
    val silenceDetection get() = has("silence_detection")
    val cliTools get() = has("cli_tools")
    val presence get() = has("presence")
}
