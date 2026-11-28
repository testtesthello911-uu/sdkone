package com.softstudio.sdkone.android

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.os.Build
import android.os.IBinder
import android.util.Log
import com.softstudio.sdkone.RegistrationState
import com.softstudio.sdkone.SdkOne
import com.softstudio.sdkone.SdkOneEvent

/**
 * The no-Firebase always-on path (DESIGN.md row 4).
 *
 * A foreground service holding the SIP stack alive, so the server can
 * deliver an INVITE or a SIP MESSAGE at any time over the persistent
 * registration — no Firebase, no google-services.json, no Firebase SDK
 * anywhere.  The engine keeps the registration itself: long-lived SIP
 * over TCP/TLS (`transport` in the account config) + the periodic
 * keepalive probe (`keepalive_interval`, an OPTIONS probe that
 * re-registers on failure) + handover re-registration on network
 * changes.  This service only keeps the process in the foreground so
 * Android does not kill that connection while the app is closed.
 *
 * The app starts it after [SdkOneAndroid.start] — usually from
 * `Application.onCreate`, or from a settings toggle through
 * [SdkOneAndroid.setAlwaysOn].  It does NOT start the stack itself:
 * starting the stack needs the app's config, and the service must not
 * guess it.  If the stack is not running when the service starts, it
 * logs and keeps the notification up (the stack usually follows within
 * the same launch); calls and messages cannot arrive until it does.
 *
 * Honest limits (DESIGN.md row 4): Android background restrictions
 * still apply — Doze and battery optimization can delay a connection a
 * foreground service holds.  The always-on path needs the foreground
 * service AND the phone's battery-optimization exemption for the app
 * (the sample app asks for it).  Real always-on behaviour is
 * device-only: host/CI can verify the registration + keepalive logic,
 * never the overnight behaviour.
 */
class SdkOneAlwaysOnService : Service() {

    private var subscription: com.softstudio.sdkone.SdkOneSubscription? = null
    private val states = mutableMapOf<String, RegistrationState>()

    override fun onCreate() {
        super.onCreate()
        isRunning = true
        createChannel()
        // The 3-arg startForeground (with the phone-call type) exists
        // only from API 29; below that the 2-arg form is the only one.
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            startForeground(NOTIFICATION_ID, buildNotification(),
                ServiceInfo.FOREGROUND_SERVICE_TYPE_PHONE_CALL)
        } else {
            startForeground(NOTIFICATION_ID, buildNotification())
        }
        if (!SdkOne.isRunning) {
            Log.w(TAG, "always-on: the SdkOne stack is not running; " +
                "start it from Application.onCreate before the service")
        }
        subscription = SdkOne.addListener({ it.run() }) { event ->
            if (event is SdkOneEvent.Registration) {
                event.account?.aor?.let { states[it] = event.state }
                updateNotification()
            }
        }
        updateNotification()
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        // Restart if the system kills the service: the registration is
        // what the server uses to reach this device, so it must come back.
        return START_STICKY
    }

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onDestroy() {
        subscription?.cancel()
        subscription = null
        isRunning = false
        super.onDestroy()
    }

    private fun createChannel() {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.O) return
        val manager = getSystemService(NOTIFICATION_SERVICE) as NotificationManager
        if (manager.getNotificationChannel(CHANNEL_ID) != null) return
        manager.createNotificationChannel(
            NotificationChannel(CHANNEL_ID, "SoftStudio always-on",
                NotificationManager.IMPORTANCE_LOW).apply {
                description = "Keeps the SIP connection alive so calls " +
                    "and messages arrive without Firebase"
            }
        )
    }

    private fun statusText(): String = when {
        states.values.any { it == RegistrationState.REGISTERED } ->
            "Registered — ready for calls and messages"
        states.values.any {
            it == RegistrationState.REGISTERING ||
                it == RegistrationState.RECONNECTING
        } -> "Registering…"
        states.values.any { it == RegistrationState.FAILED } ->
            "Registration failed — retrying"
        else -> "Starting — registering…"
    }

    private fun buildNotification(): Notification {
        val builder = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O)
            Notification.Builder(this, CHANNEL_ID)
        else
            @Suppress("DEPRECATION") Notification.Builder(this)
        return builder
            .setContentTitle("SoftStudio always-on")
            .setContentText(statusText())
            .setSmallIcon(android.R.drawable.ic_menu_call)
            .setOngoing(true)
            .build()
    }

    private fun updateNotification() {
        val manager = getSystemService(NOTIFICATION_SERVICE) as NotificationManager
        manager.notify(NOTIFICATION_ID, buildNotification())
    }

    companion object {
        private const val TAG = "SdkOneAlwaysOn"
        private const val CHANNEL_ID = "sdkone-always-on"
        private const val NOTIFICATION_ID = 0x5d4b

        /** Best-effort: true between onCreate and onDestroy. */
        @JvmStatic
        @Volatile
        var isRunning: Boolean = false
            private set

        /** Start the always-on service (after SdkOneAndroid.start). */
        @JvmStatic
        fun start(context: Context) {
            val intent = Intent(context.applicationContext, SdkOneAlwaysOnService::class.java)
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O)
                context.applicationContext.startForegroundService(intent)
            else
                @Suppress("DEPRECATION") context.applicationContext.startService(intent)
        }

        /** Stop the always-on service.  The stack keeps running; only the
         *  foreground hold (and its notification) goes away. */
        @JvmStatic
        fun stop(context: Context) {
            context.applicationContext.stopService(
                Intent(context.applicationContext, SdkOneAlwaysOnService::class.java))
        }
    }
}
