package com.softstudio.sdkone

import com.softstudio.sdkone.internal.Native
import java.nio.ByteBuffer

/**
 * Stack-wide audio controls: [SdkOne.audio].
 *
 * The processing toggles reach calls that are already up, from their next
 * frame.  On Android the VOICE_COMMUNICATION capture path already cancels echo
 * and runs NS, so the SDK keeps its own NS off there; its own AGC runs on
 * the phone path too since v14 (max +12 dB), alongside the APM's
 * GainController1 (see medut.h).
 */
class SdkOneAudio internal constructor() {
    private val gate get() = SdkOne.gate

    /** Turn echo control off, or back to the mode chosen at start. */
    fun setEchoCancellation(enabled: Boolean) = gate.read(null, "medut_set_aec") { Native.setAec(enabled) }

    /** Only OFF <-> the start-time mode is valid at runtime. */
    fun setAecMode(mode: AecMode) = gate.read(null, "medut_set_aec_mode") {
        check(Native.setAecMode(mode.value), "medut_set_aec_mode")
    }

    /** Built-in suppressor strength, 0..1. */
    fun setAecSuppressionLevel(level: Float) =
        gate.read(null, "medut_set_aec_suppression_level") { Native.setAecSuppressionLevel(level) }

    /** Which AEC backend actually runs (v5.18): 0 off, 1 suppressor, 2 WebRTC, 3 WebRTC requested but fell back to suppressor. Read this for the Report — never the requested mode. */
    fun getAecBackend(): Int = gate.read(null, "medut_audio_get_aec_backend") { Native.getAecBackend() }

    fun setNoiseSuppression(enabled: Boolean) = gate.read(null, "medut_set_ns") { Native.setNs(enabled) }

    /** RNNoise neural denoiser, on or off.  Takes effect on the next audio
     *  frame, including mid-call; off is a bit-exact pass-through.
     *  v14 (H-S1-1): on means encode-only (mode 1, TX mic) — use
     *  [setRnnoiseMode] for mode 2 (encode+decode). */
    fun setRnnoise(enabled: Boolean) = gate.read(null, "medut_set_rnnoise") { Native.setRnnoise(enabled) }

    /** RNNoise mode (v14, H-S1-1): 0 = off, 1 = encode-only (TX mic),
     *  2 = encode+decode (RX speaker path too).  Default 0.  Mode 2
     *  doubles the speech-clipping risk and feeds AEC3 a denoised
     *  far-end reference — offer it only as an explicit user choice. */
    fun setRnnoiseMode(mode: Int) =
        gate.read(null, "medut_set_rnnoise_mode") { Native.setRnnoiseMode(mode) }

    /** APM noise-suppression level, per route (v14, H-S1-3/G10):
     *  0 = kLow, 1 = kModerate (default — earpiece/wired/BT),
     *  2 = kHigh (speaker).  While RNNoise is on, the level is capped
     *  at kModerate (H-S1-4).  Takes effect on the next audio frame;
     *  live calls re-apply their APM config.  Call this on every route
     *  change, next to [setAecSuppressionLevel] — the two write the
     *  same level and the last call wins. */
    fun setNoiseSuppressionLevel(level: Int) =
        gate.read(null, "medut_set_ns_level") { Native.setNsLevel(level) }

    /** G.711 <-> 48 kHz live-path transcode on/off (v14, C8; default
     *  true).  A G.711 leg runs its DSP chain at 48 kHz while the wire
     *  codec stays G.711; the leg sounds cleaner/smoother, not
     *  wideband — the 8 kHz highs do not come back.  Takes effect on
     *  calls established after the call. */
    fun setTranscode(enabled: Boolean) =
        gate.read(null, "medut_set_transcode") { Native.setTranscode(enabled) }

    /** Voice activity detection on/off (v14, S1-1; default ON).  The
     *  VAD only measures — it never modifies audio; off is a
     *  pass-through and [isVoiceActive] reads false.  The app's AUTO
     *  value maps to ON (the engine default). */
    fun setVad(enabled: Boolean) = gate.read(null, "medut_set_vad") { Native.setVad(enabled) }

    /** RTP port range for media sockets (v14, S1-2): e.g. 10000..20000
     *  when a firewall only opens a small range.  0/0 restores the
     *  default 1024..49152.  Takes effect on streams opened after the
     *  call; a call already up keeps its ports. */
    fun setRtpPortRange(minPort: Int, maxPort: Int) =
        gate.read(null, "medut_set_rtp_port_range") { Native.setRtpPortRange(minPort, maxPort) }

    fun setAutoGainControl(enabled: Boolean) = gate.read(null, "medut_set_agc") { Native.setAgc(enabled) }

    /** Manual microphone gain in dB, clamped to -20..+20. */
    fun setMicGainDb(db: Float) = gate.read(null, "medut_set_mic_gain_db") { Native.setMicGainDb(db) }

    /** Manual speaker gain in dB, clamped to -20..+20. */
    fun setSpeakerGainDb(db: Float) =
        gate.read(null, "medut_set_speaker_gain_db") { Native.setSpeakerGainDb(db) }

    /** Jitter buffer bounds for calls set up after this; 0 restores a default. */
    fun setJitterBuffer(minMs: Int, maxMs: Int) =
        gate.read(null, "medut_set_jitter_buffer") { Native.setJitterBuffer(minMs, maxMs) }

    fun setJitterBufferType(type: JitterBufferType) =
        gate.read(null, "medut_set_jitter_buffer_type") { Native.setJitterBufferType(type.value) }

    /** Jitter buffer initial depth in ms for calls set up after this;
     *  0 restores the default (the minimum depth).  Clamped to the
     *  configured bounds at allocation (v14, B-05 A3). */
    fun setJitterBufferInitMs(ms: Int) =
        gate.read(null, "medut_set_jitter_buffer_init_ms") { Native.setJitterBufferInitMs(ms) }

