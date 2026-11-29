package com.softstudio.sdkone

import com.softstudio.sdkone.internal.Native

/**
 * In-engine transcode (v14, C8) — G.711 <-> 48 kHz PCM, the internal
 * Opus-domain bridge.  The wire codec never changes: a G.711 leg is
 * decoded to 8 kHz PCM and upsampled to 48 kHz (and back for playout)
 * so it can feed the 48 kHz processing chain.
 *
 * One object is one direction-pair of one call — the resampler keeps
 * streaming FIR state, so objects are never shared across calls.
 * Frames must be whole 10 ms chunks (80 G.711 bytes <-> 480 PCM
 * samples).  A conversion returns null on a wrong input length.
 * [close] frees the native object; use it in a try-finally.
 */
class SdkOneTranscode internal constructor() : AutoCloseable {
    private val handle: Long = Native.transcodeCreate().also {
        check(it != 0L) { "medut_transcode_create failed" }
    }

    /** G.711 (8 kHz) -> PCM 48 kHz mono.  [alaw] false = µ-law (PCMU). */
    fun g711ToPcm48(g711: ByteArray, alaw: Boolean = false): ShortArray? =
        Native.transcodeG711ToPcm48(handle, g711, alaw)

    /** PCM 48 kHz mono -> G.711 (8 kHz).  [alaw] false = µ-law (PCMU). */
    fun pcm48ToG711(pcm48: ShortArray, alaw: Boolean = false): ByteArray? =
        Native.transcodePcm48ToG711(handle, pcm48, alaw)

    override fun close() = Native.transcodeDestroy(handle)
}
