package com.softstudio.sdkone

/**
 * Java event listener for the SoftStudio engine, for callers that do
 * not use the Kotlin SdkOne listeners (com.softstudio.sdkone.SdkOneListener).
 *
 * Call states: 0 CALLING, 1 RINGING, 2 ESTABLISHED, 3 HELD,
 * 4 ENDED, 5 CANCELLED, 6 FAILED.  Registration states:
 * 0 UNREGISTERED, 1 REGISTERING, 2 REGISTERED, 3 FAILED.
 *
 * Callbacks run on SdkOne's event dispatch thread — keep them short
 * (< 10 ms) and post to the main thread when the UI needs them.
 */
interface SoftStudioListener {
    fun onCallState(call: Long, state: Int, error: Int, reason: String?)
    fun onIncomingCall(account: Long, call: Long, fromUri: String?, displayName: String?)
    fun onRegState(account: Long, state: Int, error: Int)
    fun onMessage(account: Long, fromUri: String?, body: String?, contentType: String?)
    /** The hangup watcher decided the peer is gone (and hung up). */
    fun onPeerGone(call: Long, reason: String?)
    /** Periodic media stats (2 s interval): MOS listening quality,
     *  loss %, jitter ms, RTT ms. */
    fun onStats(call: Long, mos: Float, lossPct: Float, jitterMs: Float, rttMs: Float)
}
