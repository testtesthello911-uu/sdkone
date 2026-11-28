package com.softstudio.sdkone.android

import android.content.Context
import android.os.PowerManager
import android.util.Log
import com.softstudio.sdkone.Call
import com.softstudio.sdkone.CallState
import com.softstudio.sdkone.SdkOne
import com.softstudio.sdkone.SdkOneEvent
import com.softstudio.sdkone.RegistrationState
import com.softstudio.sdkone.android.telecom.SdkOneTelecom
import org.json.JSONObject
import android.os.SystemClock
import java.util.concurrent.LinkedBlockingQueue
import java.util.concurrent.TimeUnit

/**
 * Which data-message fields carry what, for [PushPayload.parse].  The
 * defaults are the payload docs/guides/push.md describes; a server that
 * already sends other names is met by changing these, not the server.
 */
data class PushPayloadKeys(
    /** "call", "message" or "cancel" ([callValue] / [messageValue] /
     *  [cancelValue]).  A push without it is a call: many servers send
     *  nothing but a wake-up. */
    val type: String = "type",
    val callValue: String = "call",
    val messageValue: String = "message",
    val cancelValue: String = "cancel",
    /** SIP Call-ID of the INVITE the push announces; matches the push to
     *  that INVITE when present. */
    val callId: String = "call_id",
    val callerUri: String = "caller_uri",
    val callerName: String = "caller_name",
    /** The callee's AOR, for a device with more than one account. */
    val aor: String = "aor",
    /** Sender of an incoming SIP MESSAGE (a MESSAGE push). */
    val fromUri: String = "from_uri",
    /** Body of an incoming SIP MESSAGE, when the server sends the message
     *  itself in the push instead of only waking the device.  A push that
     *  carries a body is terminal: the server must NOT also forward the
     *  MESSAGE after the re-register, or the app would see it twice. */
    val body: String = "body",
    /** Content-Type of [body] (default text/plain). */
    val contentType: String = "content_type",
    /** A field whose value is a JSON object holding the keys above, e.g.
     *  `{"sdkone": "{\"call_id\": ...}"}`; looked in after the top level. */
    val container: String = "sdkone",
)

/** What a push said, read with [PushPayloadKeys]. */
data class PushPayload(
    val type: Type,
    val callId: String?,
    val callerUri: String?,
    val callerName: String?,
    val aor: String?,
    /** Sender of a MESSAGE push ([PushPayloadKeys.fromUri]). */
    val fromUri: String?,
    /** Body carried inline by a MESSAGE push, if any. */
    val body: String?,
    /** Content-Type of [body], if given. */
    val contentType: String?,
    /** Every field as it arrived. */
    val data: Map<String, String>,
) {
    enum class Type {
        /** An INVITE is on its way. */
        CALL,
        /** A SIP MESSAGE is on its way (or carried inline in [body]). */
        MESSAGE,
        /** The caller gave up before the INVITE reached this device. */
        CANCEL,
        /** A type this SDK does not know; [SdkOnePush.wake] only makes the
         *  accounts reachable. */
        OTHER,
    }

    companion object {
        /** Read an FCM data message (`RemoteMessage.data`). */
        @JvmStatic
        @JvmOverloads
        fun parse(data: Map<String, String>, keys: PushPayloadKeys = SdkOnePush.payloadKeys): PushPayload {
            val nested = data[keys.container]?.let {
                runCatching { JSONObject(it) }.getOrNull()
            }
            fun field(key: String): String? =
                data[key]?.takeIf { it.isNotEmpty() }
                    ?: nested?.optString(key)?.takeIf { it.isNotEmpty() }
            val type = when (field(keys.type)?.lowercase()) {
                null, keys.callValue.lowercase() -> Type.CALL
                keys.messageValue.lowercase() -> Type.MESSAGE
                keys.cancelValue.lowercase() -> Type.CANCEL
                else -> Type.OTHER
            }
            return PushPayload(type, field(keys.callId), field(keys.callerUri),
                field(keys.callerName), field(keys.aor),
                field(keys.fromUri), field(keys.body), field(keys.contentType), data)
        }
    }
}

