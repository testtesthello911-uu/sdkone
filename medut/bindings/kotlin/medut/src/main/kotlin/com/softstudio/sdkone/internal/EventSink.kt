package com.softstudio.sdkone.internal

import com.softstudio.sdkone.AutoRecord
import com.softstudio.sdkone.CallState
import com.softstudio.sdkone.IceCandidateType
import com.softstudio.sdkone.IceState
import com.softstudio.sdkone.MediaDirection
import com.softstudio.sdkone.MediaStats
import com.softstudio.sdkone.SdkOne
import com.softstudio.sdkone.SdkOneError
import com.softstudio.sdkone.SdkOneEvent
import com.softstudio.sdkone.NetworkStage
import com.softstudio.sdkone.PresenceStatus
import com.softstudio.sdkone.QualityIssue
import com.softstudio.sdkone.RegistrationState

/**
 * Entry point for the SDK's event thread (sdkone_jni.c, on_event).  Decodes,
 * updates the call registry, and hands the event to [SdkOne] for delivery.
 *
 * Must not throw (C treats an exception as "not kept" and releases the event)
 * and must not take [Gate] or make blocking SDK calls: shutdown holds the
 * gate while it joins this thread.
 */
internal object EventSink {
    /** Returns true when an ended Call took ownership of [ev]. */
    @JvmStatic
    fun onEvent(raw: RawEvent, ev: Long): Boolean {
        var retained = false
        try {
            val event = decode(raw, ev) { retained = it }
            SdkOne.publish(event)
        } catch (t: Throwable) {
            // A decoding bug must not take the event thread down with it.
            System.err.println("SdkOne: event ${raw.type} not delivered: $t")
        }
        return retained
    }

