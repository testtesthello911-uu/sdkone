package com.softstudio.sdkone

/**
 * One call's voice-quality snapshot, as delivered by
 * SoftStudioListener.onStats (2 s interval) and by the voice test.
 *
 * mos: listening quality 1.0–4.5 (E-model, Opus/G.711).  lossPct:
 * TX-side loss % this window.  jitterMs: RX interarrival jitter.
 * rttMs: round-trip time.
 */
data class Mos(
    val mos: Float,
    val lossPct: Float,
    val jitterMs: Float,
    val rttMs: Float,
) {
    companion object {
        /** Parse "mos=4.37;loss=0.0;jitter=1.2;rtt=12.0;" (any order,
         *  missing fields read as 0).  Returns null when nothing
         *  parses. */
        fun parse(s: String): Mos? {
            var mos = 0f
            var loss = 0f
            var jitter = 0f
            var rtt = 0f
            var any = false
            for (part in s.split(";")) {
                val kv = part.split("=", limit = 2)
                if (kv.size != 2) continue
                val v = kv[1].toFloatOrNull() ?: continue
                when (kv[0]) {
                    "mos" -> { mos = v; any = true }
                    "loss" -> { loss = v; any = true }
                    "jitter" -> { jitter = v; any = true }
                    "rtt" -> { rtt = v; any = true }
                }
            }
            return if (any) Mos(mos, loss, jitter, rtt) else null
        }
    }
}