/**
 * Push wake-up (FCM).  The SDK carries no Firebase dependency: the app's
 * `FirebaseMessagingService` hands each data message to [wake] and each new
 * token to [onNewToken].  The SDK puts the RFC 8599 push binding
 * (`;pn-provider=fcm;pn-prid=<token>;pn-param=<…>`) in the Contact of every
 * REGISTER, from `AccountConfig.pushProvider` / `pushToken` / `pushParam`.
 *
 * The flow this supports, with any server that implements RFC 8599 (or a
 * push gateway that sends the same data message):
 *
 *  1. The server gets an INVITE for a device it cannot reach, holds it, and
 *     sends a high-priority FCM data message ([PushPayload]).
 *  2. Android starts the process; `Application.onCreate` runs
 *     [SdkOneAndroid.start] and re-creates the saved accounts, as on any launch.
 *  3. `onMessageReceived` calls [wake].  With Telecom on, the phone rings at
 *     once with the caller from the payload.  Every account sends a REGISTER
 *     (RFC 8599 s4.1.3: that is what tells the server the device is back).
 *  4. The server forwards the held INVITE.  It takes over the ringing call
 *     (matched by Call-ID when the payload has one), and an Answer the user
 *     already tapped is carried out.  No INVITE in time ends the ring as
 *     missed; a cancel push ends it at once.
 *
 * Messages use the same shape, through [wakeForMessage]: a push with
 * `type=message` either carries the message itself ([PushPayload.body] —
 * returned at once) or only wakes the device, in which case the re-register
 * releases the server's held SIP MESSAGE and it arrives through the app's
 * listener (matched by sender when the payload names one).  A message push
 * never rings; it is delivered, not announced.
 *
 * None of this needs a Flutter engine or any UI to be up.
 */
object SdkOnePush {
    /** A stack younger than this has nothing a network change could have made stale. */
    private const val FRESH_START_MS = 10_000L

    private const val TAG = "SdkOnePush"

    /** Field names [wake] reads.  Set once, before the first push. */
    @JvmStatic
    @Volatile
    var payloadKeys = PushPayloadKeys()

    /**
     * Ring through Telecom as soon as a call push arrives, before the INVITE.
     * Off waits for the INVITE, as when Telecom is not enabled.
     */
    @JvmStatic
    @Volatile
    var ringOnPush = true

    /**
     * Handle a push from `FirebaseMessagingService.onMessageReceived`.
     * Blocks the calling thread (FCM's own background thread) for up to
     * [waitForCallMs] while the accounts re-register and the INVITE arrives.
     *
     * @param data `RemoteMessage.data`; empty is a plain wake-up.
     * @return the incoming call, or null for a cancel, an unknown type, or
     *         no INVITE in time.
     * @throws IllegalStateException when the stack is not running: start it
     *         from `Application.onCreate` so it is up before any push.
     */
    @JvmStatic
    @JvmOverloads
    fun wake(context: Context, data: Map<String, String>, waitForCallMs: Long = 10_000): Call? =
        wake(context, PushPayload.parse(data, payloadKeys), waitForCallMs)

    /** [wake] with a payload already read (or built by the app). */
    @JvmStatic
    @JvmOverloads
    fun wake(context: Context, payload: PushPayload, waitForCallMs: Long = 10_000): Call? {
        check(SdkOne.isRunning) {
            "the SdkOne stack is not running; start it from Application.onCreate " +
                "so a push finds it up"
        }
        if (payload.type == PushPayload.Type.CANCEL) {
            SdkOneTelecom.bridge?.cancelPushRing(payload)
            return null
        }
        if (payload.type == PushPayload.Type.MESSAGE) {
            // The message itself arrives through the app's listener (or
            // from wakeForMessage); wake() only makes sure it gets here
            // in time — the re-register releases the server's held MESSAGE.
            waitForMessage(context, payload, waitForCallMs)
            return null
        }
        if (payload.type == PushPayload.Type.OTHER) {
            reachAccounts()
            return null
        }
        return waitForCall(context, payload, waitForCallMs)
    }

