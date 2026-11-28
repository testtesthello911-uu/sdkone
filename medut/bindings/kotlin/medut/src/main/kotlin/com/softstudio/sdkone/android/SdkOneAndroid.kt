package com.softstudio.sdkone.android

import android.app.NotificationManager
import android.content.ComponentName
import android.content.Context
import android.content.pm.PackageManager
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.util.Log
import com.softstudio.sdkone.SdkOne
import com.softstudio.sdkone.SdkOneConfig
import com.softstudio.sdkone.SdkOneEvent
import com.softstudio.sdkone.SdkOneSubscription
import com.softstudio.sdkone.android.telecom.SdkOneTelecom
import com.softstudio.sdkone.android.telecom.TelecomOptions
import java.util.concurrent.CopyOnWriteArrayList

/** Who owns the audio mode and audio focus around calls. */
enum class AudioModePolicy {
    /** The SDK sets MODE_IN_COMMUNICATION and takes voice-call focus when a
     *  call is placed or answered, and restores them when the last call ends.
     *  For apps without a ConnectionService. */
    AUTOMATIC,
    /** Telecom owns it: a self-managed ConnectionService (or Core-Telecom)
     *  sets the mode and routes audio.  The SDK touches neither, and route
     *  selection becomes report-only so the two owners never fight. */
    TELECOM,
    /** The app manages mode and focus itself. */
    MANUAL,
}

data class AndroidOptions(
    /** Drive network handover from a ConnectivityManager default-network
     *  callback.  Sets `netMonitorIntervalSeconds` to 0: the built-in poller
     *  is only a fallback for platforms without a connectivity callback. */
    val monitorNetwork: Boolean = true,
    val audioMode: AudioModePolicy = AudioModePolicy.AUTOMATIC,
    /** Deliver listener callbacks on the main thread by default. */
    val listenOnMainThread: Boolean = true,
    /** Register every call with Telecom through the SDK's own self-managed
     *  ConnectionService ([com.softstudio.sdkone.android.telecom.SdkOneTelecom]).  Forces
     *  [audioMode] to TELECOM.  Needs API 26; ignored below. */
    val telecom: TelecomOptions? = null,
    /** On a fresh start, re-create and register every account in
     *  [SdkOneAndroid.accountStore], so a process started by a push is
     *  registered before any UI exists. */
    val restoreAccounts: Boolean = true,
    /** Write the stack's log events to logcat (tag "SdkOne"), so a process
     *  running with no UI attached still leaves a trace. */
    val logToLogcat: Boolean = true,
)

/**
 * Android entry point.  Starts [SdkOne] with the app's cache dir as its state
 * directory and wires it to the platform: audio mode and focus, network
 * changes, audio routes.
 *
 * Call it from `Application.onCreate`, or from the FCM service when a push
 * wakes the process, so the stack is up without any UI (or Flutter engine)
 * involved.  Everything else goes through [SdkOne].
 */
object SdkOneAndroid {
    private const val TAG = "SdkOneAndroid"

    private const val LOG_TAG = "SdkOne"

    @Volatile private var platform: AndroidPlatform? = null
    @Volatile private var accounts: AccountStore? = null
    @Volatile private var logSubscription: SdkOneSubscription? = null

    /** Every [AudioRoutes] instance's listeners: one list for the process,
     *  so a listener outlives [shutdown] / [start], which build a new
     *  [AudioRoutes]. */
    internal val routeListeners = CopyOnWriteArrayList<() -> Unit>()

    /** Call-audio routes (earpiece, speaker, Bluetooth, wired).  Available
     *  after [start].  Listeners added to it are kept across a restart. */
    @JvmStatic
    val audioRoutes: AudioRoutes
        get() = platform?.routes ?: throw IllegalStateException("SdkOneAndroid.start() first")

    /** Listen for route changes (main thread), before or after [start];
     *  kept across [shutdown] / [start].  The same as
     *  `audioRoutes.addListener`, without needing the stack up. */
    @JvmStatic
    fun addAudioRouteListener(listener: () -> Unit) {
        routeListeners.addIfAbsent(listener)
    }

    @JvmStatic
    fun removeAudioRouteListener(listener: () -> Unit) {
        routeListeners.remove(listener)
    }

    /**
     * Whether the app may post notifications at all: false when the user
     * turned them off, or on API 33+ while POST_NOTIFICATIONS is not granted.
     * The built-in incoming-call notification is not shown then (Telecom's
     * own ringing still is, where the system provides one); request the
     * permission before the first call.
     */
    @JvmStatic
    fun notificationsEnabled(context: Context): Boolean =
        runCatching {
            context.applicationContext.getSystemService(NotificationManager::class.java)
                ?.areNotificationsEnabled() ?: false
        }.getOrDefault(false)

    /**
     * Whether the built-in incoming-call notification may use a full-screen
     * intent.  Always true below API 34; on 34+ the user (or the Play Store
     * policy for apps that are not calling or alarm apps) can deny
     * USE_FULL_SCREEN_INTENT, and the notification is then a heads-up one
     * (send the user to Settings.ACTION_MANAGE_APP_USE_FULL_SCREEN_INTENT).
     */
    @JvmStatic
    fun fullScreenIntentAllowed(context: Context): Boolean {
        if (Build.VERSION.SDK_INT < 34) return true
        return runCatching {
            context.applicationContext.getSystemService(NotificationManager::class.java)
                ?.canUseFullScreenIntent() ?: false
        }.getOrDefault(false)
    }

    /** Accounts kept across process restarts.  Available after [start]; an
     *  app that needs it earlier can construct its own [AccountStore]. */
    @JvmStatic
    val accountStore: AccountStore
        get() = accounts ?: throw IllegalStateException("SdkOneAndroid.start() first")

