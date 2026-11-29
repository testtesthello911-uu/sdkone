package com.softstudio.sdkone

import com.softstudio.sdkone.internal.Native

/**
 * App-usable audio conference (v14, L1-A1) — merge established calls so
 * every member hears the others (mixminus: each member hears the OTHER
 * members plus the local mic, never itself).
 *
 * The C API (`medut_conference_*`) existed since the conference was
 * added, but it had no JNI/Kotlin surface, so the app could not merge
 * calls at all (`mergeCallsIntoConference() = false`).  This class is
 * that surface: create one, [addCall] two or more established calls,
 * [removeCall] them when they leave; [close] destroys the conference
 * (and removes all members).  A call in a conference still plays its
 * own received audio on the speaker as usual.
 *
 * Cross-rate members (G.711 8 kHz vs Opus 48 kHz) are resampled to the
 * transmit rate while the transcode feature is on; with it off they are
 * skipped.  Calls must be established (have media) before [addCall] —
 * adding a call with no media throws.  [close] is idempotent.
 */
class Conference internal constructor(private val handle: Long) : AutoCloseable {
    companion object {
        /** Create a conference.  Throws [SdkOneException] on failure. */
        @JvmStatic
        fun create(): Conference {
            val out = LongArray(1)
            check(Native.conferenceCreate(out), "medut_conference_create")
            if (out[0] == 0L) throw SdkOneException(
                SdkOneError.fromRaw(-2)!!, "medut_conference_create"
            )
            return Conference(out[0])
        }
    }

    @Volatile
    private var closed = false

    /** Add an established call to the conference.  Throws on failure
     *  (bad handle, call has no media yet, already a member is a
     *  no-op in the engine). */
    fun addCall(call: Call) {
        withHandle("medut_conference_add_call") {
            check(Native.conferenceAddCall(it, call.handle),
                "medut_conference_add_call")
        }
    }

    /** Remove a call from the conference.  Removing a call that is not
     *  a member is a no-op in the engine. */
    fun removeCall(call: Call) {
        withHandle("medut_conference_remove_call") {
            check(Native.conferenceRemoveCall(it, call.handle),
                "medut_conference_remove_call")
        }
    }

    /** Number of calls currently in the conference. */
    fun memberCount(): Int =
        withHandle("medut_conference_member_count") {
            Native.conferenceMemberCount(it)
        }

    /** Destroy the conference, removing all members.  Idempotent. */
    override fun close() {
        synchronized(this) {
            if (closed) return
            closed = true
        }
        Native.conferenceDestroy(handle)
    }

    private fun <T> withHandle(operation: String, fn: (Long) -> T): T {
        if (closed) throw SdkOneException(
            SdkOneError(SdkOneError.Code.INVALID_STATE), operation
        )
        return fn(handle)
    }
}