    /** Audio driver for calls set up after this: "auto" (the platform
     *  driver — "aaudio" when it registered, else "sles_vc"), "aaudio"
     *  (AAudio, Android 26+; falls back to OpenSL ES when the stream
     *  refuses), or "opensles".  Throws when the named driver is not
     *  registered on this build (v14, C2). */
    fun setAudioDriver(driver: String) = gate.read(null, "medut_audio_set_driver") {
        check(Native.setAudioDriver(driver), "medut_audio_set_driver")
    }

    /** The audio driver in use now ("aaudio", "sles_vc", "external" or "null"). */
    fun getAudioDriver(): String? = gate.read(null, "medut_audio_get_driver") { Native.getAudioDriver() }

    /** Driver buffer latency in ms (v14, G5): the refzip
     *  sndPlayLatency/sndRecLatency equivalent (defaults 160 play /
     *  100 rec).  Play depth IS mouth-to-ear delay (10 ms per OpenSL
     *  buffer); capture depth is headroom.  Applies to streams
     *  opened after the call; 0 for either restores its default.
     *  Lower the play value (e.g. 40) to keep AAudio's low-latency
     *  path — the 160 ms default trades delay for underrun
     *  robustness. */
    fun setAudioLatencyMs(playMs: Int, recMs: Int) =
        gate.read(null, "medut_set_audio_latency_ms") { Native.setAudioLatencyMs(playMs, recMs) }

    /** Current driver buffer latency as (playMs, recMs). */
    fun getAudioLatencyMs(): Pair<Int, Int> {
        val out = IntArray(2)
        gate.read(null, "medut_get_audio_latency_ms") { Native.getAudioLatencyMs(out) }
        return out[0] to out[1]
    }

    /** Link-adaptive bit rate.  0 for a bound keeps the configured value. */
    @JvmOverloads
    fun setAdaptiveBitrate(enabled: Boolean, minBps: Int = 0, maxBps: Int = 0) =
        gate.read(null, "medut_set_adaptive_bitrate") { Native.setAdaptiveBitrate(enabled, minBps, maxBps) }

    /** Minimum Opus FEC redundancy in percent, once FEC is active
     *  (default 12, v14; 0 = no floor; clamped to 0..25).  Takes effect
     *  on the next stats tick / encoder update — e.g. 12 on Wi-Fi,
     *  25 on mobile.  A floor never turns FEC on by itself, never
     *  overrides congestion, and never raises a pinned expected loss. */
    fun setOpusFecMinPct(pct: Int) =
        gate.read(null, "medut_set_opus_fec_min_pct") { Native.setOpusFecMinPct(pct) }

    fun inputDevices(): List<AudioDevice> =
        gate.read(null, "medut_audio_list_input_devices") { devices(Native.audioListInputDevices()) }

    fun outputDevices(): List<AudioDevice> =
        gate.read(null, "medut_audio_list_output_devices") { devices(Native.audioListOutputDevices()) }

    /** null selects the platform default.  On Android prefer
     *  `SdkOneAndroid.audioRoutes`, which goes through AudioManager. */
    fun setInputDevice(name: String?) = gate.read(null, "medut_audio_set_input_device") {
        check(Native.audioSetInputDevice(name), "medut_audio_set_input_device")
    }

    fun setOutputDevice(name: String?) = gate.read(null, "medut_audio_set_output_device") {
        check(Native.audioSetOutputDevice(name), "medut_audio_set_output_device")
    }

    private fun devices(flat: Array<String?>): List<AudioDevice> =
        flat.toList().chunked(3).map { AudioDevice(it[0].orEmpty(), it[1].orEmpty(), it[2] == "1") }

    // ── App-owned audio device ───────────────────────────────────────────
    //
    // With useExternalDevice(true) the SDK opens no OpenSL streams; the app
    // captures and plays PCM itself (AudioRecord / AudioTrack) and moves it
    // with push/pull.  The app then owns echo cancellation too: capture
    // through VOICE_COMMUNICATION and say so with setExternalVoicePath(true).
    // Buffers must be direct ByteBuffers holding S16 native-order samples.
    // push, pull, format and isActive are safe from real-time audio threads.

    fun useExternalDevice(enabled: Boolean) = gate.read(null, "medut_audio_use_external") {
        check(Native.audioUseExternal(enabled), "medut_audio_use_external")
    }

    /** Give the stack [samples] captured samples from [buffer].  Returns false
     *  when no call is capturing. */
    fun pushExternal(buffer: ByteBuffer, samples: Int): Boolean =
        Native.audioExternalPush(buffer, samples) == 0

    /** Fill [buffer] with [samples] samples to play; always fully written,
     *  silence when no call is playing (and then returns false). */
    fun pullExternal(buffer: ByteBuffer, samples: Int): Boolean =
        Native.audioExternalPull(buffer, samples) == 0

    /** The current call's negotiated format, or null before media is up.
     *  Poll it: a re-INVITE can change the codec with no state change. */
    val externalFormat: ExternalAudioFormat?
        get() {
            val out = IntArray(3)
            if (Native.audioExternalFormat(out) != 0) return null
            return ExternalAudioFormat(out[0], out[1], out[2])
        }

    val isExternalActive: Boolean get() = Native.audioExternalIsActive()

    /** Report that the app's device captures through VOICE_COMMUNICATION, so
     *  the SDK keeps its own NS/AGC off.  Call from stream start and stop,
     *  never from the audio callback. */
    fun setExternalVoicePath(active: Boolean) = Native.audioExternalSetVoicePath(active)
}