    @JvmStatic
    @JvmOverloads
    fun start(context: Context, config: SdkOneConfig = SdkOneConfig(),
              options: AndroidOptions = AndroidOptions()) {
        val app = context.applicationContext
        if (options.listenOnMainThread) {
            val main = Handler(Looper.getMainLooper())
            SdkOne.defaultExecutor = java.util.concurrent.Executor { main.post(it) }
        }
        val tmpDir = config.tmpDir ?: app.cacheDir.absolutePath
        val effective = config.copy(
            tmpDir = tmpDir,
            netMonitorIntervalSeconds =
                if (options.monitorNetwork) 0 else config.netMonitorIntervalSeconds,
            // A relative capture path lands in the state directory, where the
            // app can write without any permission.
            pcapPath = config.pcapPath?.let { if (it.startsWith("/")) it else "$tmpDir/$it" },
        )
        val effectiveOptions = when {
            options.telecom == null -> options
            SdkOneTelecom.isSupported -> options.copy(audioMode = AudioModePolicy.TELECOM)
            else -> {
                Log.w(TAG, "Telecom integration needs API 26; using ${options.audioMode}")
                options.copy(telecom = null)
            }
        }

        val previous = SdkOne.platform
        val p = AndroidPlatform(app, effectiveOptions)
        SdkOne.platform = p
        if (options.logToLogcat && logSubscription == null) {
            logSubscription = SdkOne.addListener({ it.run() }) { event ->
                when (event) {
                    is SdkOneEvent.Log -> Log.i(LOG_TAG, event.message.trimEnd())
                    is SdkOneEvent.Registration ->
                        Log.i(LOG_TAG, "registration ${event.account?.aor}: ${event.state}" +
                            (event.errorText?.let { " ($it)" } ?: ""))
                    is SdkOneEvent.IncomingCall -> Log.i(LOG_TAG, "incoming call from ${event.fromUri}")
                    is SdkOneEvent.CallStateChanged ->
                        Log.i(LOG_TAG, "call ${event.call.remoteUri}: ${event.state}" +
                            (event.reason?.let { " ($it)" } ?: ""))
                    else -> {}
                }
            }
        }
        try {
            SdkOne.start(effective)
        } catch (t: Throwable) {
            // Already running (or failed): leave the running stack's hooks
            // as they were.
            SdkOne.platform = previous
            p.release()
            throw t
        }
        platform = p
        p.started(reattached = SdkOne.reattached, iceMultipath = effective.iceMultipath)

        val store = accounts ?: AccountStore(app).also { accounts = it }
        if (options.restoreAccounts && !SdkOne.reattached) store.restore()
    }

    /** True when the SDK's Telecom integration is on for this stack. */
    @JvmStatic
    val isTelecomEnabled: Boolean get() = platform?.telecom != null

    /**
     * Take the microphone and speaker over from the SDK: an AudioRecord /
     * AudioTrack pair capturing through VOICE_COMMUNICATION feeds the stack
     * instead of its OpenSL driver.  The streams open only once the audio
     * mode is in force, which turns routing races (late Bluetooth SCO,
     * Telecom owning the route) into program order.
     */
    @JvmStatic
    fun useAppOwnedAudio(enable: Boolean) {
        val p = platform ?: throw IllegalStateException("SdkOneAndroid.start() first")
        SdkOne.audio.useExternalDevice(enable)
        p.setAppOwnedAudio(enable)
    }

    /** Diagnostics for the app-owned device: armed, running, format, frame
     *  counters, last error. */
    @JvmStatic
    val appOwnedAudioStatus: Map<String, Any?>
        get() = platform?.engine?.status() ?: emptyMap()

    /** Failures of the app-owned device, which the SDK cannot see.  Main
     *  thread. */
    @JvmStatic
    @Volatile
    var onAppOwnedAudioError: ((code: String, message: String) -> Unit)? = null

    /**
     * Under AudioModePolicy.TELECOM or MANUAL the SDK does not activate call
     * audio, so it cannot know when the app-owned device may open.  Report it:
     * true once the audio mode is in force (Telecom made the call active),
     * false when the call audio ends.
     */
    @JvmStatic
    fun setCallAudioActive(active: Boolean) {
        platform?.externalAudioActive(active)
    }

    /**
     * Register the accounts after a reboot ([SdkOneBootReceiver]), instead of
     * waiting for the first push or launch.  The choice is kept by the
     * system across reboots and updates; the app must start the stack from
     * `Application.onCreate` for it to do anything.
     */
    @JvmStatic
    fun setStartOnBoot(context: Context, enabled: Boolean) {
        val app = context.applicationContext
        app.packageManager.setComponentEnabledSetting(
            ComponentName(app, SdkOneBootReceiver::class.java),
            if (enabled) PackageManager.COMPONENT_ENABLED_STATE_ENABLED
            else PackageManager.COMPONENT_ENABLED_STATE_DISABLED,
            PackageManager.DONT_KILL_APP)
    }

    /**
     * The no-Firebase always-on path (DESIGN.md row 4): start or stop the
     * foreground service that holds the SIP connection alive, so the
     * server can deliver INVITE/MESSAGE at any time without Firebase.
     * The stack must already be running ([start] first, usually from
     * `Application.onCreate`).  This is the DEFAULT path: an app that
     * never opts into FCM still receives calls and messages through it.
     */
    @JvmStatic
    fun setAlwaysOn(context: Context, enabled: Boolean) {
        if (enabled) SdkOneAlwaysOnService.start(context)
        else SdkOneAlwaysOnService.stop(context)
    }

    /** Stop the stack and release the platform hooks. */
    @JvmStatic
    fun shutdown() {
        SdkOne.shutdown()
        platform?.release()
        platform = null
        SdkOne.platform = null
    }
}