    private inline fun decode(r: RawEvent, ev: Long, retain: (Boolean) -> Unit): SdkOneEvent {
        val registry = SdkOne.registry
        return when (r.type) {
            EventType.LOG -> SdkOneEvent.Log(r.message.orEmpty())

            EventType.REGISTRAR_WARNING -> SdkOneEvent.RegistrarWarning(r.message.orEmpty())

            EventType.REG_STATE -> SdkOneEvent.Registration(
                account = registry.account(r.account),
                state = RegistrationState.of(r.state),
                error = SdkOneError.fromRaw(r.error),
                errorText = r.error_str,
                retryAttempt = r.retry_attempt,
                retryDelayMs = r.retry_delay_ms,
            )

            EventType.INCOMING_CALL -> {
                if (r.call == 0L) return SdkOneEvent.Unknown(r.type)
                val account = registry.account(r.account)
                val from = r.from_uri.orEmpty()
                val call = registry.trackCall(r.call, account, CallState.RINGING,
                    isOutgoing = false, remoteUri = from, remoteDisplayName = r.display_name,
                    fresh = true)
                SdkOneEvent.IncomingCall(account, call, from, r.display_name)
            }

            EventType.CALL_STATE -> {
                if (r.call == 0L) return SdkOneEvent.Unknown(r.type)
                val state = CallState.of(r.state)
                val error = SdkOneError.fromRaw(r.error)
                val call = registry.callForState(r.call, state)
                if (state.isTerminal) {
                    // A repeated terminal state for a call already ended is
                    // reported, but the platform hears of the end once.
                    val alreadyEnded = call.isEnded
                    val retained = call.takeTerminalEvent(ev, state, error, r.reason)
                    retain(retained)
                    val (_, noneLeft) = registry.untrackCall(r.call, call, retained)
                    if (!alreadyEnded) SdkOne.platform?.onCallEnded(call, noneLeft)
                } else if (!call.isEnded) {
                    call.update(state)
                    SdkOne.platform?.onCallLive(call)
                }
                // S51 auto-record: starts on ESTABLISHED, stops on a
                // terminal state.  Cheap by contract (volatile reads +
                // a hand-off to its own thread) — the event thread
                // itself never records.
                AutoRecord.onCallState(call, state)
                SdkOneEvent.CallStateChanged(call.account ?: registry.account(r.account),
                    call, state, error, r.reason,
                    endedLocally = state.isTerminal && call.endRequestedLocally)
            }

            EventType.CALL_DTMF -> SdkOneEvent.Dtmf(registry.call(r.call), r.digit.toChar())

            EventType.SDP_NEGOTIATION -> SdkOneEvent.SdpNegotiation(
                call = registry.call(r.call),
                localSdp = r.local_sdp,
                remoteSdp = r.remote_sdp,
                negotiatedCodec = r.negotiated_codec,
                negotiatedCrypto = r.negotiated_crypto,
                rejectedCodecs = r.rejected_codecs.orEmpty().filterNotNull(),
                warnings = r.warnings.orEmpty().filterNotNull(),
            )

            EventType.SIP_TRACE -> SdkOneEvent.SipTrace(
                direction = MediaDirection.of(r.dir),
                transport = r.transport.orEmpty(),
                remoteAddress = r.remote_addr.orEmpty(),
                message = r.raw_message.orEmpty(),
                timestampMicros = r.timestamp_us,
            )

            EventType.MEDIA_STATS -> {
                val stats = r.stats ?: return SdkOneEvent.Unknown(r.type)
                SdkOneEvent.MediaStatsUpdate(registry.call(r.call), MediaStats.from(stats))
            }

            EventType.TRANSFER_REQUEST -> SdkOneEvent.TransferRequest(
                account = registry.account(r.account),
                call = registry.call(r.call),
                referToUri = r.refer_to_uri.orEmpty(),
                isAttended = r.has_replaces,
                autoFollowed = r.auto_followed,
            )

            EventType.TRANSFER_FAILED -> SdkOneEvent.TransferFailed(
                account = registry.account(r.account),
                call = registry.call(r.call),
                reason = r.reason,
            )

            EventType.MWI -> SdkOneEvent.MessageWaiting(
                account = registry.account(r.account),
                messagesWaiting = r.messages_waiting,
                newVoice = r.new_voice, oldVoice = r.old_voice,
                newUrgent = r.new_urgent, oldUrgent = r.old_urgent,
                rawBody = r.raw_body,
            )

            EventType.MESSAGE -> SdkOneEvent.Message(
                account = registry.account(r.account),
                fromUri = r.from_uri.orEmpty(),
                body = r.body.orEmpty(),
                contentType = r.content_type,
            )

            EventType.PRESENCE_STATE -> SdkOneEvent.Presence(
                account = registry.account(r.account),
                targetUri = r.target_uri.orEmpty(),
                status = PresenceStatus.of(r.status),
            )

            EventType.QUALITY_ALERT -> SdkOneEvent.QualityAlert(
                call = registry.call(r.call),
                issue = QualityIssue.of(r.issue),
                value = r.value,
                threshold = r.threshold,
                recovering = r.recovering,
            )

            EventType.NETWORK -> SdkOneEvent.Network(
                stage = NetworkStage.of(r.event),
                call = registry.call(r.call),
                accountHandle = registry.account(r.account),
                localAddress = r.local_addr.orEmpty(),
                attempt = r.attempt,
                maxAttempts = r.max_attempts,
                elapsedMs = r.elapsed_ms,
                ice = r.ice,
                error = SdkOneError.fromRaw(r.error),
            )

            EventType.ICE_STATE -> SdkOneEvent.IceStateChanged(
                call = registry.call(r.call),
                state = IceState.of(r.state),
                previous = IceState.of(r.prev),
                generation = r.generation,
                localType = IceCandidateType.of(r.local_type),
                remoteType = IceCandidateType.of(r.remote_type),
                localAddress = r.local_addr.orEmpty(),
                remoteAddress = r.remote_addr.orEmpty(),
                rttMs = r.rtt_ms,
                error = SdkOneError.fromRaw(r.error),
            )

            EventType.VIDEO_OFFER -> {
                val call = registry.call(r.call)
                // Remember the offer on the call: the app reads it
                // from the call even if it missed the event.
                call?.videoOffered = r.offered
                SdkOneEvent.VideoOffer(call, r.offered, r.is_upgrade)
            }

            else -> SdkOneEvent.Unknown(r.type)
        }
    }
}