    /**
     * Handle a push announcing an incoming SIP MESSAGE
     * (`FirebaseMessagingService.onMessageReceived`).  Blocks the calling
     * thread (FCM's own background thread) for up to [waitForMessageMs]
     * while the accounts re-register and the MESSAGE arrives.
     *
     * Two server shapes, both real-time:
     *  - the push carries the message itself ([PushPayload.body]): it is
     *    returned at once — nothing further is waited for, and the server
     *    must not also forward the MESSAGE (it would arrive twice);
     *  - the push is only a wake-up: the re-register releases the
     *    server's held MESSAGE, which arrives through the app's listener
     *    and is returned here, matched by sender when the payload names
     *    one.
     *
     * @return the incoming message, or null for no MESSAGE in time.
     * @throws IllegalStateException when the stack is not running: start it
     *         from `Application.onCreate` so it is up before any push.
     */
    @JvmStatic
    @JvmOverloads
    fun wakeForMessage(context: Context, data: Map<String, String>, waitForMessageMs: Long = 10_000): SdkOneEvent.Message? =
        wakeForMessage(context, PushPayload.parse(data, payloadKeys), waitForMessageMs)

    /** [wakeForMessage] with a payload already read (or built by the app). */
    @JvmStatic
    @JvmOverloads
    fun wakeForMessage(context: Context, payload: PushPayload, waitForMessageMs: Long = 10_000): SdkOneEvent.Message? {
        check(SdkOne.isRunning) {
            "the SdkOne stack is not running; start it from Application.onCreate " +
                "so a push finds it up"
        }
        return waitForMessage(context, payload, waitForMessageMs)
    }

