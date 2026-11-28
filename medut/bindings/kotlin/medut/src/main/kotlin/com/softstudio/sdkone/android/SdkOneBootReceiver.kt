package com.softstudio.sdkone.android

import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.util.Log
import com.softstudio.sdkone.SdkOne

/**
 * Registers the accounts after a reboot, when the app has opted in with
 * [SdkOneAndroid.setStartOnBoot].  Without it nothing registers until a push
 * arrives, and a server that has dropped the binding has nowhere to push.
 *
 * The broadcast starts the process, so `Application.onCreate` runs
 * [SdkOneAndroid.start], which restores and registers the saved accounts;
 * this then refreshes every registration, as on a push.  Disabled in the
 * SDK's manifest until [SdkOneAndroid.setStartOnBoot] turns it on.
 */
class SdkOneBootReceiver : BroadcastReceiver() {
    override fun onReceive(context: Context, intent: Intent) {
        if (intent.action != Intent.ACTION_BOOT_COMPLETED) return
        if (!SdkOne.isRunning) {
            Log.w("SdkOneBoot", "boot: the stack is not running; start it from Application.onCreate")
            return
        }
        SdkOnePush.reachAccounts()
    }
}
