package com.softstudio.sdkone

import java.io.File
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.util.concurrent.CountDownLatch
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit

/**
 * Auto call recording (S51): the engine side of
 * [SdkSettings.autoRecordCalls] / [SdkSettings.recordingsDir].
 *
 * FULLY app-controlled, with no baked behaviour of its own: this
 * object ships OFF and with no folder, so until the app sends the
 * setting through [SdkOne.applySettings] nothing is ever recorded.
 * While the app setting is ON (and a folder was supplied), every
 * call is recorded from the moment it reaches ESTABLISHED until it
 * ends, through the same engine recorder as [Call.startRecording]
 * (mixed RX+TX WAV, medut_call_record_start).  When the app sends
 * OFF, no new recording starts AND any auto-recording already in
 * flight is stopped — OFF means no recording, in every state.
 * A folder is never invented: ON but no folder supplied = no
 * recording.
 *
 * Driven from the event thread (EventSink) but never ON it: this
 * object only reads volatile fields and hands the real work to its
 * own single thread, because the event thread must not take the
 * SDK gate or make blocking calls.
 */
internal object AutoRecord {
    /** Master switch, set only through [setEnabled] (the facade's
     *  setAutoRecordCalls).  Ships false. */
    @Volatile
    var enabled: Boolean = false
        private set

    /** Folder for the WAV files, from [SdkSettings.recordingsDir];
     *  null = the app has not supplied one (no recording). */
    @Volatile
    var recordingsDir: String? = null

    /** The actual record start/stop.  Swappable so the JVM SmokeTest
     *  can drive this wiring with a recording fake, the same pattern
     *  as [SettingsCore.backend]; production always uses the real
     *  [Call] methods. */
    internal var starter: (Call, String) -> Unit = { call, path -> call.startRecording(path) }
    internal var stopper: (Call) -> Unit = { call -> call.stopRecording() }

    private val executor = Executors.newSingleThreadExecutor { r ->
        Thread(r, "sdkone-autorecord").apply { isDaemon = true }
    }

    /** Calls this object started recording, by native handle; the
     *  guard against a repeated ESTABLISHED event double-starting
     *  the recorder.  Guarded by itself. */
    private val recording = mutableMapOf<Long, Call>()

    /** The facade's switch.  Turning OFF also stops every
     *  auto-recording in flight (see the class doc). */
    fun setEnabled(on: Boolean) {
        enabled = on
        if (!on) stopAll()
    }

    /** Event-thread entry point: cheap and non-blocking. */
    fun onCallState(call: Call, state: CallState) {
        when {
            state == CallState.ESTABLISHED -> maybeStart(call)
            state.isTerminal -> stop(call)
        }
    }

    private fun maybeStart(call: Call) {
        if (!enabled) return
        val dir = recordingsDir ?: return
        synchronized(recording) { if (recording.put(call.handle, call) != null) return }
        executor.execute {
            val path = File(dir, fileName(call)).absolutePath
            try {
                starter(call, path)
            } catch (t: Throwable) {
                synchronized(recording) { recording.remove(call.handle) }
                System.err.println(
                    "SdkOne: auto-record start failed for ${call.remoteUri}: $t")
            }
        }
    }

    private fun stop(call: Call) {
        val wasRecording = synchronized(recording) { recording.remove(call.handle) } != null
        if (!wasRecording) return
        executor.execute {
            // stopRecording allows an ended call (the normal case:
            // the call has just ended); a failure here only means
            // the engine already finalized the file itself.
            try {
                stopper(call)
            } catch (t: Throwable) {
                System.err.println(
                    "SdkOne: auto-record stop failed for ${call.remoteUri}: $t")
            }
        }
    }

    private fun stopAll() {
        val calls = synchronized(recording) {
            val inFlight = recording.values.toList()
            recording.clear()
            inFlight
        }
        for (call in calls) {
            executor.execute {
                try {
                    stopper(call)
                } catch (t: Throwable) {
                    System.err.println(
                        "SdkOne: auto-record stop (app OFF) failed for ${call.remoteUri}: $t")
                }
            }
        }
    }

    /** The stack stopped: the surface's record of the setting dies
     *  with it (SettingsCore re-applies a fresh applySettings after
     *  the next start, like every other T2 field).  In-flight files
     *  are the engine's to finalize as it tears the calls down. */
    fun reset() {
        enabled = false
        recordingsDir = null
        synchronized(recording) { recording.clear() }
    }

    /** Test support (SmokeTest): wait until every task handed to the
     *  record thread so far has run. */
    internal fun awaitIdle(timeoutMs: Long = 5000): Boolean {
        val latch = CountDownLatch(1)
        executor.execute { latch.countDown() }
        return latch.await(timeoutMs, TimeUnit.MILLISECONDS)
    }

    /** call-<yyyyMMdd-HHmmss>-<peer>.wav — the peer is the remote URI
     *  with the sip: scheme stripped and every character that is not
     *  safe in a file name folded to '_'. */
    private fun fileName(call: Call): String {
        val ts = SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US).format(Date())
        val peer = call.remoteUri.removePrefix("sip:").map { c ->
            if (c.isLetterOrDigit() || c == '.' || c == '_' || c == '-') c else '_'
        }.joinToString("")
        val who = peer.ifEmpty { "unknown" }.take(48)
        return "call-$ts-$who.wav"
    }
}