    private fun waitForMessage(context: Context, payload: PushPayload?, waitForMessageMs: Long): SdkOneEvent.Message? {
        // Inline body: delivered at once, no wait, no re-register needed
        // for the message itself (the app may still want reachAccounts()
        // for the next one — the caller decides; wake() does it below
        // only on the wake-up path).
        if (payload?.body != null && payload.fromUri != null) {
            val account = payload.aor?.let { aor ->
                SdkOne.accounts.firstOrNull { sameAor(aor, it.aor) }
            }
            return SdkOneEvent.Message(account, payload.fromUri, payload.body,
                payload.contentType ?: "text/plain")
        }
        val pm = context.applicationContext.getSystemService(Context.POWER_SERVICE) as PowerManager
        val lock = pm.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "medut:push-msg")
        lock.acquire(waitForMessageMs + 5_000)
        try {
            val incoming = LinkedBlockingQueue<SdkOneEvent.Message>()
            val subscription = SdkOne.addListener({ it.run() }) { event ->
                if (event is SdkOneEvent.Message) incoming.offer(event)
            }
            try {
                reachAccounts()
                val deadline = SystemClock.elapsedRealtime() + waitForMessageMs
                while (true) {
                    val left = deadline - SystemClock.elapsedRealtime()
                    if (left <= 0) return null
                    val message = incoming.poll(left, TimeUnit.MILLISECONDS) ?: return null
                    if (matchesMessage(payload, message)) return message
                }
            } finally {
                subscription.cancel()
            }
        } finally {
            if (lock.isHeld) lock.release()
        }
    }

    /** Is [message] the one [payload] announced?  Without a sender in the
     *  payload, any incoming message is. */
    internal fun matchesMessage(payload: PushPayload?, message: SdkOneEvent.Message): Boolean {
        if (payload == null) return true
        val from = payload.fromUri ?: return true
        return sameAor(from, message.fromUri)
    }

    /** A wake-up with no payload: re-register and wait for any INVITE. */
    @JvmStatic
    @JvmOverloads
    fun wake(context: Context, waitForCallMs: Long = 10_000): Call? =
        waitForCall(context, null, waitForCallMs)

    private fun waitForCall(context: Context, payload: PushPayload?, waitForCallMs: Long): Call? {
        val pm = context.applicationContext.getSystemService(Context.POWER_SERVICE) as PowerManager
        val lock = pm.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "medut:push")
        lock.acquire(waitForCallMs + 5_000)
        try {
            // The listener runs inline on the SDK's event thread, which must
            // never take the gate (shutdown holds it while joining that
            // thread), and matches() reads the call's Call-ID through it.  So
            // the listener only queues; the matching happens here, on the
            // caller's thread.
            val incoming = LinkedBlockingQueue<Call>()
            val subscription = SdkOne.addListener({ it.run() }) { event ->
                if (event is SdkOneEvent.IncomingCall) incoming.offer(event.call)
            }
            try {
                // Already here: the device was reachable after all, or the
                // INVITE beat the push.
                SdkOne.calls.firstOrNull {
                    !it.isOutgoing && it.state == CallState.RINGING && matches(payload, it)
                }?.let { return it }

                if (payload != null && ringOnPush) {
                    SdkOneTelecom.bridge?.ringForPush(payload, waitForCallMs)
                }
                reachAccounts()
                val deadline = SystemClock.elapsedRealtime() + waitForCallMs
                while (true) {
                    val left = deadline - SystemClock.elapsedRealtime()
                    if (left <= 0) return null
                    val call = incoming.poll(left, TimeUnit.MILLISECONDS) ?: return null
                    if (matches(payload, call)) return call
                }
            } finally {
                subscription.cancel()
            }
        } finally {
            if (lock.isHeld) lock.release()
        }
    }

    /** Is [call] the one [payload] announced?  Without a Call-ID or AOR in
     *  the payload, any incoming call is.  Takes the gate (Call.info): never
     *  call it on the SDK's event thread. */
    internal fun matches(payload: PushPayload?, call: Call): Boolean {
        if (payload == null) return true
        payload.aor?.let { aor ->
            val account = call.account?.aor ?: return@let
            if (!sameAor(aor, account)) return false
        }
        val callId = payload.callId ?: return true
        val sipCallId = runCatching { call.info().callId }.getOrDefault("")
        return sipCallId.isEmpty() || sipCallId == callId
    }

    private fun sameAor(a: String, b: String): Boolean {
        fun norm(s: String) = s.trim().lowercase().removePrefix("sips:").removePrefix("sip:")
            .substringBefore(';').substringBefore('>')
        return norm(a) == norm(b)
    }

    /**
     * Make every account reachable again without waiting for a call: the
     * part of [wake] an app wants on a foreground return.  Each account
     * refreshes its registration in place ([com.softstudio.sdkone.Account.refreshRegistration]):
     * RFC 8599 servers release a held INVITE on the binding refresh, not on
     * an OPTIONS probe, and not on a binding removed and added again.
     */
    @JvmStatic
    fun reachAccounts() {
        // The process may have been dozing on a network that is gone;
        // coalesced and cheap when nothing changed.  Not when the stack came
        // up moments ago (the push started this process): its transports were
        // bound to this network seconds ago, and the path check that skips a
        // needless handover only runs once every account is REGISTERED
        // (src/api/netmon.c), so the report would flush the transports and re-do
        // the first REGISTER while the INVITE is on its way.
        if (!SdkOne.startedWithin(FRESH_START_MS)) runCatching { SdkOne.network.changed() }
        for (account in SdkOne.accounts) {
            val result = runCatching {
                when (account.registrationState) {
                    RegistrationState.REGISTERED, RegistrationState.UNREGISTERED ->
                        account.refreshRegistration()
                    RegistrationState.RECONNECTING, RegistrationState.FAILED -> account.retryNow()
                    RegistrationState.REGISTERING, RegistrationState.UNREGISTERING -> {}
                }
            }
            result.exceptionOrNull()?.let { Log.w(TAG, "${account.aor}: $it") }
        }
    }

    /**
     * A new FCM token (`FirebaseMessagingService.onNewToken`): every account
     * with a push provider sends it to the server (the others keep it and
     * send nothing), and the saved accounts keep it, so a process a later
     * push starts registers with this token and not the one it replaced.
     */
    @JvmStatic
    fun onNewToken(token: String) {
        for (account in SdkOne.accounts) {
            runCatching { account.setPushToken(token) }
                .onFailure { Log.w(TAG, "${account.aor}: $it") }
        }
        runCatching { SdkOneAndroid.accountStore.updatePushToken(token) }
            .onFailure { Log.w(TAG, "account store: $it") }
    }
}
